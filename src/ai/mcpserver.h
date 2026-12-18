/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include "mcpprotocol.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QQueue>
#include <QTcpSocket>

class QTcpServer;
class QTcpSocket;

/**
    @class McpServer
    Serves the AI control channel as a Model Context Protocol endpoint from
    inside the running Kdenlive, on the loopback interface only.

    An MCP client (Claude Code, or anything else that speaks the protocol)
    connects to http://127.0.0.1:<port>/mcp and finds every AiCommands action
    as a tool, with a real schema. A call runs on the GUI thread against the
    project the user has open and the answer travels back in the HTTP
    response — no second process, no response files to poll.

    The default port is 8395; Settings has mcp_enabled / mcp_port
    (src/kdenlivesettings.kcfg), and --mcp-port= / --no-mcp override that for
    one launch (see MainWindow::setMcpLaunchOverride, called from main.cpp
    before the window is built).
*/
class McpServer : public QObject
{
    Q_OBJECT

public:
    static const quint16 default_port = 8395;

    explicit McpServer(QObject *parent = nullptr);
    ~McpServer() override;

    bool listen(quint16 port, QString &error);
    void close();
    bool isListening() const;
    quint16 port() const;
    QString url() const;

    /// The client-side registration a user pastes into a terminal.
    static QString claudeRegistrationCommand(quint16 port);

private Q_SLOTS:
    void onNewConnection();
    void onReadyRead();
    void onDisconnected();

private:
    void processBuffer(QTcpSocket *socket);
    void schedulePump();
    void pump();
    void respond(QTcpSocket *socket, const McpProtocol::HttpResponse &response);

    struct Pending
    {
        QPointer<QTcpSocket> socket;
        McpProtocol::HttpRequest request;
    };

    QTcpServer *m_server;
    McpProtocol m_protocol;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    /// A request from this socket is queued or running and not answered yet;
    /// the socket's next pipelined request waits its turn.
    QHash<QTcpSocket *, bool> m_busy;
    /// Every complete request, from every connection, in arrival order.
    /// Commands run one at a time from here: a command that pumps the event
    /// loop (project_open, bin_add, ...) must never have another command run
    /// inside it, whichever socket that one came in on.
    QQueue<Pending> m_queue;
    bool m_running{false};
    bool m_pumpScheduled{false};
};
