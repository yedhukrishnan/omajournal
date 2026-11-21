#pragma once

#include <QDateTime>
#include <QFileSystemWatcher>
#include <QFutureWatcher>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <optional>

#include "agents.h"
#include "entrymodel.h"
#include "entrystore.h"
#include "searchmodel.h"

class LocationSource;
class QQuickTextDocument;
class Vault;

// The open journal: every entry in the timeline, the one being edited, and
// saving it, encrypted, a moment after typing stops.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(EntryModel *entries READ entries CONSTANT)
    // The timeline narrowed by a search.
    Q_PROPERTY(SearchModel *search READ search CONSTANT)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(QStringList loadErrors READ loadErrors NOTIFY loadingChanged)
    Q_PROPERTY(QString currentId READ currentId NOTIFY currentChanged)
    Q_PROPERTY(int currentIndex READ currentIndex NOTIFY currentIndexChanged)
    Q_PROPERTY(QDateTime currentCreated READ currentCreated NOTIFY metadataChanged)
    // The agent that wrote the open entry, while it's still the agent's.
    Q_PROPERTY(QString currentAuthor READ currentAuthor NOTIFY metadataChanged)
    // The agent the open entry came from, once it's yours.
    Q_PROPERTY(QString currentOrigin READ currentOrigin NOTIFY metadataChanged)
    // The day the open entry was written (yyyy-MM-dd), where it was written.
    Q_PROPERTY(QString currentDay READ currentDay NOTIFY metadataChanged)
    // Its date and time as written, for editing: yyyy-MM-dd and HH:mm.
    Q_PROPERTY(QString currentTime READ currentTime NOTIFY metadataChanged)
    // Tags set on the open entry, and the #tags in its text.
    Q_PROPERTY(QStringList currentTags READ currentTags NOTIFY metadataChanged)
    Q_PROPERTY(QStringList currentInlineTags READ currentInlineTags NOTIFY metadataChanged)
    // {latitude, longitude, accuracy}, or empty without one.
    Q_PROPERTY(QVariantMap currentLocation READ currentLocation NOTIFY metadataChanged)
    Q_PROPERTY(bool locating READ locating NOTIFY locationStateChanged)
    Q_PROPERTY(QString locationError READ locationError NOTIFY locationStateChanged)
    // Every tag and how many entries carry it, most used first.
    Q_PROPERTY(QVariantList tagCounts READ tagCounts NOTIFY tagCountsChanged)
    // How many entries each day (yyyy-MM-dd) has, for the calendar.
    Q_PROPERTY(QVariantMap entryDays READ entryDays NOTIFY entryDaysChanged)
    // Only changes when another entry opens; typing goes the other way.
    Q_PROPERTY(QString currentText READ currentText NOTIFY currentChanged)
    Q_PROPERTY(SaveState saveState READ saveState NOTIFY saveStateChanged)
    Q_PROPERTY(QString saveError READ saveError NOTIFY saveStateChanged)
    // An entry that couldn't be saved when the journal locked by itself,
    // held in memory to be saved once it's unlocked again.
    Q_PROPERTY(bool savePending READ savePending NOTIFY savePendingChanged)
    // The agents paired with the journal, by name, that entries can be
    // shared with; and those the open entry is shared with.
    Q_PROPERTY(QStringList pairedAgents READ pairedAgents NOTIFY metadataChanged)
    Q_PROPERTY(QStringList currentSharedWith READ currentSharedWith NOTIFY metadataChanged)
    // Why the last share, unshare or refreshed copy failed; empty otherwise.
    Q_PROPERTY(QString shareError READ shareError NOTIFY metadataChanged)
    // The agent that wrote a newer revision of the open entry than the one
    // showing, while you haven't said whether to show it; empty otherwise.
    Q_PROPERTY(QString newRevisionBy READ newRevisionBy NOTIFY metadataChanged)
    // A sync tool's conflict copy of the open entry: {text, modified}, or
    // empty when there's none.
    Q_PROPERTY(QVariantMap currentConflict READ currentConflict NOTIFY metadataChanged)
    // The open entry changed on disk (synced from another computer, or the
    // command line) while it has edits here; saving waits until you choose.
    Q_PROPERTY(bool changedElsewhere READ changedElsewhere NOTIFY metadataChanged)
    // Why pairing or removing an agent in Settings failed; empty otherwise.
    Q_PROPERTY(QString agentError READ agentError NOTIFY metadataChanged)

public:
    enum SaveState { Saved, Unsaved, Failed };
    Q_ENUM(SaveState)

    // Tests pass their own location source; by default it's the desktop's.
    explicit Backend(Vault *vault, LocationSource *location = nullptr, QObject *parent = nullptr);
    ~Backend() override;

    EntryModel *entries() { return &m_entries; }
    SearchModel *search() { return &m_search; }
    bool loading() const { return m_load.isRunning(); }
    QStringList loadErrors() const { return m_loadErrors + m_inboxErrors; }
    QString currentId() const { return m_current.id; }
    int currentIndex() const { return m_entries.indexOf(m_current.id); }
    QDateTime currentCreated() const { return m_current.created; }
    QString currentAuthor() const { return m_current.author; }
    QString currentOrigin() const { return m_current.origin; }
    QString currentDay() const { return m_current.created.date().toString(Qt::ISODate); }
    QString currentTime() const { return m_current.created.time().toString("HH:mm"); }
    QStringList currentTags() const { return m_current.tags; }
    QStringList currentInlineTags() const { return m_inlineTags; }
    QVariantMap currentLocation() const;
    bool locating() const { return !m_locatingFor.isEmpty(); }
    QString locationError() const { return m_locationError; }
    QVariantList tagCounts() const { return m_tagCounts; }
    QVariantMap entryDays() const { return m_entryDays; }
    QString currentText() const { return m_current.body; }
    SaveState saveState() const { return m_saveState; }
    QString saveError() const { return m_saveError; }
    bool savePending() const { return m_pending.has_value(); }
    QStringList pairedAgents() const;
    QStringList currentSharedWith() const;
    QString shareError() const { return m_shareError; }
    QString agentError() const { return m_agentError; }
    QString newRevisionBy() const { return m_newRevision ? m_newRevision->author : QString(); }
    QVariantMap currentConflict() const;
    bool changedElsewhere() const { return m_changedElsewhere.has_value(); }
    // Where agents' key files go; tests use their own.
    void setAgentKeyDirectory(const QString &directory) { m_keyDirectory = directory; }

    // Starts an entry dated now. It is saved once it has text.
    Q_INVOKABLE void newEntry();
    // Starts an entry on another day (yyyy-MM-dd), at the time of day it is
    // now. False for a day that isn't a date.
    Q_INVOKABLE bool newEntryOn(const QString &day);
    // False when the open entry couldn't be saved, which keeps it open.
    Q_INVOKABLE bool openEntry(const QString &id);
    // Opens the newest entry of a day (yyyy-MM-dd); false if it has none.
    Q_INVOKABLE bool openDay(const QString &day);
    Q_INVOKABLE void setText(const QString &text);
    // Adds a tag to the open entry; false if the text can't be a tag.
    Q_INVOKABLE bool addTag(const QString &tag);
    Q_INVOKABLE void removeTag(const QString &tag);
    // Moves the open entry to another date (yyyy-MM-dd) and time (HH:mm),
    // keeping the UTC offset it was written with; false if they're not valid.
    Q_INVOKABLE bool setCreated(const QString &day, const QString &time);
    // Asks where the computer is, for the open entry.
    Q_INVOKABLE void locate();
    Q_INVOKABLE void clearLocation();
    // From the editor's document, so characters the user never touched
    // (non-breaking spaces) come through as they are.
    Q_INVOKABLE void updateFromDocument(QQuickTextDocument *document);
    Q_INVOKABLE bool save();
    // Saves, forgets every decrypted entry, and wipes the key. False, and
    // still open, when the save fails, unless discarding was asked for.
    Q_INVOKABLE bool lock(bool discardUnsaved = false);
    // For the screen lock, idling and sleep, where nobody is there to ask:
    // locks even when the open entry can't be saved, and keeps that entry
    // in memory, to open and save again after unlocking.
    Q_INVOKABLE void lockKeepingUnsaved();
    // Lets a paired agent read the open entry (saved first), or takes that
    // back and deletes its copy. Only your own entries, with something in them.
    Q_INVOKABLE bool shareWith(const QString &agent);
    Q_INVOKABLE bool unshareWith(const QString &agent);
    // Opens the agent's newer revision of the open entry in place of the
    // one showing, or keeps the one showing; editing keeps it too.
    Q_INVOKABLE void showNewRevision();
    Q_INVOKABLE void keepRevision();
    // For a conflict copy: keep the open entry as it is and delete the copy,
    // or take the copy's text in its place, save, and then delete the copy.
    Q_INVOKABLE bool keepOwnCopy();
    Q_INVOKABLE bool useConflictCopy();
    // For a change made elsewhere: show it in place of your edits, or keep
    // your edits and save them over it.
    Q_INVOKABLE void showChangedVersion();
    Q_INVOKABLE bool keepMyChanges();
    // Pairs an agent and returns how to set it up, or empty with agentError
    // saying why it couldn't be paired.
    Q_INVOKABLE QString pairAgent(const QString &name);
    // Stops an agent: its entries become yours, and what you shared with it
    // is taken back.
    Q_INVOKABLE bool removeAgent(const QString &name);

    // Your entries from e/, and agents' from a/.
    struct JournalLoad {
        EntryStore::LoadResult own;
        EntryStore::LoadResult inbox;
        // Nothing when agents.omj can't be read; the error says why.
        std::optional<QList<Agents::Paired>> agents;
        QString agentsError;
    };

    static QString textOf(QQuickTextDocument *document);
    // Makes Backend.Saved and the other states known to QML, as `import Omajournal`.
    static void registerQmlTypes();

signals:
    void loadingChanged();
    void currentChanged();
    void currentIndexChanged();
    void saveStateChanged();
    void entryDaysChanged();
    void metadataChanged();
    void locationStateChanged();
    void tagCountsChanged();
    void savePendingChanged();

private:
    void load();
    // Agents' entries again, after a/ changed while the journal is open.
    void reloadInbox();
    void mergeInbox(const EntryStore::LoadResult &inbox);
    // Saves the open entry and lets it go; false if it couldn't be saved.
    bool leaveCurrent();
    void setCurrent(const Entry &entry, bool isNew);
    void setSaveState(SaveState state, const QString &error = {});
    // After any change to the open entry: the timeline, what's unsaved, and
    // the autosave.
    void edited();
    void refreshInlineTags();
    // Opens what lockKeepingUnsaved() kept, once the journal has loaded.
    void restorePending();
    // e/ again after it changed: only files whose size or time changed are
    // read, and the app's own saves are known already.
    void rescanEntries();
    void stampEntryFile(const QString &fileName);
    const EntryStore::ConflictCopy *conflictForCurrent() const;

    Vault *m_vault;
    EntryModel m_entries;
    SearchModel m_search;
    QFutureWatcher<JournalLoad> m_load;
    QFutureWatcher<EntryStore::LoadResult> m_inboxLoad;
    int m_loadGeneration = 0;
    QStringList m_loadErrors;
    QStringList m_inboxErrors;
    // a/, watched while the journal is open, so agents' entries appear as
    // they're written; a short pause gathers a burst of changes into one.
    QFileSystemWatcher m_inboxWatcher;
    QTimer m_inboxDelay;
    Entry m_current;
    // The open entry as it was last saved, to tell what's unsaved.
    Entry m_saved;
    QStringList m_inlineTags;
    LocationSource *m_location;
    QString m_locatingFor;
    QString m_locationError;
    QVariantList m_tagCounts;
    bool m_currentIsNew = false;
    // Set while one entry gives way to another, since the timeline follows
    // the rows that come and go meanwhile.
    bool m_switching = false;
    SaveState m_saveState = Saved;
    QString m_saveError;
    QTimer m_autosave;
    QVariantMap m_entryDays;
    // What lockKeepingUnsaved() couldn't save: the entry as edited, as it
    // was last saved, and whether it was new.
    struct Pending {
        Entry current;
        Entry saved;
        bool isNew = false;
    };
    std::optional<Pending> m_pending;
    QList<Agents::Paired> m_agents;
    // A newer revision of the open entry from its agent, waiting for you.
    std::optional<Entry> m_newRevision;
    // e/, watched while the journal is open: each file's time and size as
    // last read or written here, its conflict copies, and the open entry as
    // changed elsewhere while it had edits here.
    QFileSystemWatcher m_entriesWatcher;
    QTimer m_entriesDelay;
    QHash<QString, QPair<qint64, qint64>> m_stamps;
    QList<EntryStore::ConflictCopy> m_conflicts;
    std::optional<Entry> m_changedElsewhere;
    QString m_shareError;
    QString m_agentError;
    QString m_keyDirectory = Agents::keyDirectory();
    void setShareError(const QString &error);
    void setAgentError(const QString &error);
};
