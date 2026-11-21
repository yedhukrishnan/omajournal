#include "backend.h"

#include <QQmlEngine>
#include <QQuickTextDocument>
#include <QTextDocument>
#include <QtConcurrent>

#include "agents.h"
#include "cli.h"
#include "location.h"
#include "markdownhighlighter.h"
#include "vault.h"

Backend::Backend(Vault *vault, LocationSource *location, QObject *parent)
    : QObject(parent), m_vault(vault), m_location(location ? location : new PortalLocation(this)) {
    connect(m_location, &LocationSource::located, this, [this](double latitude, double longitude, double accuracy) {
        const QString id = m_locatingFor;
        m_locatingFor.clear();
        m_locationError.clear();
        emit locationStateChanged();
        // Only for the entry it was asked for, if that's still open.
        if (id.isEmpty() || id != m_current.id)
            return;
        m_current.location = {latitude, longitude, accuracy, true};
        emit metadataChanged();
        edited();
    });
    connect(m_location, &LocationSource::failed, this, [this](const QString &message) {
        m_locatingFor.clear();
        m_locationError = message;
        emit locationStateChanged();
    });

    m_search.setSourceModel(&m_entries);
    m_autosave.setSingleShot(true);
    m_autosave.setInterval(800);
    connect(&m_autosave, &QTimer::timeout, this, &Backend::save);
    connect(m_vault, &Vault::unlocked, this, &Backend::load);
    connect(m_vault, &Vault::created, this, &Backend::load);

    // Days only change as entries come and go; a title changing leaves them be.
    const auto refreshDays = [this] {
        const QVariantMap days = m_entries.entryDays();
        if (days != m_entryDays) {
            m_entryDays = days;
            emit entryDaysChanged();
        }
    };
    connect(&m_entries, &QAbstractItemModel::rowsInserted, this, refreshDays);
    connect(&m_entries, &QAbstractItemModel::rowsRemoved, this, refreshDays);
    connect(&m_entries, &QAbstractItemModel::modelReset, this, refreshDays);

    // Tags change with what's written too.
    const auto refreshTags = [this] {
        const QVariantList counts = m_entries.tagCounts();
        if (counts != m_tagCounts) {
            m_tagCounts = counts;
            emit tagCountsChanged();
        }
    };
    connect(&m_entries, &QAbstractItemModel::rowsInserted, this, refreshTags);
    connect(&m_entries, &QAbstractItemModel::rowsRemoved, this, refreshTags);
    connect(&m_entries, &QAbstractItemModel::modelReset, this, refreshTags);
    connect(&m_entries, &QAbstractItemModel::dataChanged, this, refreshTags);

    m_entriesDelay.setSingleShot(true);
    m_entriesDelay.setInterval(300);
    connect(&m_entriesWatcher, &QFileSystemWatcher::directoryChanged, &m_entriesDelay, qOverload<>(&QTimer::start));
    connect(&m_entriesDelay, &QTimer::timeout, this, &Backend::rescanEntries);

    m_inboxDelay.setSingleShot(true);
    m_inboxDelay.setInterval(300);
    connect(&m_inboxWatcher, &QFileSystemWatcher::directoryChanged, &m_inboxDelay, qOverload<>(&QTimer::start));
    connect(&m_inboxDelay, &QTimer::timeout, this, &Backend::reloadInbox);
    connect(&m_inboxLoad, &QFutureWatcher<EntryStore::LoadResult>::finished, this, [this] {
        if (m_inboxLoad.property("generation").toInt() == m_loadGeneration && !m_vault->locked())
            mergeInbox(m_inboxLoad.result());
    });

    connect(&m_load, &QFutureWatcher<JournalLoad>::started, this, &Backend::loadingChanged);
    connect(&m_load, &QFutureWatcher<JournalLoad>::finished, this, [this] {
        const int generation = m_load.property("generation").toInt();
        if (generation != m_loadGeneration || m_vault->locked()) {
            emit loadingChanged();
            return;
        }
        JournalLoad result = m_load.result();
        m_loadErrors = result.own.errors;
        m_inboxErrors = result.inbox.errors;
        m_agents = result.agents.value_or(QList<Agents::Paired>());
        // Reading a/ reports an unreadable list too, when it has files.
        if (!result.agents && !m_inboxErrors.contains("agents.omj: " + result.agentsError))
            m_loadErrors << "agents.omj: " + result.agentsError;
        emit metadataChanged();
        // An agent's entry that's in e/ too was taken over, and e/'s is yours.
        QSet<QString> own;
        for (const Entry &entry : result.own.entries)
            own.insert(entry.id);
        for (const Entry &entry : result.inbox.entries)
            if (!own.contains(entry.id))
                result.own.entries << entry;
        m_entries.setEntries(std::move(result.own.entries));
        m_conflicts = result.own.conflicts;
        // What's in e/ now, so only later changes are read again.
        m_stamps.clear();
        for (const QFileInfo &info : QDir(m_vault->entriesPath()).entryInfoList({"*.omj"}, QDir::Files))
            m_stamps.insert(info.fileName(), {info.lastModified().toMSecsSinceEpoch(), info.size()});
        if (QDir(m_vault->entriesPath()).exists())
            m_entriesWatcher.addPath(m_vault->entriesPath());
        emit loadingChanged();
        if (m_pending) {
            restorePending();
            return;
        }
        // The newest entry opens, so the window starts where you left off.
        if (m_current.id.isEmpty() && m_entries.count() > 0)
            setCurrent(*m_entries.find(m_entries.idAt(0)), false);
        else
            emit currentIndexChanged();
    });
}

Backend::~Backend() {
    m_load.waitForFinished();
    m_inboxLoad.waitForFinished();
}

void Backend::load() {
    const auto key = m_vault->key();
    if (!key)
        return;
    const QString directory = m_vault->entriesPath();
    const QString journal = m_vault->path();
    m_load.setProperty("generation", ++m_loadGeneration);
    m_load.setFuture(QtConcurrent::run([key, directory, journal] {
        JournalLoad result{EntryStore::loadAll(directory, *key), Agents::loadInbox(journal, *key), {}, {}};
        result.agents = Agents::readList(journal, *key, &result.agentsError);
        // Copies no grant covers go, such as a removed agent's; with no list
        // to go by, nothing is touched.
        if (result.agents)
            Agents::tidyShared(journal, *result.agents);
        return result;
    }));
    // a/ is made now if it isn't there, so it can be watched before any agent writes.
    const QString inbox = Agents::inboxPath(journal);
    if (QDir().mkpath(inbox)) {
        QFile::setPermissions(inbox, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        m_inboxWatcher.addPath(inbox);
    }
}

void Backend::reloadInbox() {
    const auto key = m_vault->key();
    // A full load still running reads a/ itself.
    if (!key || m_load.isRunning() || m_inboxLoad.isRunning()) {
        if (key && m_inboxLoad.isRunning())
            m_inboxDelay.start();
        return;
    }
    const QString journal = m_vault->path();
    m_inboxLoad.setProperty("generation", m_loadGeneration);
    m_inboxLoad.setFuture(QtConcurrent::run([key, journal] { return Agents::loadInbox(journal, *key); }));
}

void Backend::mergeInbox(const EntryStore::LoadResult &inbox) {
    QSet<QString> present;
    for (const Entry &entry : inbox.entries) {
        const Entry *existing = m_entries.find(entry.id);
        // Taken over already: yours wins.
        if (existing && existing->author.isEmpty())
            continue;
        present.insert(entry.id);
        if (entry.id == m_current.id) {
            // A new revision of the open entry waits until you say to show
            // it, rather than changing the text under you. The timeline has
            // it already unless you've edited; editing keeps what's showing.
            const bool newer = !(m_saved == entry) && !(m_newRevision && *m_newRevision == entry);
            if (newer && !m_current.author.isEmpty()) {
                if (m_current == m_saved)
                    m_entries.upsert(entry);
                m_newRevision = entry;
                emit metadataChanged();
            }
            continue;
        }
        if (!existing || !(*existing == entry))
            m_entries.upsert(entry);
    }
    // Entries the agent deleted go too, except the one that's open.
    QStringList deleted;
    for (const Entry &entry : m_entries.all())
        if (!entry.author.isEmpty() && !present.contains(entry.id) && entry.id != m_current.id)
            deleted << entry.id;
    for (const QString &id : deleted)
        m_entries.remove(id);
    if (inbox.errors != m_inboxErrors) {
        m_inboxErrors = inbox.errors;
        emit loadingChanged();
    }
    emit currentIndexChanged();
}

void Backend::newEntry() {
    // A blank new entry is already a fresh page.
    if (m_currentIsNew && m_current.isBlank()) {
        emit currentChanged();
        return;
    }
    m_switching = true;
    const bool left = leaveCurrent();
    m_switching = false;
    if (!left)
        return;
    const Entry entry(EntryStore::newId(), EntryStore::now(), {});
    m_entries.upsert(entry);
    setCurrent(entry, true);
}

bool Backend::newEntryOn(const QString &day) {
    const QDate date = QDate::fromString(day, Qt::ISODate);
    if (!date.isValid())
        return false;
    m_switching = true;
    const bool left = leaveCurrent();
    m_switching = false;
    if (!left)
        return false;
    QDateTime created = EntryStore::now();
    created.setDate(date);
    const Entry entry(EntryStore::newId(), created, {});
    m_entries.upsert(entry);
    setCurrent(entry, true);
    return true;
}

bool Backend::openEntry(const QString &id) {
    if (id == m_current.id || m_switching)
        return true;
    const Entry *found = m_entries.find(id);
    if (!found)
        return false;
    const Entry entry = *found;
    m_switching = true;
    const bool left = leaveCurrent();
    m_switching = false;
    if (!left) {
        emit currentIndexChanged();
        return false;
    }
    setCurrent(entry, false);
    return true;
}

void Backend::registerQmlTypes() {
    qmlRegisterUncreatableType<Backend>("Omajournal", 1, 0, "Backend", "The backend comes from C++.");
    qmlRegisterType<MarkdownHighlighter>("Omajournal", 1, 0, "MarkdownHighlighter");
    qmlRegisterUncreatableType<SearchModel>("Omajournal", 1, 0, "SearchModel", "The search comes from the backend.");
}

bool Backend::openDay(const QString &day) {
    const int row = m_entries.firstRowOnDay(day);
    return row >= 0 && openEntry(m_entries.idAt(row));
}

void Backend::setText(const QString &text) {
    if (m_current.id.isEmpty() || text == m_current.body)
        return;
    m_current.body = text;
    refreshInlineTags();
    edited();
}

void Backend::edited() {
    const int row = m_entries.indexOf(m_current.id);
    m_entries.upsert(m_current);
    if (m_entries.indexOf(m_current.id) != row)
        emit currentIndexChanged();
    // Unsaved is decided by the content, not by counting edits, so undoing
    // back to what was saved is clean again.
    if (!(m_current == m_saved)) {
        setSaveState(Unsaved);
        m_autosave.start();
    } else {
        m_autosave.stop();
        setSaveState(Saved);
    }
}

void Backend::refreshInlineTags() {
    const QStringList tags = EntryStore::inlineTags(m_current.body);
    if (tags != m_inlineTags) {
        m_inlineTags = tags;
        emit metadataChanged();
    }
}

bool Backend::addTag(const QString &text) {
    const QString tag = EntryStore::normalizeTag(text);
    if (m_current.id.isEmpty() || tag.isEmpty())
        return false;
    if (!m_current.tags.contains(tag)) {
        m_current.tags << tag;
        emit metadataChanged();
        edited();
    }
    return true;
}

void Backend::removeTag(const QString &tag) {
    if (m_current.tags.removeAll(tag) > 0) {
        emit metadataChanged();
        edited();
    }
}

bool Backend::setCreated(const QString &day, const QString &time) {
    const QDate date = QDate::fromString(day, Qt::ISODate);
    const QTime clock = QTime::fromString(time, "H:mm");
    if (m_current.id.isEmpty() || !date.isValid() || !clock.isValid())
        return false;
    const QDateTime created(date, clock, m_current.created.timeZone());
    if (!created.isValid())
        return false;
    if (created != m_current.created) {
        m_current.created = created;
        emit metadataChanged();
        edited();
    }
    return true;
}

QVariantMap Backend::currentLocation() const {
    if (!m_current.location.valid)
        return {};
    return {{"latitude", m_current.location.latitude},
            {"longitude", m_current.location.longitude},
            {"accuracy", m_current.location.accuracy}};
}

void Backend::locate() {
    if (m_current.id.isEmpty() || locating())
        return;
    m_locatingFor = m_current.id;
    m_locationError.clear();
    emit locationStateChanged();
    m_location->request();
}

void Backend::clearLocation() {
    if (!m_current.location.valid)
        return;
    m_current.location = {};
    emit metadataChanged();
    edited();
}

QString Backend::textOf(QQuickTextDocument *document) {
    if (!document || !document->textDocument())
        return {};
    // toPlainText() would turn non-breaking spaces into spaces; the raw text
    // keeps them, with only the paragraph separators back to newlines.
    QString text = document->textDocument()->toRawText();
    text.replace(QChar::ParagraphSeparator, '\n');
    return text;
}

void Backend::updateFromDocument(QQuickTextDocument *document) { setText(textOf(document)); }

bool Backend::save() {
    m_autosave.stop();
    if (m_current.id.isEmpty() || m_current == m_saved)
        return true;
    const auto key = m_vault->key();
    QString error;
    if (!key) {
        setSaveState(Failed, tr("The journal is locked."));
        return false;
    }
    // Saving now would overwrite the change made elsewhere unseen.
    if (m_changedElsewhere) {
        setSaveState(Failed, tr("It changed elsewhere too. Choose which to keep."));
        return false;
    }
    if (!m_current.author.isEmpty()) {
        // The first save of an agent's entry makes it yours.
        const auto taken = Agents::takeOver(m_vault->path(), *key, m_current, &error);
        if (!taken) {
            setSaveState(Failed, error);
            return false;
        }
        m_current = *taken;
        stampEntryFile(m_current.id + ".omj");
        m_entries.upsert(m_current);
        // Yours now: an agent's newer revision no longer applies.
        m_newRevision.reset();
        emit metadataChanged();
    } else {
        if (!EntryStore::save(m_vault->entriesPath(), *key, m_current, &error)) {
            setSaveState(Failed, error);
            return false;
        }
        stampEntryFile(m_current.id + ".omj");
        // Agents it's shared with read the new text.
        if (!currentSharedWith().isEmpty())
            setShareError(Agents::refreshShared(m_vault->path(), *key, m_agents, m_current, &error)
                              ? QString()
                              : tr("An agent's copy couldn't be updated: %1").arg(error));
    }
    m_saved = m_current;
    m_currentIsNew = false;
    setSaveState(Saved);
    return true;
}

bool Backend::lock(bool discardUnsaved) {
    if (m_vault->locked())
        return true;
    if (!discardUnsaved && !save())
        return false;
    m_autosave.stop();
    m_inboxDelay.stop();
    if (!m_inboxWatcher.directories().isEmpty())
        m_inboxWatcher.removePaths(m_inboxWatcher.directories());
    // A load still running is dropped when it finishes.
    ++m_loadGeneration;
    // What was searched for says something about the journal too.
    m_search.setQuery({});
    m_entries.clear();
    m_current = {};
    m_saved = {};
    m_inlineTags.clear();
    m_currentIsNew = false;
    m_loadErrors.clear();
    m_inboxErrors.clear();
    m_agents.clear();
    m_newRevision.reset();
    m_entriesDelay.stop();
    if (!m_entriesWatcher.directories().isEmpty())
        m_entriesWatcher.removePaths(m_entriesWatcher.directories());
    m_stamps.clear();
    m_conflicts.clear();
    m_changedElsewhere.reset();
    m_shareError.clear();
    m_agentError.clear();
    m_locatingFor.clear();
    m_locationError.clear();
    emit locationStateChanged();
    emit metadataChanged();
    emit currentChanged();
    emit currentIndexChanged();
    emit loadingChanged();
    setSaveState(Saved);
    m_vault->lock();
    return true;
}

QStringList Backend::pairedAgents() const {
    QStringList names;
    for (const Agents::Paired &agent : m_agents)
        if (!agent.revoked)
            names << agent.name;
    return names;
}

QStringList Backend::currentSharedWith() const {
    QStringList names;
    if (m_current.id.isEmpty())
        return names;
    for (const Agents::Paired &agent : m_agents)
        if (!agent.revoked && agent.shared.contains(m_current.id))
            names << agent.name;
    return names;
}

void Backend::setShareError(const QString &error) {
    if (error == m_shareError)
        return;
    m_shareError = error;
    emit metadataChanged();
}

bool Backend::shareWith(const QString &agent) {
    const auto key = m_vault->key();
    if (!key || m_current.id.isEmpty() || !m_current.author.isEmpty() || m_current.isBlank()
        || !pairedAgents().contains(agent))
        return false;
    // The agent gets what's saved, so it's saved first.
    if (!save())
        return false;
    QString error;
    const auto list = Agents::share(m_vault->path(), *key, agent, m_current, &error);
    if (!list) {
        setShareError(tr("Couldn't share the entry with %1: %2").arg(agent, error));
        return false;
    }
    m_agents = *list;
    m_shareError.clear();
    emit metadataChanged();
    return true;
}

bool Backend::unshareWith(const QString &agent) {
    const auto key = m_vault->key();
    if (!key || m_current.id.isEmpty() || !currentSharedWith().contains(agent))
        return false;
    QString error;
    const auto list = Agents::unshare(m_vault->path(), *key, agent, m_current.id, &error);
    if (!list) {
        setShareError(tr("Couldn't stop sharing the entry with %1: %2").arg(agent, error));
        return false;
    }
    m_agents = *list;
    m_shareError.clear();
    emit metadataChanged();
    return true;
}

void Backend::stampEntryFile(const QString &fileName) {
    const QFileInfo info(m_vault->entriesPath() + "/" + fileName);
    if (info.exists())
        m_stamps.insert(fileName, {info.lastModified().toMSecsSinceEpoch(), info.size()});
    else
        m_stamps.remove(fileName);
}

void Backend::rescanEntries() {
    const auto key = m_vault->key();
    // A full load still running reads e/ itself, and stamps it after.
    if (!key || m_load.isRunning())
        return;
    const QDir dir(m_vault->entriesPath());
    QHash<QString, QPair<qint64, qint64>> now;
    for (const QFileInfo &info : dir.entryInfoList({"*.omj"}, QDir::Files))
        now.insert(info.fileName(), {info.lastModified().toMSecsSinceEpoch(), info.size()});
    QStringList changed, removed;
    for (auto it = now.cbegin(); it != now.cend(); ++it)
        if (m_stamps.value(it.key(), {-1, -1}) != it.value())
            changed << it.key();
    for (auto it = m_stamps.cbegin(); it != m_stamps.cend(); ++it)
        if (!now.contains(it.key()))
            removed << it.key();
    m_stamps = now;
    if (changed.isEmpty() && removed.isEmpty())
        return;

    bool errorsChanged = false;
    for (const QString &name : std::as_const(changed)) {
        const QString of = EntryStore::conflictOf(name);
        const bool conflict = !of.isEmpty() && now.contains(of + ".omj");
        const QString id = conflict ? of : name.chopped(4);
        QString error;
        const auto entry = EntryStore::loadFile(dir.filePath(name), id, *key, &error);
        if (!entry) {
            m_loadErrors << name + ": " + error;
            errorsChanged = true;
            continue;
        }
        if (conflict) {
            m_conflicts.removeIf([&](const EntryStore::ConflictCopy &c) { return c.file == name; });
            m_conflicts << EntryStore::ConflictCopy{name, QFileInfo(dir.filePath(name)).lastModified(), *entry};
            continue;
        }
        if (id != m_current.id) {
            m_entries.upsert(*entry);
            continue;
        }
        // The open entry: as saved here, it's nothing new. Without edits it
        // shows the new version; with edits, you choose.
        if (*entry == m_saved)
            continue;
        if (m_current == m_saved) {
            m_entries.upsert(*entry);
            setCurrent(*entry, false);
        } else {
            m_autosave.stop();
            m_changedElsewhere = *entry;
            setSaveState(Unsaved);
        }
    }
    for (const QString &name : std::as_const(removed)) {
        if (m_conflicts.removeIf([&](const EntryStore::ConflictCopy &c) { return c.file == name; }) > 0)
            continue;
        const QString id = name.chopped(4);
        const Entry *entry = m_entries.find(id);
        // Deleted elsewhere: it goes, unless it's open here, where saving
        // writes it back.
        if (entry && entry->author.isEmpty() && id != m_current.id)
            m_entries.remove(id);
    }
    if (errorsChanged)
        emit loadingChanged();
    emit metadataChanged();
    emit currentIndexChanged();
}

const EntryStore::ConflictCopy *Backend::conflictForCurrent() const {
    if (m_current.id.isEmpty())
        return nullptr;
    for (const EntryStore::ConflictCopy &conflict : m_conflicts)
        if (conflict.entry.id == m_current.id)
            return &conflict;
    return nullptr;
}

QVariantMap Backend::currentConflict() const {
    const EntryStore::ConflictCopy *conflict = conflictForCurrent();
    if (!conflict)
        return {};
    return {{"text", conflict->entry.body}, {"modified", conflict->modified}};
}

bool Backend::keepOwnCopy() {
    const EntryStore::ConflictCopy *conflict = conflictForCurrent();
    if (!conflict)
        return false;
    const QString file = conflict->file;
    if (!QFile::remove(m_vault->entriesPath() + "/" + file) && QFile::exists(m_vault->entriesPath() + "/" + file))
        return false;
    m_conflicts.removeIf([&](const EntryStore::ConflictCopy &c) { return c.file == file; });
    m_stamps.remove(file);
    emit metadataChanged();
    return true;
}

bool Backend::useConflictCopy() {
    const EntryStore::ConflictCopy *conflict = conflictForCurrent();
    if (!conflict)
        return false;
    const Entry copy = conflict->entry;
    // Its text and what's set on it, under the open entry's id.
    m_current.body = copy.body;
    m_current.tags = copy.tags;
    m_current.location = copy.location;
    m_current.created = copy.created;
    m_current.otherFrontMatter = copy.otherFrontMatter;
    m_inlineTags = EntryStore::inlineTags(m_current.body);
    emit metadataChanged();
    emit currentChanged();
    edited();
    // The copy goes only once its text is safe in the entry.
    return save() && keepOwnCopy();
}

void Backend::showChangedVersion() {
    if (!m_changedElsewhere)
        return;
    const Entry entry = *m_changedElsewhere;
    m_entries.upsert(entry);
    setCurrent(entry, false);
}

bool Backend::keepMyChanges() {
    if (!m_changedElsewhere)
        return false;
    m_changedElsewhere.reset();
    emit metadataChanged();
    return save();
}

void Backend::showNewRevision() {
    if (!m_newRevision || m_newRevision->id != m_current.id)
        return;
    const Entry entry = *m_newRevision;
    m_entries.upsert(entry);
    setCurrent(entry, false);
}

void Backend::keepRevision() {
    if (!m_newRevision)
        return;
    m_newRevision.reset();
    emit metadataChanged();
}

void Backend::setAgentError(const QString &error) {
    if (error == m_agentError)
        return;
    m_agentError = error;
    emit metadataChanged();
}

QString Backend::pairAgent(const QString &name) {
    const auto key = m_vault->key();
    if (!key)
        return {};
    QString error;
    const auto list = Agents::pair(m_vault->path(), *key, name.trimmed(), m_keyDirectory, &error);
    if (!list) {
        setAgentError(error);
        return {};
    }
    m_agents = *list;
    m_agentError.clear();
    emit metadataChanged();
    return Cli::agentSetup(name.trimmed(), m_vault->path());
}

bool Backend::removeAgent(const QString &name) {
    const auto key = m_vault->key();
    if (!key)
        return false;
    QString error;
    const auto list = Agents::remove(m_vault->path(), *key, name, m_keyDirectory, nullptr, &error);
    if (!list) {
        setAgentError(error);
        return false;
    }
    m_agents = *list;
    m_agentError.clear();
    // The open entry, if it was the agent's, is yours now, as on disk.
    for (Entry *entry : {&m_current, &m_saved}) {
        if (entry->author == name) {
            entry->origin = name;
            entry->author.clear();
            entry->revision = 0;
        }
    }
    emit metadataChanged();
    load();
    return true;
}

void Backend::lockKeepingUnsaved() {
    if (m_vault->locked())
        return;
    std::optional<Pending> pending;
    if (!save())
        pending = Pending{m_current, m_saved, m_currentIsNew};
    lock(true);
    if (pending) {
        m_pending = std::move(pending);
        emit savePendingChanged();
    }
}

void Backend::restorePending() {
    const Pending pending = std::move(*m_pending);
    m_pending.reset();
    emit savePendingChanged();
    // If it changed elsewhere while locked, such as on another computer,
    // saving would overwrite that unseen, so you choose instead.
    std::optional<Entry> elsewhere;
    if (const Entry *disk = m_entries.find(pending.saved.id);
        disk && pending.saved.author.isEmpty() && !(*disk == pending.saved))
        elsewhere = *disk;
    // Opened as it was last saved, then given back its edits, so it shows as
    // unsaved and the autosave tries again.
    m_entries.upsert(pending.saved);
    setCurrent(pending.saved, pending.isNew);
    m_current = pending.current;
    m_inlineTags = EntryStore::inlineTags(m_current.body);
    m_changedElsewhere = elsewhere;
    emit metadataChanged();
    emit currentChanged();
    edited();
    save();
}

bool Backend::leaveCurrent() {
    if (m_current.id.isEmpty())
        return true;
    if (!save())
        return false;
    if (m_currentIsNew && m_current.isBlank())
        m_entries.remove(m_current.id);
    return true;
}

void Backend::setCurrent(const Entry &entry, bool isNew) {
    m_current = entry;
    m_saved = entry;
    m_currentIsNew = isNew;
    m_inlineTags = EntryStore::inlineTags(entry.body);
    m_shareError.clear();
    m_newRevision.reset();
    m_changedElsewhere.reset();
    if (!m_locationError.isEmpty()) {
        m_locationError.clear();
        emit locationStateChanged();
    }
    setSaveState(Saved);
    emit metadataChanged();
    emit currentChanged();
    emit currentIndexChanged();
}

void Backend::setSaveState(SaveState state, const QString &error) {
    if (state == m_saveState && error == m_saveError)
        return;
    m_saveState = state;
    m_saveError = error;
    emit saveStateChanged();
}
