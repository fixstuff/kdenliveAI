/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <functional>

/**
    @class McpProtocol
    The Model Context Protocol in its streamable HTTP form, as one plain
    object that knows nothing about sockets and nothing about Kdenlive: HTTP
    bytes in, HTTP bytes out, and a callback that runs a tool.

    Keeping it free of both lets a unit test (or a script) drive the whole
    protocol with a stub executor, and lets McpServer stay a thin QTcpServer
    wrapper.

    What is implemented is the subset an MCP client actually uses against a
    tool server: initialize, ping, tools/list, tools/call, and the
    notifications a client sends on the way. Every request is answered in the
    HTTP response itself (the spec allows plain JSON instead of SSE), so there
    are no sessions and nothing to resume.
*/
class McpProtocol
{
public:
    /// Runs one command. Same contract as AiCommands::execute.
    using Executor = std::function<bool(const QJsonObject &command, QJsonObject &result, QString &error)>;

    struct HttpRequest
    {
        QString method;
        QString path;
        QHash<QString, QString> headers; ///< names lower-cased
        QByteArray body;

        QString header(const QString &name) const { return headers.value(name.toLower()); }
    };

    struct HttpResponse
    {
        int status = 200;
        QString content_type = QStringLiteral("application/json");
        QByteArray body;
        QHash<QString, QString> headers; ///< extra headers
        bool close = false;              ///< close the connection after sending
    };

    enum ParseState { Incomplete, Complete, Malformed };

    /// The largest request body accepted. A batch of a few thousand commands
    /// is well under a megabyte; this only stops a runaway.
    static const int max_body_bytes = 64 * 1024 * 1024;

    /**
        Take one HTTP request off the front of buffer.
        @param buffer : bytes received so far; a Complete request is removed
        from it, so call again for pipelined requests
        @param request : filled when Complete
        @param error_status : the HTTP status to answer when Malformed
        @param error : human readable reason when Malformed
    */
    static ParseState parseRequest(QByteArray &buffer, HttpRequest &request, int &error_status, QString &error);

    static QByteArray serialize(const HttpResponse &response);
    static QString statusText(int status);

    McpProtocol(const QString &server_name, const QString &server_version, const QString &instructions, const QJsonArray &tools, Executor executor);

    /// Route one HTTP request: /mcp for the protocol, / for humans.
    HttpResponse handle(const HttpRequest &request) const;

    /**
        Handle a decoded JSON-RPC payload — one request object or a batch
        array.
        @param has_response : false when the payload was only notifications
        and nothing is to be sent back
        @return the response object, or an array for a batch
    */
    QJsonValue handleJsonRpc(const QJsonValue &payload, bool &has_response) const;

    /**
        Run one tool the MCP way: the result of tools/call, with the
        command's failure reported as an isError result rather than a
        protocol error, because a failed command is the client's problem to
        reason about, not a broken connection.
        @param name : the tool name (the command's action)
        @param arguments : the command's fields
        @param error : filled when the tool does not exist, in which case the
        return value is empty and the caller answers -32602
    */
    QJsonObject callTool(const QString &name, const QJsonObject &arguments, QString &error) const;

    QJsonArray tools() const { return m_tools; }
    bool hasTool(const QString &name) const;

    static QJsonObject rpcResult(const QJsonValue &id, const QJsonValue &result);
    static QJsonObject rpcError(const QJsonValue &id, int code, const QString &message);

private:
    QJsonObject dispatch(const QJsonObject &request, bool &has_response) const;
    static bool originAllowed(const QString &origin);

    QString m_server_name;
    QString m_server_version;
    QString m_instructions;
    QJsonArray m_tools;
    Executor m_executor;
};
