#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <optional>

#include "crypto.h"
#include "entrystore.h"

// Agents that write entries (docs/format.md, "Agent entry files"). The
// journal keeps a list of the agents you paired, encrypted under the master
// key; each agent keeps a key file of its own outside the journal. Every
// function is safe to call from a worker thread.
namespace Agents {

// Lower case letters, digits, _ and -, starting with a letter, at most 32.
bool validName(const QString &name);
// An entry id: 32 hex digits, never a path.
bool validId(const QString &id);

// ~/.config/omajournal/agents, where each agent's key file lives.
QString keyDirectory();
QString keyFilePath(const QString &directory, const QString &name);
// The journal's folders for agent entries, and its list of paired agents.
QString inboxPath(const QString &journal);
QString listPath(const QString &journal);
// s/<name>: the copies of your entries you shared with an agent.
QString sharedPath(const QString &journal, const QString &name);

// What an agent holds: its keys, the journal it was paired with, and that
// journal's public key, which it seals every entry to.
struct KeyFile {
    QString name;
    QString journal;
    QByteArray inboxPublicKey;
    Crypto::AgentKeys keys;
};
std::optional<KeyFile> readKeyFile(const QString &path, QString *error = nullptr);
// Only the owner may read it, in a folder only the owner may open.
bool writeKeyFile(const QString &path, const KeyFile &key, QString *error = nullptr);

// One line of an agent's sharing history: an entry shared or unshared.
struct ShareEvent {
    QDateTime at;
    QString id;
    bool shared = true;
    bool operator==(const ShareEvent &other) const {
        return at == other.at && id == other.id && shared == other.shared;
    }
};

// An agent in the journal's list. Removed agents stay, marked revoked, so
// their old files are recognised and refused.
struct Paired {
    QString name;
    QByteArray boxPublicKey;
    QByteArray signPublicKey;
    QDateTime paired;
    bool revoked = false;
    // The ids of your entries it may read. Nothing is shared until you say.
    QStringList shared;
    // Every share and unshare, oldest first.
    QList<ShareEvent> history;
};
// An empty list when there's no file yet; nothing when it can't be read.
std::optional<QList<Paired>> readList(const QString &journal, const Crypto::SecretKey &masterKey,
                                      QString *error = nullptr);
bool writeList(const QString &journal, const Crypto::SecretKey &masterKey, const QList<Paired> &list,
               QString *error = nullptr);

// Pairs an agent: a key file of its own in keyDirectory, then a place in the
// journal's list. A removed name can be paired again, with new keys.
std::optional<QList<Paired>> pair(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                  const QString &keyDirectory, QString *error = nullptr);
// Stops an agent: its entries become yours, whatever you shared with it is
// taken back and its copies deleted, it's marked removed, and its key file
// in keyDirectory goes. moved says how many entries became yours.
std::optional<QList<Paired>> remove(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                    const QString &keyDirectory, int *moved = nullptr, QString *error = nullptr);

// The signing key at the start of an .oma file, without checking anything.
QByteArray signerOf(const QByteArray &file);

// Every entry in a/ that a paired agent signed, sealed to this journal, with
// author set to that agent's name. Files from anyone else are reported.
EntryStore::LoadResult loadInbox(const QString &journal, const Crypto::SecretKey &masterKey);

// Makes an agent's entry yours: saved to e/ under the master key with
// origin in place of author, then its a/ file replaced by a .gone marker.
// In that order, so a stop in between leaves both copies, and e/ wins.
std::optional<Entry> takeOver(const QString &journal, const Crypto::SecretKey &masterKey, Entry entry,
                              QString *error = nullptr);

// --- Sharing your entries with an agent --------------------------------------

// What an agent gets of an entry: its text, date and tags; never where it was
// written, nor anything a later version keeps in its front matter.
Entry sharedCopy(const Entry &entry);
// Writes s/<name>/<id>.oms for an agent the entry is shared with.
bool writeShared(const QString &journal, const Crypto::SecretKey &masterKey, const Paired &agent, const Entry &entry,
                 QString *error = nullptr);
// Grants an agent one entry, or takes it back: the list first, then the copy.
// The list returned is the one now on disk.
std::optional<QList<Paired>> share(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                   const Entry &entry, QString *error = nullptr);
std::optional<QList<Paired>> unshare(const QString &journal, const Crypto::SecretKey &masterKey, const QString &name,
                                     const QString &id, QString *error = nullptr);
// After one of your entries is saved, every agent it's shared with gets the
// new text.
bool refreshShared(const QString &journal, const Crypto::SecretKey &masterKey, const QList<Paired> &list,
                   const Entry &entry, QString *error = nullptr);
// Deletes every copy no grant covers: a removed agent's, an unshared
// entry's, or a file someone else put there.
void tidyShared(const QString &journal, const QList<Paired> &list);

} // namespace Agents
