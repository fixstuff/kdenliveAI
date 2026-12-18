/*
    SPDX-FileCopyrightText: 2026 James Belcher (fixstuff)

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "mcpprotocol.h"

#include <QJsonDocument>
#include <QStringList>
#include <QUrl>

namespace {

// The protocol revisions this server speaks. A client naming one of them
// gets it echoed back; anything else gets the newest, as the spec asks.
const QStringList &supportedVersions()
{
    static const QStringList versions = {
        QStringLiteral("2024-11-05"),
        QStringLiteral("2025-03-26"),
        QStringLiteral("2025-06-18"),
    };
    return versions;
}

const int parse_error_code = -32700;
const int invalid_request_code = -32600;
const int method_not_found_code = -32601;
const int invalid_params_code = -32602;

// The header block is capped so a client that never sends the blank line
// cannot make the server buffer forever.
const int max_header_bytes = 64 * 1024;

QJsonObject textContent(const QString &text)
{
    QJsonObject content;
    content[QStringLiteral("type")] = QStringLiteral("text");
    content[QStringLiteral("text")] = text;
    return content;
}

} // namespace

/**
    @brief McpProtocol::parseRequest
    A deliberately small HTTP/1.1 parser: request line, headers, and a body
    sized by Content-Length. That is everything an MCP client sends. Chunked
    bodies are refused with 411 rather than half-supported.
*/
McpProtocol::ParseState McpProtocol::parseRequest(QByteArray &buffer, HttpRequest &request, int &error_status, QString &error)
{
    const int header_end = buffer.indexOf("\r\n\r\n");
    if (header_end == -1) {
        if (buffer.size() > max_header_bytes) {
            error_status = 431;
            error = QStringLiteral("request header block too large");
            return Malformed;
        }
        return Incomplete;
    }

    const QList<QByteArray> lines = buffer.left(header_end).split('\n');
    const QList<QByteArray> request_line = lines.first().trimmed().split(' ');
    if (request_line.size() != 3 || !request_line.at(2).startsWith("HTTP/1.")) {
        error_status = 400;
        error = QStringLiteral("malformed request line");
        return Malformed;
    }

    HttpRequest parsed;
    parsed.method = QString::fromLatin1(request_line.at(0));
    // Drop the query string: nothing here is addressed by one.
    const QByteArray target = request_line.at(1);
    const int query = target.indexOf('?');
    parsed.path = QString::fromUtf8(query == -1 ? target : target.left(query));

    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.isEmpty()) {
            continue;
        }
        const int colon = line.indexOf(':');
        if (colon == -1) {
            error_status = 400;
            error = QStringLiteral("malformed header line");
            return Malformed;
        }
        parsed.headers.insert(QString::fromLatin1(line.left(colon)).trimmed().toLower(), QString::fromUtf8(line.mid(colon + 1)).trimmed());
    }

    if (parsed.header(QStringLiteral("transfer-encoding")).contains(QStringLiteral("chunked"), Qt::CaseInsensitive)) {
        error_status = 411;
        error = QStringLiteral("chunked requests are not supported; send Content-Length");
        return Malformed;
    }

    bool length_ok = true;
    const QString length_header = parsed.header(QStringLiteral("content-length"));
    const int content_length = length_header.isEmpty() ? 0 : length_header.toInt(&length_ok);
    if (!length_ok || content_length < 0) {
        error_status = 400;
        error = QStringLiteral("malformed Content-Length");
        return Malformed;
    }
    if (content_length > max_body_bytes) {
        error_status = 413;
        error = QStringLiteral("request body larger than %1 bytes").arg(max_body_bytes);
        return Malformed;
    }

    const int body_start = header_end + 4;
    if (buffer.size() < body_start + content_length) {
        return Incomplete;
    }

    parsed.body = buffer.mid(body_start, content_length);
    buffer.remove(0, body_start + content_length);
    request = parsed;
    return Complete;
}

QString McpProtocol::statusText(int status)
{
    switch (status) {
    case 200:
        return QStringLiteral("OK");
    case 202:
        return QStringLiteral("Accepted");
    case 400:
        return QStringLiteral("Bad Request");
    case 403:
        return QStringLiteral("Forbidden");
    case 404:
        return QStringLiteral("Not Found");
    case 405:
        return QStringLiteral("Method Not Allowed");
    case 411:
        return QStringLiteral("Length Required");
    case 413:
        return QStringLiteral("Payload Too Large");
    case 431:
        return QStringLiteral("Request Header Fields Too Large");
    case 500:
        return QStringLiteral("Internal Server Error");
    default:
        return QStringLiteral("Unknown");
    }
}

QByteArray McpProtocol::serialize(const HttpResponse &response)
{
    QByteArray out;
    out += "HTTP/1.1 " + QByteArray::number(response.status) + ' ' + statusText(response.status).toLatin1() + "\r\n";
    if (!response.body.isEmpty()) {
        out += "Content-Type: " + response.content_type.toLatin1() + "\r\n";
    }
    out += "Content-Length: " + QByteArray::number(response.body.size()) + "\r\n";
    out += response.close ? "Connection: close\r\n" : "Connection: keep-alive\r\n";
    for (auto it = response.headers.constBegin(); it != response.headers.constEnd(); ++it) {
        out += it.key().toLatin1() + ": " + it.value().toUtf8() + "\r\n";
    }
    out += "\r\n";
    out += response.body;
    return out;
}

McpProtocol::McpProtocol(const QString &server_name, const QString &server_version, const QString &instructions, const QJsonArray &tools, Executor executor)
    : m_server_name(server_name)
    , m_server_version(server_version)
    , m_instructions(instructions)
    , m_tools(tools)
    , m_executor(std::move(executor))
{
}

bool McpProtocol::hasTool(const QString &name) const
{
    for (const QJsonValue &value : m_tools) {
        if (value.toObject().value(QStringLiteral("name")).toString() == name) {
            return true;
        }
    }
    return false;
}

/**
    @brief McpProtocol::originAllowed
    The server only ever binds to the loopback interface, but a web page open
    in a browser on this machine can still reach it — the DNS rebinding
    attack the spec warns about. A browser always sends Origin, so refusing
    any Origin that is not this machine closes that door; a native client
    sends none and is unaffected.
*/
bool McpProtocol::originAllowed(const QString &origin)
{
    if (origin.isEmpty()) {
        return true;
    }
    const QString host = QUrl(origin).host().toLower();
    return host == QLatin1String("localhost") || host == QLatin1String("127.0.0.1") || host == QLatin1String("::1");
}

McpProtocol::HttpResponse McpProtocol::handle(const HttpRequest &request) const
{
    HttpResponse response;
    response.close = request.header(QStringLiteral("connection")).compare(QLatin1String("close"), Qt::CaseInsensitive) == 0;

    if (!originAllowed(request.header(QStringLiteral("origin")))) {
        response.status = 403;
        response.content_type = QStringLiteral("text/plain");
        response.body = "origin not allowed\n";
        return response;
    }

    if (request.path == QLatin1String("/mcp")) {
        if (request.method == QLatin1String("POST")) {
            QJsonParseError parse_error;
            const QJsonDocument document = QJsonDocument::fromJson(request.body, &parse_error);
            if (parse_error.error != QJsonParseError::NoError || (!document.isObject() && !document.isArray())) {
                response.status = 400;
                response.body =
                    QJsonDocument(rpcError(QJsonValue(), parse_error_code, QStringLiteral("parse error: ") + parse_error.errorString()))
                        .toJson(QJsonDocument::Compact);
                return response;
            }

            bool has_response = false;
            const QJsonValue result =
                handleJsonRpc(document.isArray() ? QJsonValue(document.array()) : QJsonValue(document.object()), has_response);
            if (!has_response) {
                response.status = 202;
                return response;
            }
            response.body = (result.isArray() ? QJsonDocument(result.toArray()) : QJsonDocument(result.toObject())).toJson(QJsonDocument::Compact);
            return response;
        }

        if (request.method == QLatin1String("DELETE")) {
            // Session termination. There are no sessions, so there is
            // nothing to end, and saying so is friendlier than 405.
            response.status = 200;
            return response;
        }

        response.status = 405;
        response.headers.insert(QStringLiteral("Allow"), QStringLiteral("POST, DELETE"));
        response.content_type = QStringLiteral("text/plain");
        response.body = "this server answers POST only; it does not stream\n";
        return response;
    }

    if (request.path == QLatin1String("/") || request.path == QLatin1String("/health")) {
        response.content_type = QStringLiteral("text/plain; charset=utf-8");
        response.body = QStringLiteral("%1 %2 — Model Context Protocol server\n"
                                       "endpoint: POST /mcp (streamable HTTP, JSON responses)\n"
                                       "tools: %3\n")
                             .arg(m_server_name, m_server_version)
                             .arg(m_tools.size())
                             .toUtf8();
        return response;
    }

    response.status = 404;
    response.content_type = QStringLiteral("text/plain");
    response.body = "not found\n";
    return response;
}

QJsonValue McpProtocol::handleJsonRpc(const QJsonValue &payload, bool &has_response) const
{
    has_response = false;

    if (payload.isArray()) {
        const QJsonArray batch = payload.toArray();
        if (batch.isEmpty()) {
            has_response = true;
            return rpcError(QJsonValue(), invalid_request_code, QStringLiteral("empty batch"));
        }
        QJsonArray responses;
        for (const QJsonValue &item : batch) {
            bool item_has_response = false;
            if (!item.isObject()) {
                responses << rpcError(QJsonValue(), invalid_request_code, QStringLiteral("a request must be an object"));
                continue;
            }
            const QJsonObject reply = dispatch(item.toObject(), item_has_response);
            if (item_has_response) {
                responses << reply;
            }
        }
        has_response = !responses.isEmpty();
        return responses;
    }

    return dispatch(payload.toObject(), has_response);
}

QJsonObject McpProtocol::dispatch(const QJsonObject &request, bool &has_response) const
{
    const QJsonValue id = request.value(QStringLiteral("id"));
    const bool is_notification = id.isUndefined() || id.isNull();
    has_response = !is_notification;

    // A response to a request this server never made: nothing to do.
    if (!request.contains(QStringLiteral("method"))) {
        if (request.contains(QStringLiteral("result")) || request.contains(QStringLiteral("error"))) {
            has_response = false;
            return QJsonObject();
        }
        has_response = true;
        return rpcError(id, invalid_request_code, QStringLiteral("missing method"));
    }

    if (request.value(QStringLiteral("jsonrpc")).toString() != QLatin1String("2.0")) {
        has_response = true;
        return rpcError(id, invalid_request_code, QStringLiteral("jsonrpc must be \"2.0\""));
    }

    const QString method = request.value(QStringLiteral("method")).toString();
    const QJsonObject params = request.value(QStringLiteral("params")).toObject();

    if (method.startsWith(QLatin1String("notifications/"))) {
        has_response = false;
        return QJsonObject();
    }
    if (is_notification) {
        // A request without an id cannot be answered; the client asked for
        // nothing back, so it gets nothing back.
        return QJsonObject();
    }

    if (method == QLatin1String("initialize")) {
        QString version = params.value(QStringLiteral("protocolVersion")).toString();
        if (!supportedVersions().contains(version)) {
            version = supportedVersions().last();
        }

        QJsonObject tools_capability;
        tools_capability[QStringLiteral("listChanged")] = false;
        QJsonObject capabilities;
        capabilities[QStringLiteral("tools")] = tools_capability;

        QJsonObject server_info;
        server_info[QStringLiteral("name")] = m_server_name;
        server_info[QStringLiteral("version")] = m_server_version;

        QJsonObject result;
        result[QStringLiteral("protocolVersion")] = version;
        result[QStringLiteral("capabilities")] = capabilities;
        result[QStringLiteral("serverInfo")] = server_info;
        if (!m_instructions.isEmpty()) {
            result[QStringLiteral("instructions")] = m_instructions;
        }
        return rpcResult(id, result);
    }

    if (method == QLatin1String("ping")) {
        return rpcResult(id, QJsonObject());
    }

    if (method == QLatin1String("tools/list")) {
        QJsonObject result;
        result[QStringLiteral("tools")] = m_tools;
        return rpcResult(id, result);
    }

    if (method == QLatin1String("tools/call")) {
        const QString name = params.value(QStringLiteral("name")).toString();
        QString error;
        const QJsonObject result = callTool(name, params.value(QStringLiteral("arguments")).toObject(), error);
        if (!error.isEmpty()) {
            return rpcError(id, invalid_params_code, error);
        }
        return rpcResult(id, result);
    }

    // Not offered, but a client that asks anyway deserves an empty list
    // rather than an error it has to special-case.
    if (method == QLatin1String("resources/list")) {
        QJsonObject result;
        result[QStringLiteral("resources")] = QJsonArray();
        return rpcResult(id, result);
    }
    if (method == QLatin1String("resources/templates/list")) {
        QJsonObject result;
        result[QStringLiteral("resourceTemplates")] = QJsonArray();
        return rpcResult(id, result);
    }
    if (method == QLatin1String("prompts/list")) {
        QJsonObject result;
        result[QStringLiteral("prompts")] = QJsonArray();
        return rpcResult(id, result);
    }

    return rpcError(id, method_not_found_code, QStringLiteral("method not found: ") + method);
}

/**
    @brief McpProtocol::callTool
    The tool name is the command's action and the arguments are its fields,
    so the command object is the arguments with the action added. An image
    the command produced (frame_screenshot) travels as png_base64 in the
    result; here it becomes a proper image content block, so the client sees
    the picture instead of a wall of base64.
*/
QJsonObject McpProtocol::callTool(const QString &name, const QJsonObject &arguments, QString &error) const
{
    error.clear();
    if (!hasTool(name)) {
        error = QStringLiteral("unknown tool: ") + name;
        return QJsonObject();
    }

    QJsonObject command = arguments;
    command[QStringLiteral("action")] = name;

    QJsonObject result;
    QString command_error;
    QJsonArray content;
    QJsonObject reply;

    if (!m_executor || !m_executor(command, result, command_error)) {
        content << textContent(command_error.isEmpty() ? QStringLiteral("the command failed") : command_error);
        // A failed command may still say what it got done first (a batch's
        // per-command results); the client needs that to know what to undo.
        if (!result.isEmpty()) {
            content << textContent(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
        }
        reply[QStringLiteral("content")] = content;
        reply[QStringLiteral("isError")] = true;
        return reply;
    }

    if (result.contains(QStringLiteral("png_base64"))) {
        QJsonObject image;
        image[QStringLiteral("type")] = QStringLiteral("image");
        image[QStringLiteral("data")] = result.take(QStringLiteral("png_base64")).toString();
        image[QStringLiteral("mimeType")] = result.contains(QStringLiteral("mime")) ? result.take(QStringLiteral("mime")).toString() : QStringLiteral("image/png");
        content << image;
    }
    content << textContent(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));

    reply[QStringLiteral("content")] = content;
    reply[QStringLiteral("isError")] = false;
    return reply;
}

QJsonObject McpProtocol::rpcResult(const QJsonValue &id, const QJsonValue &result)
{
    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id;
    response[QStringLiteral("result")] = result;
    return response;
}

QJsonObject McpProtocol::rpcError(const QJsonValue &id, int code, const QString &message)
{
    QJsonObject error;
    error[QStringLiteral("code")] = code;
    error[QStringLiteral("message")] = message;

    QJsonObject response;
    response[QStringLiteral("jsonrpc")] = QStringLiteral("2.0");
    response[QStringLiteral("id")] = id.isUndefined() ? QJsonValue() : id;
    response[QStringLiteral("error")] = error;
    return response;
}
