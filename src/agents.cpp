#include "agents.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <functional>

namespace Agents {

namespace {

const QString keyFormat = "omajournal-agent";
const QString listFormat = "omajournal-agents";
constexpr int publicKeySize = 32;

QString base64(const QByteArray &bytes) { return QString::fromLatin1(bytes.toBase64()); }
QByteArray unbase64(const QJsonValue &value) { return QByteArray::fromBase64(value.toString().toLatin1()); }

QByteArray secretBytes(const Crypto::SecretKey &key) {
    return QByteArray(reinterpret_cast<const char *>(key.data()), Crypto::SecretKey::size);
}

void fail(QString *error, const QString &message) {
    if (error)
        *error = message;
}

// Written whole or not at all, readable by the owner only.
bool writePrivate(const QString &path, const QByteArray &bytes, QString *error) {
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
        || file.write(bytes) != bytes.size() || !file.commit()) {
        fail(error, file.errorString());
        return false;
    }
    return true;
}

bool makePrivateFolder(const QString &path, QString *error) {
    if (!QDir().mkpath(path)) {
        fail(error, QObject::tr("Couldn't make the folder %1.").arg(path));
        return false;
    }
    QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return true;
}

} // namespace

bool validName(const QString &name) {
    static const QRegularExpression pattern("^[a-z][a-z0-9_-]{0,31}$");
    return pattern.match(name).hasMatch();
}

bool validId(const QString &id) {
    static const QRegularExpression pattern("^[0-9a-f]{32}$");
    return pattern.match(id).hasMatch();
}

QString keyDirectory() { return QDir::homePath() + "/.config/omajournal/agents"; }
QString keyFilePath(const QString &directory, const QString &name) { return directory + "/" + name + ".key"; }
QString inboxPath(const QString &journal) { return journal + "/a"; }
QString listPath(const QString &journal) { return journal + "/agents.omj"; }
QString sharedPath(const QString &journal, const QString &name) { return journal + "/s/" + name; }

std::optional<KeyFile> readKeyFile(const QString &path, QString *error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        fail(error, file.errorString());
        return std::nullopt;
    }
    QByteArray text = file.readAll();
    const QJsonObject object = QJsonDocument::fromJson(text).object();
    Crypto::wipe(text);
    KeyFile key;
    key.name = object["name"].toString();
    key.journal = object["journal"].toString();
    key.inboxPublicKey = unbase64(object["inbox"]);
    QByteArray box = unbase64(object["box"]), sign = unbase64(object["sign"]);
    const bool valid = object["format"].toString() == keyFormat && object["version"].toInt() == 1
                    && validName(key.name) && QDir::isAbsolutePath(key.journal)
                    && key.inboxPublicKey.size() == publicKeySize && box.size() == int(Crypto::SecretKey::size)
                    && sign.size() == int(Crypto::SecretKey::size);
    if (valid)
        key.keys = {Crypto::SecretKey::fromBytes(box), Crypto::SecretKey::fromBytes(sign)};
    Crypto::wipe(box);
    Crypto::wipe(sign);
    if (!valid) {
        fail(error, QObject::tr("%1 isn't an agent's key file.").arg(path));
        return std::nullopt;
    }
    return key;
}

bool writeKeyFile(const QString &path, const KeyFile &key, QString *error) {
    if (!makePrivateFolder(QFileInfo(path).path(), error))
        return false;
    QByteArray box = secretBytes(key.keys.boxSeed), sign = secretBytes(key.keys.signSeed);
    QByteArray text = QJsonDocument(QJsonObject{{"format", keyFormat},
                                                {"version", 1},
                                                {"name", key.name},
                                                {"journal", key.journal},
                                                {"inbox", base64(key.inboxPublicKey)},
                                                {"box", base64(box)},
                                                {"sign", base64(sign)}})
                          .toJson();
    Crypto::wipe(box);
    Crypto::wipe(sign);
    const bool written = writePrivate(path, text, error);
    Crypto::wipe(text);
    return written;
}

std::optional<QList<Paired>> readList(const QString &journal, const Crypto::SecretKey &masterKey, QString *error) {
    QFile file(listPath(journal));
    if (!file.exists())
        return QList<Paired>();
    if (!file.open(QIODevice::ReadOnly)) {
        fail(error, file.errorString());
        return std::nullopt;
    }
    QString decryptError;
    const auto plaintext = Crypto::decryptFile(masterKey, file.readAll(), &decryptError);
    if (!plaintext) {
        fail(error, QObject::tr("The list of agents can't be read: %1").arg(decryptError));
        return std::nullopt;
    }
    const QJsonObject object = QJsonDocument::fromJson(*plaintext).object();
    if (object["format"].toString() != listFormat || object["version"].toInt() != 1) {
        fail(error, QObject::tr("The list of agents is in a format this version can't read."));
        return std::nullopt;
    }
    QList<Paired> list;
    for (const QJsonValue &value : object["agents"].toArray()) {
        Paired agent;
        agent.name = value["name"].toString();
        agent.boxPublicKey = unbase64(value["box"]);
        agent.signPublicKey = unbase64(value["sign"]);
        agent.paired = QDateTime::fromString(value["paired"].toString(), Qt::ISODate);
        agent.revoked = value["revoked"].toBool();
        for (const QJsonValue &id : value["shared"].toArray())
            if (validId(id.toString()) && !agent.shared.contains(id.toString()))
                agent.shared << id.toString();
        for (const QJsonValue &line : value["history"].toArray())
            agent.history << ShareEvent{QDateTime::fromString(line["at"].toString(), Qt::ISODate),
                                        line["id"].toString(), line["action"].toString() == "share"};
        // A removed agent reads nothing, whatever the file says.
        if (agent.revoked)
            agent.shared.clear();
        if (validName(agent.name) && agent.boxPublicKey.size() == publicKeySize
            && agent.signPublicKey.size() == publicKeySize)
            list << agent;
    }
    return list;
}

bool writeList(const QString &journal, const Crypto::SecretKey &masterKey, const QList<Paired> &list,
               QString *error) {
    QJsonArray agents;
    for (const Paired &agent : list) {
        QJsonArray history;
        for (const ShareEvent &event : agent.history)
            history << QJsonObject{{"at", event.at.toString(Qt::ISODate)},
                                   {"id", event.id},
                                   {"action", event.shared ? "share" : "unshare"}};
        agents << QJsonObject{{"name", agent.name},
                              {"box", base64(agent.boxPublicKey)},
                              {"sign", base64(agent.signPublicKey)},
                              {"paired", agent.paired.toString(Qt::ISODate)},
                              {"revoked", agent.revoked},
                              {"shared", QJsonArray::fromStringList(agent.revoked ? QStringList() : agent.shared)},
                              {"history", history}};
    }
    const QByteArray text = QJsonDocument(QJsonObject{{"format", listFormat}, {"version", 1}, {"agents", agents}})
                                .toJson();
    return writePrivate(listPath(journal), Crypto::encryptFile(masterKey, text), error);
}

std::optional<QList<Paired>> pair(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                  const QString &keyDirectory, QString *error) {
    if (!validName(name)) {
        fail(error, QObject::tr("An agent's name is lower case letters, digits, _ and -, starting with a letter."));
        return std::nullopt;
    }
    auto list = readList(journal, masterKey, error);
    if (!list)
        return std::nullopt;
    if (std::any_of(list->begin(), list->end(), [&](const Paired &a) { return a.name == name && !a.revoked; })) {
        fail(error, QObject::tr("%1 is already paired.").arg(name));
        return std::nullopt;
    }
    const QString keyPath = keyFilePath(keyDirectory, name);
    KeyFile key{name, journal, Crypto::inboxKeyPair(masterKey).publicKey,
                {Crypto::SecretKey::random(), Crypto::SecretKey::random()}};
    // Removed agents keep their place, so their old files are still refused.
    list->append({name, Crypto::boxKeyPairFromSeed(key.keys.boxSeed).publicKey,
                  Crypto::signPublicKey(key.keys.signSeed), QDateTime::currentDateTime(), false, {}, {}});
    // The key file first: a list naming an agent with no key could only be
    // undone by removing it.
    QString problem;
    if (!writeKeyFile(keyPath, key, &problem)) {
        fail(error, QObject::tr("Couldn't write %1: %2").arg(keyPath, problem));
        return std::nullopt;
    }
    if (!writeList(journal, masterKey, *list, &problem)) {
        QFile::remove(keyPath);
        fail(error, QObject::tr("Couldn't save the list of agents: %1").arg(problem));
        return std::nullopt;
    }
    return list;
}

std::optional<QList<Paired>> remove(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                    const QString &keyDirectory, int *moved, QString *error) {
    auto list = readList(journal, masterKey, error);
    if (!list)
        return std::nullopt;
    const auto agent = std::find_if(list->begin(), list->end(),
                                    [&](const Paired &a) { return a.name == name && !a.revoked; });
    if (agent == list->end()) {
        fail(error, QObject::tr("%1 isn't paired with this journal.").arg(name));
        return std::nullopt;
    }
    // Its entries move first, so a failure part way leaves it paired, with
    // what moved already yours.
    int count = 0;
    QString problem;
    for (const Entry &entry : loadInbox(journal, masterKey).entries) {
        if (entry.author != name)
            continue;
        if (!takeOver(journal, masterKey, entry, &problem)) {
            fail(error, QObject::tr("Couldn't move %1's entry %2: %3").arg(name, entry.id, problem));
            return std::nullopt;
        }
        ++count;
    }
    if (moved)
        *moved = count;
    for (const QString &id : std::as_const(agent->shared))
        agent->history << ShareEvent{EntryStore::now(), id, false};
    agent->shared.clear();
    agent->revoked = true;
    if (!writeList(journal, masterKey, *list, &problem)) {
        fail(error, QObject::tr("Couldn't save the list of agents: %1").arg(problem));
        return std::nullopt;
    }
    tidyShared(journal, *list);
    QFile::remove(keyFilePath(keyDirectory, name));
    return list;
}

QByteArray signerOf(const QByteArray &file) {
    return file.startsWith("OMA1") && file.size() >= 4 + publicKeySize ? file.mid(4, publicKeySize) : QByteArray();
}

EntryStore::LoadResult loadInbox(const QString &journal, const Crypto::SecretKey &masterKey) {
    EntryStore::LoadResult result;
    const QDir dir(inboxPath(journal));
    const QFileInfoList files = dir.entryInfoList({"*.oma"}, QDir::Files, QDir::Name);
    if (files.isEmpty())
        return result;
    QString error;
    const auto list = readList(journal, masterKey, &error);
    if (!list) {
        result.errors << "agents.omj: " + error;
        return result;
    }
    const Crypto::BoxKeyPair inbox = Crypto::inboxKeyPair(masterKey);
    for (const QFileInfo &info : files) {
        // A copy a sync tool made still loads as its own entry, as in e/.
        const QString id = info.fileName().chopped(4);
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly)) {
            result.errors << info.fileName() + ": " + file.errorString();
            continue;
        }
        const QByteArray bytes = file.readAll();
        const QByteArray signer = signerOf(bytes);
        const auto agent = std::find_if(list->begin(), list->end(),
                                        [&](const Paired &a) { return a.signPublicKey == signer; });
        if (agent == list->end()) {
            result.errors << info.fileName() + ": " + QObject::tr("written by an agent that isn't paired.");
            continue;
        }
        if (agent->revoked) {
            result.errors << info.fileName() + ": "
                                 + QObject::tr("written by %1, which was removed.").arg(agent->name);
            continue;
        }
        auto opened = Crypto::decryptAgentFile(bytes, inbox, true, &error);
        std::optional<Entry> entry;
        if (opened) {
            entry = EntryStore::parse(id, opened->plaintext, &error);
            Crypto::wipe(opened->plaintext);
        }
        if (!entry) {
            result.errors << info.fileName() + ": " + error;
            continue;
        }
        // The name inside must be the one the journal paired with this key.
        if (entry->author != agent->name) {
            result.errors << info.fileName() + ": "
                                 + QObject::tr("signed by %1 but says it's by someone else.").arg(agent->name);
            continue;
        }
        entry->origin.clear();
        result.entries << *entry;
    }
    return result;
}

std::optional<Entry> takeOver(const QString &journal, const Crypto::SecretKey &masterKey, Entry entry,
                              QString *error) {
    if (entry.origin.isEmpty())
        entry.origin = entry.author;
    entry.author.clear();
    entry.revision = 0;
    if (!EntryStore::save(journal + "/e", masterKey, entry, error))
        return std::nullopt;
    // Once e/ has it, the agent's copy goes. Failing that, both are left,
    // and the next load keeps e/'s.
    const QString inbox = inboxPath(journal);
    QFile::remove(inbox + "/" + entry.id + ".oma");
    QString ignored;
    writePrivate(inbox + "/" + entry.id + ".gone", {}, &ignored);
    return entry;
}

Entry sharedCopy(const Entry &entry) {
    Entry copy(entry.id, entry.created, entry.body);
    copy.tags = entry.tags;
    return copy;
}

bool writeShared(const QString &journal, const Crypto::SecretKey &masterKey, const Paired &agent, const Entry &entry,
                 QString *error) {
    const QString folder = sharedPath(journal, agent.name);
    if (!validName(agent.name) || !validId(entry.id) || !makePrivateFolder(journal + "/s", error)
        || !makePrivateFolder(folder, error))
        return false;
    QByteArray plaintext = EntryStore::serialize(sharedCopy(entry));
    const QByteArray file = Crypto::encryptSharedFile(Crypto::inboxKeyPair(masterKey), agent.boxPublicKey, entry.id,
                                                      plaintext);
    Crypto::wipe(plaintext);
    if (file.isEmpty()) {
        fail(error, QObject::tr("%1's key isn't one an entry can be shared with.").arg(agent.name));
        return false;
    }
    return writePrivate(folder + "/" + entry.id + ".oms", file, error);
}

namespace {

// The list with one agent changed, written back; nothing if it can't be.
std::optional<QList<Paired>> changeAgent(const QString &journal, const Crypto::SecretKey &masterKey,
                                         const QString &name, const std::function<void(Paired &)> &change,
                                         QString *error) {
    auto list = readList(journal, masterKey, error);
    if (!list)
        return std::nullopt;
    const auto agent = std::find_if(list->begin(), list->end(), [&](const Paired &a) { return a.name == name; });
    if (agent == list->end() || agent->revoked) {
        fail(error, QObject::tr("%1 isn't a paired agent.").arg(name));
        return std::nullopt;
    }
    change(*agent);
    if (!writeList(journal, masterKey, *list, error))
        return std::nullopt;
    return list;
}

} // namespace

std::optional<QList<Paired>> share(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                   const Entry &entry, QString *error) {
    if (!validId(entry.id) || !entry.author.isEmpty()) {
        fail(error, QObject::tr("Only your own entries can be shared."));
        return std::nullopt;
    }
    auto list = changeAgent(journal, masterKey, name, [&](Paired &agent) {
        if (agent.shared.contains(entry.id))
            return;
        agent.shared << entry.id;
        agent.history << ShareEvent{EntryStore::now(), entry.id, true};
    }, error);
    if (!list)
        return std::nullopt;
    const auto agent = std::find_if(list->begin(), list->end(), [&](const Paired &a) { return a.name == name; });
    // The grant is written; a copy that fails is written again on the next save.
    if (!writeShared(journal, masterKey, *agent, entry, error))
        return std::nullopt;
    return list;
}

std::optional<QList<Paired>> unshare(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                     const QString &id, QString *error) {
    if (!validId(id) || !validName(name)) {
        fail(error, QObject::tr("That isn't an entry shared with %1.").arg(name));
        return std::nullopt;
    }
    auto list = changeAgent(journal, masterKey, name, [&](Paired &agent) {
        if (agent.shared.removeAll(id) > 0)
            agent.history << ShareEvent{EntryStore::now(), id, false};
    }, error);
    if (!list)
        return std::nullopt;
    const QString copy = sharedPath(journal, name) + "/" + id + ".oms";
    if (QFile::exists(copy) && !QFile::remove(copy)) {
        fail(error, QObject::tr("Couldn't delete %1's copy of the entry.").arg(name));
        return std::nullopt;
    }
    return list;
}

bool refreshShared(const QString &journal, const Crypto::SecretKey &masterKey, const QList<Paired> &list,
                   const Entry &entry, QString *error) {
    bool written = true;
    for (const Paired &agent : list)
        if (!agent.revoked && agent.shared.contains(entry.id))
            written = writeShared(journal, masterKey, agent, entry, error) && written;
    return written;
}

void tidyShared(const QString &journal, const QList<Paired> &list) {
    QDir shared(journal + "/s");
    if (!shared.exists())
        return;
    for (const QFileInfo &folder : shared.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden)) {
        const auto agent = std::find_if(list.begin(), list.end(),
                                        [&](const Paired &a) { return a.name == folder.fileName(); });
        if (agent == list.end() || agent->revoked || !folder.isDir() || folder.isSymLink()) {
            if (folder.isDir() && !folder.isSymLink())
                QDir(folder.filePath()).removeRecursively();
            else
                QFile::remove(folder.filePath());
            continue;
        }
        QDir copies(folder.filePath());
        for (const QFileInfo &copy : copies.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden)) {
            const QString name = copy.fileName();
            const bool granted = name.endsWith(".oms") && agent->shared.contains(name.chopped(4));
            if (granted && copy.isFile() && !copy.isSymLink())
                continue;
            if (copy.isDir() && !copy.isSymLink())
                QDir(copy.filePath()).removeRecursively();
            else
                QFile::remove(copy.filePath());
        }
    }
}

} // namespace Agents
