#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <optional>

#include "agents.h"

// What one paired agent can do with the journal, and nothing more: write
// entries, list, read, edit and delete the ones it wrote, and read the ones
// you shared with it. It holds only the agent's key file, never the master
// key or the passphrase, so it can't open anything else of yours or another
// agent's. The MCP server is built on it.
class Inbox {
public:
    // The agent's key file is <keyDirectory>/<name>.key.
    explicit Inbox(const QString &name, const QString &keyDirectory = Agents::keyDirectory());

    QString name() const { return m_name; }
    bool paired() const { return m_key.has_value(); }
    // Why the agent can't write yet, for the agent to pass on; empty once paired.
    QString problem() const { return m_problem; }

    // The largest body an entry may have, in bytes of UTF-8.
    static constexpr int maxBodySize = 256 * 1024;

    QJsonObject status() const;
    // {id, created}
    std::optional<QJsonObject> write(const QString &body, QString *error);
    // [{id, created, revision, title, tags}], newest first.
    std::optional<QJsonArray> list(QString *error) const;
    // {id, created, revision, tags, body}
    std::optional<QJsonObject> read(const QString &id, QString *error) const;
    // Replaces the body and adds one to the revision; {id, revision}.
    std::optional<QJsonObject> edit(const QString &id, const QString &body, QString *error);
    bool remove(const QString &id, QString *error);
    // Your entries shared with this agent: [{id, created, title, tags}],
    // newest first; and one of them, {id, created, tags, body}.
    std::optional<QJsonArray> listShared(QString *error) const;
    std::optional<QJsonObject> readShared(const QString &id, QString *error) const;

private:
    std::optional<Entry> open(const QString &id, QString *error) const;
    std::optional<Entry> openShared(const QString &id, QString *error) const;
    bool save(const Entry &entry, QString *error);
    bool checkBody(const QString &body, QString *error) const;
    QString filePath(const QString &id, const QString &suffix) const;

    QString m_name;
    QString m_problem;
    std::optional<Agents::KeyFile> m_key;
    QByteArray m_signPublicKey;
};
