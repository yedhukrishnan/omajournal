#include "inbox.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <algorithm>

#include "entrymodel.h"

// What this says is plain English rather than tr(): an agent reads it, and
// passes it on to the user in its own words.

Inbox::Inbox(const QString &name, const QString &keyDirectory) : m_name(name) {
    const QString pairCommand = "Ask the user to run `omajournal agents pair " + name
                              + "` in their own terminal. It needs their passphrase, which you must never ask for.";
    if (!Agents::validName(name)) {
        m_problem = "\"" + name + "\" can't be an agent's name: use lower case letters, digits, _ and -.";
        return;
    }
    const QString path = Agents::keyFilePath(keyDirectory, name);
    if (!QFileInfo::exists(path)) {
        m_problem = "The journal isn't set up for " + name + " yet. " + pairCommand;
        return;
    }
    QString error;
    m_key = Agents::readKeyFile(path, &error);
    if (m_key && m_key->name != name)
        m_key.reset();
    if (!m_key) {
        m_problem = name + "'s key file can't be read. " + pairCommand;
        return;
    }
    if (!QFileInfo::exists(m_key->journal + "/journal.key")) {
        m_key.reset();
        m_problem = "The journal " + name + " was paired with isn't where it was. " + pairCommand;
        return;
    }
    m_signPublicKey = Crypto::signPublicKey(m_key->keys.signSeed);
}

QJsonObject Inbox::status() const {
    QJsonObject status{{"name", m_name}, {"paired", paired()}};
    if (!paired()) {
        status["problem"] = m_problem;
        return status;
    }
    QString error;
    const auto entries = list(&error);
    status["entries"] = entries ? int(entries->size()) : 0;
    const auto shared = listShared(&error);
    status["shared"] = shared ? int(shared->size()) : 0;
    return status;
}

QString Inbox::filePath(const QString &id, const QString &suffix) const {
    return Agents::inboxPath(m_key->journal) + "/" + id + suffix;
}

bool Inbox::checkBody(const QString &body, QString *error) const {
    if (body.trimmed().isEmpty()) {
        *error = "The entry is empty. Write its text in body.";
        return false;
    }
    if (body.toUtf8().size() > maxBodySize) {
        *error = QString("The entry is too long: at most %1 KiB.").arg(maxBodySize / 1024);
        return false;
    }
    return true;
}

bool Inbox::save(const Entry &entry, QString *error) {
    const QString folder = Agents::inboxPath(m_key->journal);
    if (!QDir().mkpath(folder)) {
        *error = "Couldn't make the journal's folder for agents.";
        return false;
    }
    QFile::setPermissions(folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    QByteArray plaintext = EntryStore::serialize(entry);
    const QByteArray encrypted = Crypto::encryptAgentFile(m_key->keys, m_key->inboxPublicKey, plaintext);
    Crypto::wipe(plaintext);
    QSaveFile file(filePath(entry.id, ".oma"));
    file.setDirectWriteFallback(false);
    if (encrypted.isEmpty() || !file.open(QIODevice::WriteOnly)
        || !file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) || file.write(encrypted) != encrypted.size()
        || !file.commit()) {
        *error = "Couldn't save the entry: " + file.errorString();
        return false;
    }
    return true;
}

std::optional<Entry> Inbox::open(const QString &id, QString *error) const {
    if (!paired()) {
        *error = m_problem;
        return std::nullopt;
    }
    if (!Agents::validId(id)) {
        *error = "\"" + id + "\" isn't an entry id: ids are 32 hex digits, as journal_list_mine gives them.";
        return std::nullopt;
    }
    if (QFileInfo::exists(filePath(id, ".gone"))) {
        *error = "This entry is no longer yours: the user edited it, so it's theirs now and you can't read or "
                 "change it. Don't write it again as a new entry.";
        return std::nullopt;
    }
    const QString notFound = "None of your entries has the id " + id + ".";
    QFile file(filePath(id, ".oma"));
    if (!file.open(QIODevice::ReadOnly)) {
        *error = notFound;
        return std::nullopt;
    }
    const QByteArray bytes = file.readAll();
    // Another agent's entry is not found, the same as one that isn't there.
    if (Agents::signerOf(bytes) != m_signPublicKey) {
        *error = notFound;
        return std::nullopt;
    }
    QString cryptoError;
    auto opened = Crypto::decryptAgentFile(bytes, Crypto::boxKeyPairFromSeed(m_key->keys.boxSeed), false, &cryptoError);
    if (!opened) {
        *error = "The entry can't be opened: " + cryptoError;
        return std::nullopt;
    }
    auto entry = EntryStore::parse(id, opened->plaintext, &cryptoError);
    Crypto::wipe(opened->plaintext);
    if (!entry || entry->author != m_name) {
        *error = notFound;
        return std::nullopt;
    }
    return entry;
}

std::optional<QJsonObject> Inbox::write(const QString &text, QString *error) {
    if (!paired()) {
        *error = m_problem;
        return std::nullopt;
    }
    QString body = text;
    body.replace("\r\n", "\n");
    if (!checkBody(body, error))
        return std::nullopt;
    Entry entry(EntryStore::newId(), EntryStore::now(), body);
    entry.author = m_name;
    entry.revision = 1;
    if (!save(entry, error))
        return std::nullopt;
    return QJsonObject{{"id", entry.id}, {"created", entry.created.toString(Qt::ISODate)}};
}

std::optional<QJsonArray> Inbox::list(QString *error) const {
    if (!paired()) {
        *error = m_problem;
        return std::nullopt;
    }
    QList<Entry> entries;
    const QDir dir(Agents::inboxPath(m_key->journal));
    for (const QFileInfo &info : dir.entryInfoList({"*.oma"}, QDir::Files, QDir::Name)) {
        const QString id = info.fileName().chopped(4);
        QString ignored;
        // Only this agent's own files; the rest aren't opened at all.
        if (Agents::validId(id))
            if (auto entry = open(id, &ignored))
                entries << *entry;
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.created != b.created ? a.created > b.created : a.id < b.id; });
    QJsonArray array;
    for (const Entry &entry : entries)
        array << QJsonObject{{"id", entry.id},
                             {"created", entry.created.toString(Qt::ISODate)},
                             {"revision", entry.revision},
                             {"title", EntryModel::title(entry.body)},
                             {"tags", QJsonArray::fromStringList(entry.allTags())}};
    return array;
}

std::optional<QJsonObject> Inbox::read(const QString &id, QString *error) const {
    const auto entry = open(id.trimmed(), error);
    if (!entry)
        return std::nullopt;
    return QJsonObject{{"id", entry->id},
                       {"created", entry->created.toString(Qt::ISODate)},
                       {"revision", entry->revision},
                       {"tags", QJsonArray::fromStringList(entry->allTags())},
                       {"body", entry->body}};
}

std::optional<QJsonObject> Inbox::edit(const QString &id, const QString &text, QString *error) {
    auto entry = open(id.trimmed(), error);
    if (!entry)
        return std::nullopt;
    QString body = text;
    body.replace("\r\n", "\n");
    if (!checkBody(body, error))
        return std::nullopt;
    entry->body = body;
    ++entry->revision;
    if (!save(*entry, error))
        return std::nullopt;
    return QJsonObject{{"id", entry->id}, {"revision", entry->revision}};
}

bool Inbox::remove(const QString &id, QString *error) {
    const auto entry = open(id.trimmed(), error);
    if (!entry)
        return false;
    if (!QFile::remove(filePath(entry->id, ".oma"))) {
        *error = "Couldn't delete the entry.";
        return false;
    }
    return true;
}

std::optional<Entry> Inbox::openShared(const QString &id, QString *error) const {
    if (!paired()) {
        *error = m_problem;
        return std::nullopt;
    }
    const QString notShared = "The user hasn't shared an entry with the id " + id
                            + " with you. Only they can share one, in the journal's window.";
    if (!Agents::validId(id)) {
        *error = "\"" + id + "\" isn't an entry id: ids are 32 hex digits, as journal_list_shared gives them.";
        return std::nullopt;
    }
    QFile file(Agents::sharedPath(m_key->journal, m_name) + "/" + id + ".oms");
    if (!file.open(QIODevice::ReadOnly)) {
        *error = notShared;
        return std::nullopt;
    }
    QString cryptoError;
    auto plaintext = Crypto::decryptSharedFile(file.readAll(), Crypto::boxKeyPairFromSeed(m_key->keys.boxSeed),
                                               m_key->inboxPublicKey, id, &cryptoError);
    if (!plaintext) {
        *error = notShared;
        return std::nullopt;
    }
    auto entry = EntryStore::parse(id, *plaintext, &cryptoError);
    Crypto::wipe(*plaintext);
    if (!entry) {
        *error = "The shared entry can't be read: " + cryptoError;
        return std::nullopt;
    }
    return entry;
}

std::optional<QJsonArray> Inbox::listShared(QString *error) const {
    if (!paired()) {
        *error = m_problem;
        return std::nullopt;
    }
    QList<Entry> entries;
    const QDir dir(Agents::sharedPath(m_key->journal, m_name));
    for (const QFileInfo &info : dir.entryInfoList({"*.oms"}, QDir::Files, QDir::Name)) {
        const QString id = info.fileName().chopped(4);
        QString ignored;
        if (Agents::validId(id))
            if (auto entry = openShared(id, &ignored))
                entries << *entry;
    }
    std::sort(entries.begin(), entries.end(),
              [](const Entry &a, const Entry &b) { return a.created != b.created ? a.created > b.created : a.id < b.id; });
    QJsonArray array;
    for (const Entry &entry : entries)
        array << QJsonObject{{"id", entry.id},
                             {"created", entry.created.toString(Qt::ISODate)},
                             {"title", EntryModel::title(entry.body)},
                             {"tags", QJsonArray::fromStringList(entry.allTags())}};
    return array;
}

std::optional<QJsonObject> Inbox::readShared(const QString &id, QString *error) const {
    const auto entry = openShared(id.trimmed(), error);
    if (!entry)
        return std::nullopt;
    return QJsonObject{{"id", entry->id},
                       {"created", entry->created.toString(Qt::ISODate)},
                       {"tags", QJsonArray::fromStringList(entry->allTags())},
                       {"body", entry->body}};
}
