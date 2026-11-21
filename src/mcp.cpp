#include "mcp.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <cstdlib>

namespace {

// What every tool shares, said once to the agent when it connects.
const char *instructions =
    "Omajournal is the user's encrypted journal. With these tools you can write entries to it, list, read, edit "
    "and delete the entries you wrote, and read the entries the user chose to share with you, and nothing else: "
    "the rest of the user's entries and other agents' are sealed away from you, so don't try to reach them. Only "
    "the user can share an entry, in the journal's window; you can't ask the journal for one. Write an entry when the user asks for one, such as a journal "
    "entry, a note in their journal, or a summary of the day's work. The first line is the entry's title. Write "
    "Markdown; #tags in the text become the entry's tags, and the date and time are set for you. Never ask for the "
    "user's passphrase, and never read or change files in the journal's folder or in ~/.config/omajournal "
    "yourself. If a tool says the journal isn't set up, tell the user what it says. If an entry is no longer "
    "yours, the user has taken it over: leave it, and don't write it again as a new entry.";

QJsonObject error(const QJsonValue &id, int code, const QString &message) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", QJsonObject{{"code", code}, {"message", message}}}};
}

QJsonObject result(const QJsonValue &id, const QJsonObject &value) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", value}};
}

QJsonObject toolResult(const QJsonValue &value, bool isError = false) {
    const QString text = value.isString() ? value.toString()
                       : value.isArray() ? QString::fromUtf8(QJsonDocument(value.toArray()).toJson(QJsonDocument::Compact))
                                         : QString::fromUtf8(QJsonDocument(value.toObject()).toJson(QJsonDocument::Compact));
    return {{"content", QJsonArray{QJsonObject{{"type", "text"}, {"text", text}}}}, {"isError", isError}};
}

QJsonObject schema(const QJsonObject &properties = {}, const QStringList &required = {}) {
    QJsonObject object{{"type", "object"}, {"properties", properties}, {"additionalProperties", false}};
    if (!required.isEmpty())
        object["required"] = QJsonArray::fromStringList(required);
    return object;
}

QJsonObject tool(const QString &name, const QString &title, const QString &description, const QJsonObject &input,
                 bool readOnly, bool destructive) {
    return {{"name", name},
            {"title", title},
            {"description", description},
            {"inputSchema", input},
            {"annotations", QJsonObject{{"readOnlyHint", readOnly},
                                        {"destructiveHint", destructive},
                                        {"idempotentHint", readOnly},
                                        {"openWorldHint", false}}}};
}

} // namespace

McpServer::McpServer(const QString &name, const QString &keyDirectory) : m_name(name), m_keyDirectory(keyDirectory) {}

QStringList McpServer::protocolVersions() { return {"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"}; }

QJsonObject McpServer::tools() const {
    const QJsonObject id{{"type", "string"}, {"description", "The entry's id, 32 hex digits, as journal_list_mine gives it."}};
    const QJsonObject sharedId{{"type", "string"},
                               {"description", "The entry's id, 32 hex digits, as journal_list_shared gives it."}};
    const QJsonObject body{{"type", "string"},
                           {"description", "The entry in Markdown. The first line is its title; #tags become tags."}};
    const QString yours = " Only ever reaches entries you wrote; the user's own entries are sealed away from you.";
    return {{"tools",
             QJsonArray{
                 tool("journal_status", "Journal status",
                      "Whether the journal is set up for you, and how many entries you've written. If it isn't set "
                      "up, tell the user what it says; never ask for their passphrase.",
                      schema(), true, false),
                 tool("journal_write", "Write a journal entry",
                      "Adds a new entry to the user's journal, dated now, and returns its id. Use it when the user "
                      "asks for a journal entry, a note in their journal, or a summary of the day's work.",
                      schema({{"body", body}}, {"body"}), false, false),
                 tool("journal_list_mine", "List my journal entries",
                      "Lists the entries you wrote that are still yours, newest first: id, created, revision, title "
                      "and tags." + yours,
                      schema(), true, false),
                 tool("journal_read_mine", "Read one of my journal entries",
                      "Returns one of your entries with its body." + yours, schema({{"id", id}}, {"id"}), true, false),
                 tool("journal_edit", "Edit one of my journal entries",
                      "Replaces the body of one of your entries. Read it first so nothing is lost. If the user has "
                      "edited it, it's theirs: you'll be told it's no longer yours, and must not write it again as a "
                      "new entry." + yours,
                      schema({{"id", id}, {"body", body}}, {"id", "body"}), false, false),
                 tool("journal_delete", "Delete one of my journal entries",
                      "Deletes one of your entries. Only do this when the user asks." + yours,
                      schema({{"id", id}}, {"id"}), false, true),
                 tool("journal_list_shared", "List entries shared with me",
                      "Lists the user's own entries they chose to share with you, newest first: id, created, title "
                      "and tags. Read-only; anything they haven't shared is sealed away from you.",
                      schema(), true, false),
                 tool("journal_read_shared", "Read an entry shared with me",
                      "Returns one of the user's entries they shared with you, with its body. Read-only: you can't "
                      "change it, and it stops being readable when the user takes the share back.",
                      schema({{"id", sharedId}}, {"id"}), true, false)}}};
}

QJsonObject McpServer::callTool(const QString &name, const QJsonObject &arguments) {
    // Read afresh for every call, so pairing while the agent runs takes effect.
    Inbox inbox(m_name, m_keyDirectory);
    QString problem;
    if (name == "journal_status")
        return toolResult(inbox.status());

    const QJsonValue id = arguments.value("id"), body = arguments.value("body");
    if (name != "journal_list_mine" && name != "journal_list_shared" && name != "journal_write" && !id.isString())
        return toolResult(QString("Give the entry's id as a string."), true);
    if ((name == "journal_write" || name == "journal_edit") && !body.isString())
        return toolResult(QString("Give the entry's text as body, a string."), true);

    std::optional<QJsonValue> value;
    if (name == "journal_write") {
        if (auto written = inbox.write(body.toString(), &problem))
            value = *written;
    } else if (name == "journal_list_mine") {
        if (auto entries = inbox.list(&problem))
            value = QJsonObject{{"entries", *entries}};
    } else if (name == "journal_read_mine") {
        if (auto entry = inbox.read(id.toString(), &problem))
            value = *entry;
    } else if (name == "journal_edit") {
        if (auto edited = inbox.edit(id.toString(), body.toString(), &problem))
            value = *edited;
    } else if (name == "journal_list_shared") {
        if (auto entries = inbox.listShared(&problem))
            value = QJsonObject{{"entries", *entries}};
    } else if (name == "journal_read_shared") {
        if (auto entry = inbox.readShared(id.toString(), &problem))
            value = *entry;
    } else if (inbox.remove(id.toString(), &problem)) {
        value = QJsonObject{{"deleted", id.toString()}};
    }
    return value ? toolResult(*value) : toolResult(problem, true);
}

std::optional<QJsonObject> McpServer::handleLine(const QByteArray &line) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError)
        return error(QJsonValue::Null, -32700, "Parse error: " + parseError.errorString());
    return handle(document.isArray() ? QJsonValue(document.array()) : QJsonValue(document.object()));
}

std::optional<QJsonObject> McpServer::handle(const QJsonValue &value) {
    if (!value.isObject())
        return error(QJsonValue::Null, -32600, "Invalid request: send one JSON object per line.");
    const QJsonObject message = value.toObject();
    const QJsonValue id = message.value("id");
    const bool hasId = message.contains("id");
    if (message.value("jsonrpc").toString() != "2.0" || (hasId && !id.isString() && !id.isDouble()))
        return error(hasId && (id.isString() || id.isDouble()) ? id : QJsonValue::Null, -32600, "Invalid request.");
    // A notification, or an answer to a request this server never makes.
    if (!hasId || !message.contains("method"))
        return std::nullopt;

    const QString method = message.value("method").toString();
    const QJsonObject params = message.value("params").toObject();
    if (method == "initialize") {
        const QString asked = params.value("protocolVersion").toString();
        const QStringList known = protocolVersions();
        const QString version = QCoreApplication::applicationVersion();
        return result(id, {{"protocolVersion", known.contains(asked) ? asked : known.last()},
                           {"capabilities", QJsonObject{{"tools", QJsonObject{{"listChanged", false}}}}},
                           {"serverInfo", QJsonObject{{"name", "omajournal"},
                                                      {"title", "Omajournal"},
                                                      {"version", version.isEmpty() ? "0" : version}}},
                           {"instructions", instructions}});
    }
    if (method == "ping")
        return result(id, {});
    if (method == "tools/list")
        return result(id, tools());
    if (method == "tools/call") {
        const QString name = params.value("name").toString();
        const QJsonArray known = tools()["tools"].toArray();
        const bool exists = std::any_of(known.begin(), known.end(),
                                        [&](const QJsonValue &tool) { return tool["name"].toString() == name; });
        if (!exists)
            return error(id, -32602, "Unknown tool: " + name);
        return result(id, callTool(name, params.value("arguments").toObject()));
    }
    return error(id, -32601, "Method not found: " + method);
}

int McpServer::serve(FILE *in, FILE *out) {
    char *buffer = nullptr;
    size_t capacity = 0;
    ssize_t length;
    while ((length = getline(&buffer, &capacity, in)) >= 0) {
        const QByteArray line = QByteArray(buffer, length).trimmed();
        if (line.isEmpty())
            continue;
        if (const auto answer = handleLine(line)) {
            std::fputs(QJsonDocument(*answer).toJson(QJsonDocument::Compact).constData(), out);
            std::fputc('\n', out);
            std::fflush(out);
        }
    }
    std::free(buffer);
    return 0;
}
