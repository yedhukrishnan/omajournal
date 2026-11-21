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
        if (validName(agent.name) && agent.boxPublicKey.size() == publicKeySize
            && agent.signPublicKey.size() == publicKeySize)
            list << agent;
    }
    return list;
}

bool writeList(const QString &journal, const Crypto::SecretKey &masterKey, const QList<Paired> &list,
               QString *error) {
    QJsonArray agents;
    for (const Paired &agent : list)
        agents << QJsonObject{{"name", agent.name},
                              {"box", base64(agent.boxPublicKey)},
                              {"sign", base64(agent.signPublicKey)},
                              {"paired", agent.paired.toString(Qt::ISODate)},
                              {"revoked", agent.revoked}};
    const QByteArray text = QJsonDocument(QJsonObject{{"format", listFormat}, {"version", 1}, {"agents", agents}})
                                .toJson();
    return writePrivate(listPath(journal), Crypto::encryptFile(masterKey, text), error);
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

} // namespace Agents
