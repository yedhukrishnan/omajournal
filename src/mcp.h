#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QStringList>
#include <cstdio>
#include <optional>

#include "inbox.h"

// A local MCP server over stdio for one agent (`omajournal mcp --as <name>`):
// JSON-RPC 2.0, one message per line, with tools that wrap Inbox. The name is
// fixed when the agent's host starts it, and no tool takes one, so an agent
// can't act as another. Hand-written, since the protocol it needs is small.
class McpServer {
public:
    explicit McpServer(const QString &name, const QString &keyDirectory = Agents::keyDirectory());

    // The answer to one line, or nothing for a notification.
    std::optional<QJsonObject> handleLine(const QByteArray &line);
    std::optional<QJsonObject> handle(const QJsonValue &message);
    // Reads lines from in until it closes, answering each on out.
    int serve(FILE *in, FILE *out);

    // The protocol versions it can speak, newest last.
    static QStringList protocolVersions();

private:
    QJsonObject tools() const;
    QJsonObject callTool(const QString &tool, const QJsonObject &arguments);

    QString m_name;
    QString m_keyDirectory;
};
