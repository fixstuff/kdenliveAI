/*
    SPDX-FileCopyrightText: 2026 kdenliveAI contributors

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include "mcpprotocol.h"

#include <QByteArray>
#include <QHash>
#include <QObject>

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
    void handleRequest(QTcpSocket *socket, const McpProtocol::HttpRequest &request);
    void respond(QTcpSocket *socket, const McpProtocol::HttpResponse &response);

    QTcpServer *m_server;
    McpProtocol m_protocol;
    QHash<QTcpSocket *, QByteArray> m_buffers;
    /// A request has been queued for this socket and not answered yet; the
    /// next pipelined request waits its turn.
    QHash<QTcpSocket *, bool> m_busy;
};
