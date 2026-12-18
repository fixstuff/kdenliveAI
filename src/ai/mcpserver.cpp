/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "mcpserver.h"

#include "aicommands.h"
#include <config-kdenlive.h>

#include <QDebug>
#include <QHostAddress>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>

namespace {

// What a client is told at initialize. This is the one place the whole
// workflow is explained to the model.
QString instructions()
{
    return QStringLiteral(
        "You are driving a live Kdenlive video editor. Every tool acts on the "
        "project open right now, on the GUI thread, and every edit lands on "
        "the project's undo stack.\n\n"
        "Workflow this channel is built for: another tool renders "
        "each scene with its zooms and pans already baked in, so your job is "
        "assembly and finishing — join scenes, trim, add music and narration "
        "under them with levels and fades, add title cards and captions, add "
        "transitions, render, and look at frames to check your own work. The "
        "project stays a normal .kdenlive file a person can open and finish "
        "by hand.\n\n"
        "Start with status and project_info. Positions and durations are in "
        "FRAMES unless a tool also documents a \"seconds\" field for the same "
        "value — project_info reports fps for the conversion. Clip, track and "
        "composition ids are Kdenlive's own ids, as returned by the list "
        "tools; they are only valid for the project currently open. Use batch "
        "for anything more than a few commands. A tool that fails returns "
        "isError with the reason and changes nothing — it does not half-apply. "
        "A batch is the exception: commands before the failing one stay "
        "applied (its results say which), so undo them if needed. "
        "project_new and project_open refuse while the open project has "
        "unsaved changes: save first, or pass discard_changes. "
        "After a batch of edits, call frame_screenshot to look at the result "
        "before telling the user it is done.");
}

// Headers are capped at 64 KiB by McpProtocol::parseRequest.
const int max_buffered_header_bytes = 64 * 1024;

} // namespace

McpServer::McpServer(QObject *parent)
    : QObject(parent)
    , m_server(new QTcpServer(this))
    , m_protocol(QStringLiteral("kdenlive"), QStringLiteral(KDENLIVE_VERSION), instructions(), AiCommands::toolSpecs(),
                 [](const QJsonObject &command, QJsonObject &result, QString &error) {
                     const bool ok = AiCommands::execute(command, result, error);
                     const QString action = command.value(QStringLiteral("action")).toString();
                     if (ok) {
                         qInfo() << "McpServer:" << action << "OK";
                     } else {
                         qWarning() << "McpServer:" << action << "failed:" << error;
                     }
                     return ok;
                 })
{
    connect(m_server, &QTcpServer::newConnection, this, &McpServer::onNewConnection);
}

McpServer::~McpServer()
{
    close();
}

bool McpServer::listen(quint16 port, QString &error)
{
    error.clear();
    if (m_server->isListening()) {
        close();
    }
    // Loopback only. This channel edits the user's project; it is for
    // software on this machine, never for the network.
    if (!m_server->listen(QHostAddress::LocalHost, port)) {
        error = m_server->errorString();
        return false;
    }
    return true;
}

void McpServer::close()
{
    m_server->close();
    const QList<QTcpSocket *> sockets = m_buffers.keys();
    for (QTcpSocket *socket : sockets) {
        socket->disconnectFromHost();
    }
}

bool McpServer::isListening() const
{
    return m_server->isListening();
}

quint16 McpServer::port() const
{
    return m_server->serverPort();
}

QString McpServer::url() const
{
    return QStringLiteral("http://127.0.0.1:%1/mcp").arg(port());
}

QString McpServer::claudeRegistrationCommand(quint16 port)
{
    return QStringLiteral("claude mcp add --transport http --scope user kdenlive http://127.0.0.1:%1/mcp").arg(port);
}

void McpServer::onNewConnection()
{
    while (QTcpSocket *socket = m_server->nextPendingConnection()) {
        m_buffers.insert(socket, QByteArray());
        m_busy.insert(socket, false);
        connect(socket, &QTcpSocket::readyRead, this, &McpServer::onReadyRead);
        connect(socket, &QTcpSocket::disconnected, this, &McpServer::onDisconnected);
    }
}

void McpServer::onReadyRead()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (!socket || !m_buffers.contains(socket)) {
        return;
    }
    m_buffers[socket] += socket->readAll();
    // processBuffer() leaves a busy socket's buffer alone, so the protocol's
    // own size checks do not run while its previous request is in flight.
    // Bound it here: no single legal request is larger than this.
    if (m_buffers[socket].size() > McpProtocol::max_body_bytes + max_buffered_header_bytes) {
        McpProtocol::HttpResponse response;
        response.status = 413;
        response.content_type = QStringLiteral("text/plain");
        response.body = QByteArrayLiteral("too much data buffered on this connection\n");
        response.close = true;
        m_buffers[socket].clear();
        respond(socket, response);
        return;
    }
    processBuffer(socket);
}

void McpServer::onDisconnected()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (!socket) {
        return;
    }
    m_buffers.remove(socket);
    m_busy.remove(socket);
    socket->deleteLater();
}

/**
    @brief McpServer::processBuffer
    Take the next complete request off the socket's buffer and queue it. One
    request per socket is in flight at a time, so pipelined requests are
    answered in order.
*/
void McpServer::processBuffer(QTcpSocket *socket)
{
    if (!m_buffers.contains(socket) || m_busy.value(socket)) {
        return;
    }

    McpProtocol::HttpRequest request;
    int error_status = 400;
    QString error;
    switch (McpProtocol::parseRequest(m_buffers[socket], request, error_status, error)) {
    case McpProtocol::Incomplete:
        return;

    case McpProtocol::Malformed: {
        McpProtocol::HttpResponse response;
        response.status = error_status;
        response.content_type = QStringLiteral("text/plain");
        response.body = error.toUtf8() + '\n';
        response.close = true;
        m_buffers[socket].clear();
        respond(socket, response);
        return;
    }

    case McpProtocol::Complete:
        break;
    }

    m_busy[socket] = true;
    m_queue.enqueue({QPointer<QTcpSocket>(socket), request});
    schedulePump();
}

/**
    @brief McpServer::schedulePump
    Run the queue from the event loop, not from inside a socket's readyRead
    emission (a command that spins a nested event loop would otherwise
    re-enter the socket machinery under that very handler).
*/
void McpServer::schedulePump()
{
    if (m_pumpScheduled) {
        return;
    }
    m_pumpScheduled = true;
    QMetaObject::invokeMethod(
        this,
        [this]() {
            m_pumpScheduled = false;
            pump();
        },
        Qt::QueuedConnection);
}

/**
    @brief McpServer::pump
    Run the next queued request, one at a time across ALL connections.
    Several commands pump the event loop while they wait (project_new's
    settle, project_open's load, bin_add's analysis wait, a modal dialog).
    A request arriving on another socket during that pump only reaches
    processBuffer(), which queues it; this function sees m_running and
    returns, so no command ever runs inside another.
*/
void McpServer::pump()
{
    if (m_running) {
        return;
    }
    while (!m_queue.isEmpty()) {
        Pending next = m_queue.dequeue();
        if (!next.socket) {
            continue; // the client went away while its request waited
        }
        m_running = true;
        const McpProtocol::HttpResponse response = m_protocol.handle(next.request);
        m_running = false;
        // Re-check after the command: the client may have dropped the
        // connection while it ran. The QPointer, not the raw address, is
        // what says this is still the same socket: a freed socket's address
        // can be reused by a new connection, which must not get this answer.
        QTcpSocket *socket = next.socket.data();
        if (socket && m_buffers.contains(socket)) {
            m_busy[socket] = false;
            respond(socket, response);
            if (!response.close) {
                processBuffer(socket);
            }
        }
        // One command per event-loop turn, so sockets get serviced between.
        if (!m_queue.isEmpty()) {
            schedulePump();
        }
        return;
    }
}

void McpServer::respond(QTcpSocket *socket, const McpProtocol::HttpResponse &response)
{
    socket->write(McpProtocol::serialize(response));
    if (response.close) {
        // disconnectFromHost() waits for the pending write to drain.
        socket->disconnectFromHost();
    }
}
