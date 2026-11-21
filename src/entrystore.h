#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

#include "crypto.h"

// Where an entry was written, as the desktop's location service gave it.
struct Location {
    double latitude = 0;
    double longitude = 0;
    double accuracy = 0; // metres; 0 when unknown
    bool valid = false;

    bool operator==(const Location &other) const {
        return valid == other.valid
            && (!valid || (latitude == other.latitude && longitude == other.longitude && accuracy == other.accuracy));
    }
};

// One journal entry as it is inside its encrypted file: front matter, then
// the Markdown body.
struct Entry {
    Entry() = default;
    Entry(QString id, QDateTime created, QString body, QStringList otherFrontMatter = {})
        : id(std::move(id)), created(std::move(created)), body(std::move(body)),
          otherFrontMatter(std::move(otherFrontMatter)) {}

    QString id;
    QDateTime created;
    QString body;
    // Front matter lines this version doesn't use yet (tags, location written
    // by a later version), kept so saving here never drops them.
    QStringList otherFrontMatter;
    // Tags set on the entry itself; #tags in the body count too (allTags).
    QStringList tags;
    Location location;
    // The agent that wrote it, for an entry still in a/; only the app's check
    // of the agent's signature sets it. Empty for your own entries.
    QString author;
    // The agent an entry of yours came from: one you edited after an agent
    // wrote it, or one moved over when the agent was removed.
    QString origin;
    // How many times the agent has written it, for an entry in a/.
    int revision = 0;

    bool operator==(const Entry &other) const {
        return id == other.id && created == other.created && created.offsetFromUtc() == other.created.offsetFromUtc()
            && body == other.body && otherFrontMatter == other.otherFrontMatter && tags == other.tags
            && location == other.location && author == other.author && origin == other.origin
            && revision == other.revision;
    }
    // Nothing written and nothing set: a fresh page.
    bool isBlank() const { return body.isEmpty() && tags.isEmpty() && !location.valid; }
    // The entry's own tags and the #tags in its body, without duplicates, sorted.
    QStringList allTags() const;
};

// Reads and writes entries as e/<id>.omj in the journal folder. Every
// function is safe to call from a worker thread.
namespace EntryStore {

// A random id, which is also the file name, so names say nothing about dates.
QString newId();
// The time an entry is created: now, to the second, with its UTC offset.
QDateTime now();

// A tag as stored: lower case, without its #, of letters, digits, _ and -.
// Empty when the text can't be a tag.
QString normalizeTag(const QString &text);
// The #tags written in a body, outside code.
QStringList inlineTags(const QString &body);

QByteArray serialize(const Entry &entry);
std::optional<Entry> parse(const QString &id, const QByteArray &text, QString *error = nullptr);

// A copy a sync tool left beside an entry when two computers changed it at
// once, such as Syncthing's <id>.sync-conflict-<date>-<time>-<device>.omj.
struct ConflictCopy {
    QString file;       // its name in e/
    QDateTime modified; // when the file last changed
    Entry entry;        // its id is the entry it belongs to
};
// The id of the entry a conflict copy belongs to; empty for any other name.
QString conflictOf(const QString &fileName);

struct LoadResult {
    QList<Entry> entries;
    // Conflict copies of entries that are there; one whose entry isn't
    // loads as an entry of its own, so nothing in it is hidden.
    QList<ConflictCopy> conflicts;
    // One line per file that couldn't be read, naming it.
    QStringList errors;
};
// One entry file, as loadAll reads it; the id is the one given.
std::optional<Entry> loadFile(const QString &path, const QString &id, const Crypto::SecretKey &key,
                              QString *error = nullptr);
// Your entries, from e/. An author line in one (which only something holding
// the master key could have written) is read as where it came from.
LoadResult loadAll(const QString &directory, const Crypto::SecretKey &key);
bool save(const QString &directory, const Crypto::SecretKey &key, const Entry &entry, QString *error = nullptr);

} // namespace EntryStore
