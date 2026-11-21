#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMimeData>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>
#include <QtTest>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agents.h"
#include "backend.h"
#include "clipboardguard.h"
#include "crypto.h"
#include "entrymodel.h"
#include "entrystore.h"
#include "inbox.h"
#include "location.h"
#include "locker.h"
#include "markdownhighlighter.h"
#include "mcp.h"
#include "preferences.h"
#include "searchmodel.h"
#include "textfold.h"
#include "vault.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

// QTest::keyClicks only takes widgets; a window gets one key at a time.
void typeText(QWindow *window, const QString &text) {
    for (const QChar c : text)
        QTest::keyClick(window, c.toLatin1());
}

// The format the highlighter gave a character of a line.
QTextCharFormat formatAt(QTextDocument &document, int line, int column) {
    const QTextBlock block = document.findBlockByNumber(line);
    for (const QTextLayout::FormatRange &range : block.layout()->formats())
        if (column >= range.start && column < range.start + range.length)
            return range.format;
    return {};
}

// What a run of the omajournal binary printed, and how it ended.
struct CliRun {
    int exitCode = -1;
    QByteArray out;
    QByteArray err;
    const QJsonObject json() const { return QJsonDocument::fromJson(out).object(); }
};

// Runs omajournal with HOME in home, so it reads neither the user's settings
// nor their language. passphrases, when given, arrive on fd 3 through a
// pipe, as --passphrase-fd 3 reads them.
CliRun runCli(const QString &home, QStringList arguments, const QByteArray &passphrases = {},
              const QByteArray &input = {}) {
    int fds[2] = {-1, -1};
    const bool piped = !passphrases.isNull();
    if (piped) {
        if (pipe2(fds, O_CLOEXEC) != 0 || ::write(fds[1], passphrases.constData(), passphrases.size()) < 0)
            return {};
        close(fds[1]);
        arguments << "--passphrase-fd" << "3";
    }
    QProcess process;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert("HOME", home);
    environment.remove("QT_QPA_PLATFORM");
    process.setProcessEnvironment(environment);
    const int readEnd = fds[0];
    if (piped)
        process.setChildProcessModifier([readEnd] { dup2(readEnd, 3); });
    process.start(OMAJOURNAL_BINARY, arguments);
    if (piped)
        close(readEnd);
    CliRun run;
    if (!process.waitForStarted())
        return run;
    process.write(input);
    process.closeWriteChannel();
    if (!process.waitForFinished(30000))
        return run;
    run.exitCode = process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1;
    run.out = process.readAllStandardOutput();
    run.err = process.readAllStandardError();
    return run;
}

// The item named name among root's visual descendants. A Repeater's items
// have a visual parent but no QObject parent, so findChild misses them.
QQuickItem *descendant(QQuickItem *root, const QString &name) {
    if (!root)
        return nullptr;
    for (QQuickItem *child : root->childItems()) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *found = descendant(child, name))
            return found;
    }
    return nullptr;
}

// A journal with cheap key limits, which the command line reads from its key file.
bool makeJournal(const QString &directory, const QString &passphrase) {
    Vault vault(directory + "-settings.json", directory, Crypto::KdfLimits::minimum());
    QSignalSpy created(&vault, &Vault::created);
    vault.create(passphrase);
    return created.wait(10000) && vault.exists();
}

// Pairs an agent with a journal the way `agents pair` does, with its key
// file in keyDirectory.
Agents::KeyFile pairAgent(const QString &journal, const Crypto::SecretKey &master, const QString &name,
                          const QString &keyDirectory) {
    Agents::KeyFile key{name, journal, Crypto::inboxKeyPair(master).publicKey,
                        {Crypto::SecretKey::random(), Crypto::SecretKey::random()}};
    auto list = Agents::readList(journal, master).value_or(QList<Agents::Paired>());
    list.append({name, Crypto::boxKeyPairFromSeed(key.keys.boxSeed).publicKey,
                 Crypto::signPublicKey(key.keys.signSeed), QDateTime::currentDateTime(), false, {}, {}});
    Agents::writeList(journal, master, list);
    Agents::writeKeyFile(Agents::keyFilePath(keyDirectory, name), key);
    return key;
}

// Whether only the owner may read or write a file or folder.
bool ownerOnly(const QString &path) {
    const auto others = QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup | QFile::ReadOther
                      | QFile::WriteOther | QFile::ExeOther;
    return (QFile::permissions(path) & others) == 0;
}

// What one MCP tool call answered: its text, and whether it was an error.
struct ToolAnswer {
    QString text;
    bool isError = true;
    const QJsonObject json() const { return QJsonDocument::fromJson(text.toUtf8()).object(); }
};

ToolAnswer callTool(McpServer &server, const QString &tool, const QJsonObject &arguments = {}) {
    const auto answer = server.handle(QJsonObject{{"jsonrpc", "2.0"},
                                                  {"id", 7},
                                                  {"method", "tools/call"},
                                                  {"params", QJsonObject{{"name", tool}, {"arguments", arguments}}}});
    if (!answer)
        return {};
    const QJsonObject result = answer->value("result").toObject();
    return {result.value("content").toArray().first()["text"].toString(), result["isError"].toBool()};
}

// Answers location requests with what the test says, when it says.
class FakeLocation : public LocationSource {
    Q_OBJECT
public:
    using LocationSource::LocationSource;
    void request() override { ++requests; }
    int requests = 0;
};

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class OmajournalTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QVERIFY(Crypto::initialize());
        QQuickStyle::setStyle("Material");
        Backend::registerQmlTypes();
    }

    // --- Encryption ---------------------------------------------------------

    void filesRoundTrip_data() {
        QTest::addColumn<int>("size");
        for (int size : {0, 1, 100, 65535, 65536, 65537, 200000})
            QTest::newRow(qPrintable(QString::number(size))) << size;
    }

    void filesRoundTrip() {
        QFETCH(int, size);
        const Crypto::SecretKey key = Crypto::SecretKey::random();
        const QByteArray plaintext = Crypto::randomBytes(size);
        const QByteArray file = Crypto::encryptFile(key, plaintext);
        QVERIFY(file.startsWith("OMJ1"));
        const auto decrypted = Crypto::decryptFile(key, file);
        QVERIFY(decrypted);
        QCOMPARE(*decrypted, plaintext);
        // A fresh file id each time, so the same text never encrypts the same.
        QVERIFY(Crypto::encryptFile(key, plaintext) != file);
    }

    void filesDetectTamperingAndTruncation() {
        const Crypto::SecretKey key = Crypto::SecretKey::random();
        const QByteArray file = Crypto::encryptFile(key, Crypto::randomBytes(150000));
        QVERIFY(Crypto::decryptFile(key, file));

        // Any byte changed: the id, the stream header, the first and last chunks.
        for (int at : {5, 20, 60, int(file.size()) - 1}) {
            QByteArray damaged = file;
            damaged[at] = char(damaged[at] ^ 1);
            QVERIFY2(!Crypto::decryptFile(key, damaged), qPrintable(QString::number(at)));
        }
        QString error;
        QVERIFY(!Crypto::decryptFile(key, file.chopped(1), &error));
        // Cut exactly after a whole chunk, so only the missing final tag tells.
        const int firstChunkEnd = 4 + 8 + 24 + 65536 + 17;
        QVERIFY(!Crypto::decryptFile(key, file.left(firstChunkEnd), &error));
        QCOMPARE(error, QString("The file was cut short."));
        QVERIFY(!Crypto::decryptFile(key, file + "x", &error));
        QVERIFY(!Crypto::decryptFile(key, "hello world, not encrypted at all", &error));
        QCOMPARE(error, QString("This isn't an Omajournal file."));
        QVERIFY(!Crypto::decryptFile(Crypto::SecretKey::random(), file));
    }

    void wrappedKeysNeedTheRightKeyAndSlot() {
        const Crypto::SecretKey wrapping = Crypto::SecretKey::random(), secret = Crypto::SecretKey::random();
        const Crypto::Wrapped wrapped = Crypto::wrap(wrapping, secret, "slot a");
        const auto opened = Crypto::unwrap(wrapping, wrapped, "slot a");
        QVERIFY(opened);
        QCOMPARE(QByteArray(reinterpret_cast<const char *>(opened->data()), 32),
                 QByteArray(reinterpret_cast<const char *>(secret.data()), 32));
        QVERIFY(!Crypto::unwrap(wrapping, wrapped, "slot b"));
        QVERIFY(!Crypto::unwrap(Crypto::SecretKey::random(), wrapped, "slot a"));
    }

    void passphrasesDeriveTheSameKeyFromTheSameSalt() {
        const QByteArray salt = Crypto::randomBytes(16);
        const auto limits = Crypto::KdfLimits::minimum();
        const auto a = Crypto::keyFromPassphrase("correct horse", salt, limits);
        const auto b = Crypto::keyFromPassphrase("correct horse", salt, limits);
        const auto c = Crypto::keyFromPassphrase("correct horsf", salt, limits);
        QVERIFY(a && b && c);
        QCOMPARE(QByteArray(reinterpret_cast<const char *>(a->data()), 32),
                 QByteArray(reinterpret_cast<const char *>(b->data()), 32));
        QVERIFY(QByteArray(reinterpret_cast<const char *>(a->data()), 32)
                != QByteArray(reinterpret_cast<const char *>(c->data()), 32));
        QVERIFY(!Crypto::keyFromPassphrase("x", "short salt", limits));
    }

    void recoveryKeysRoundTrip() {
        const QByteArray bytes = Crypto::randomBytes(32);
        const QString key = Crypto::encodeRecoveryKey(bytes);
        QCOMPARE(key.split('-').size(), 13);
        QCOMPARE(QString(key).remove('-').size(), 52);
        const QString typed = Crypto::encodeRecoveryKey(bytes);
        QCOMPARE(Crypto::decodeRecoveryKey(typed), bytes);
        QCOMPARE(Crypto::decodeRecoveryKey(typed.toLower().replace('-', ' ')), bytes);
        QVERIFY(Crypto::decodeRecoveryKey(typed.chopped(5)).isEmpty());
        QVERIFY(Crypto::decodeRecoveryKey(typed + "AAAA").isEmpty());
        QVERIFY(Crypto::decodeRecoveryKey("not a key!").isEmpty());
        QVERIFY(Vault::confirmsRecoveryKey(typed, typed.right(9).toLower()));
        QVERIFY(!Vault::confirmsRecoveryKey(typed, typed.right(4)));
    }

    void inboxKeyComesFromTheMasterKey() {
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        const Crypto::BoxKeyPair a = Crypto::inboxKeyPair(master), b = Crypto::inboxKeyPair(master);
        QCOMPARE(a.publicKey.size(), 32);
        QCOMPARE(a.publicKey, b.publicKey);
        QVERIFY(Crypto::inboxKeyPair(Crypto::SecretKey::random()).publicKey != a.publicKey);
    }

    void agentFilesOpenForTheJournalAndTheirAgentOnly() {
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        const Crypto::BoxKeyPair inbox = Crypto::inboxKeyPair(master);
        const Crypto::AgentKeys claude{Crypto::SecretKey::random(), Crypto::SecretKey::random()};
        const Crypto::AgentKeys codex{Crypto::SecretKey::random(), Crypto::SecretKey::random()};
        const QByteArray plaintext = "---\ncreated: 2026-11-21T09:00:00+01:00\nauthor: claude\n---\nToday's work\n"
                                   + Crypto::randomBytes(70000).toHex();
        const QByteArray file = Crypto::encryptAgentFile(claude, inbox.publicKey, plaintext);
        QVERIFY(file.startsWith("OMA1"));
        QVERIFY(Crypto::encryptAgentFile(claude, "short", plaintext).isEmpty());

        auto asJournal = Crypto::decryptAgentFile(file, inbox, true);
        QVERIFY(asJournal);
        QCOMPARE(asJournal->plaintext, plaintext);
        QCOMPARE(asJournal->signPublicKey, Crypto::signPublicKey(claude.signSeed));
        auto asClaude = Crypto::decryptAgentFile(file, Crypto::boxKeyPairFromSeed(claude.boxSeed), false);
        QVERIFY(asClaude);
        QCOMPARE(asClaude->plaintext, plaintext);

        // Another agent, or the agent posing as the journal, can't open it.
        QString error;
        QVERIFY(!Crypto::decryptAgentFile(file, Crypto::boxKeyPairFromSeed(codex.boxSeed), false, &error));
        QCOMPARE(error, QString("The file wasn't written for this journal."));
        QVERIFY(!Crypto::decryptAgentFile(file, Crypto::boxKeyPairFromSeed(claude.boxSeed), true));
        // Nor is an .oma an .omj, or the other way round.
        QVERIFY(!Crypto::decryptFile(master, file));
        QVERIFY(!Crypto::decryptAgentFile(Crypto::encryptFile(master, plaintext), inbox, true));

        // Any byte changed or cut, or a signing key swapped, is caught by the signature.
        for (int at : {0, 10, 40, 120, 200, 240, int(file.size()) / 2, int(file.size()) - 1}) {
            QByteArray damaged = file;
            damaged[at] = char(damaged[at] ^ 1);
            QVERIFY2(!Crypto::decryptAgentFile(damaged, inbox, true), qPrintable(QString::number(at)));
        }
        QVERIFY(!Crypto::decryptAgentFile(file.chopped(1), inbox, true));
        QVERIFY(!Crypto::decryptAgentFile(file + "x", inbox, true));
        QByteArray swapped = file;
        swapped.replace(4, 32, Crypto::signPublicKey(codex.signSeed));
        QVERIFY(!Crypto::decryptAgentFile(swapped, inbox, true, &error));
        QVERIFY(error.contains("signature"));
        // An empty body still has its final chunk.
        auto empty = Crypto::decryptAgentFile(Crypto::encryptAgentFile(codex, inbox.publicKey, {}), inbox, true);
        QVERIFY(empty);
        QVERIFY(empty->plaintext.isEmpty());
    }

    // --- Agents -------------------------------------------------------------

    void entriesKeepWhoWroteThem() {
        Entry agents(EntryStore::newId(), EntryStore::now(), "# Summary\nDone.");
        agents.author = "claude";
        agents.revision = 3;
        QCOMPARE(*EntryStore::parse(agents.id, EntryStore::serialize(agents)), agents);
        Entry mine = agents;
        mine.author.clear();
        mine.revision = 0;
        mine.origin = "claude";
        QCOMPARE(*EntryStore::parse(mine.id, EntryStore::serialize(mine)), mine);

        // Whatever is in e/ is yours: an author line there says where it came from.
        QTemporaryDir dir;
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        QVERIFY(EntryStore::save(dir.path(), master, agents));
        const auto loaded = EntryStore::loadAll(dir.path(), master);
        QCOMPARE(loaded.entries.size(), 1);
        QCOMPARE(loaded.entries.first().author, QString());
        QCOMPARE(loaded.entries.first().origin, QString("claude"));
        QCOMPARE(loaded.entries.first().revision, 0);
    }

    void agentKeysAndTheirListRoundTrip() {
        QVERIFY(Agents::validName("claude"));
        QVERIFY(Agents::validName("gemini-cli_2"));
        for (const char *name : {"", "Claude", "2claude", "../claude", "claude/x", "a b",
                                 "abcdefghijklmnopqrstuvwxyzabcdefg"})
            QVERIFY2(!Agents::validName(name), name);
        QVERIFY(Agents::validId(EntryStore::newId()));
        QVERIFY(!Agents::validId("../journal.key"));
        QVERIFY(!Agents::validId(EntryStore::newId().toUpper()));

        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        QVERIFY(QDir().mkpath(journal));
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        QCOMPARE(Agents::readList(journal, master)->size(), 0);
        const Agents::KeyFile paired = pairAgent(journal, master, "claude", keys);

        const QString path = Agents::keyFilePath(keys, "claude");
        QVERIFY(ownerOnly(path));
        QVERIFY(ownerOnly(keys));
        const auto key = Agents::readKeyFile(path);
        QVERIFY(key);
        QCOMPARE(key->name, QString("claude"));
        QCOMPARE(key->journal, journal);
        QCOMPARE(key->inboxPublicKey, Crypto::inboxKeyPair(master).publicKey);
        QCOMPARE(Crypto::signPublicKey(key->keys.signSeed), Crypto::signPublicKey(paired.keys.signSeed));

        const auto list = Agents::readList(journal, master);
        QVERIFY(list);
        QCOMPARE(list->size(), 1);
        QCOMPARE(list->first().name, QString("claude"));
        QCOMPARE(list->first().signPublicKey, Crypto::signPublicKey(paired.keys.signSeed));
        QVERIFY(!list->first().revoked);
        QVERIFY(ownerOnly(Agents::listPath(journal)));
        // The list is sealed under the master key: no other key opens it.
        QVERIFY(!Agents::readList(journal, Crypto::SecretKey::random()));
        QVERIFY(write(dir.filePath("bad.key"), "{\"format\": \"omajournal-agent\"}"));
        QVERIFY(!Agents::readKeyFile(dir.filePath("bad.key")));
    }

    void inboxReachesOnlyItsAgentsEntries() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        QVERIFY(QDir().mkpath(journal));
        QVERIFY(write(journal + "/journal.key", "{}"));
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        QString error;

        Inbox unpaired("claude", keys);
        QVERIFY(!unpaired.paired());
        QVERIFY(unpaired.problem().contains("omajournal agents pair claude"));
        QVERIFY(!unpaired.write("Hello", &error));
        QCOMPARE(error, unpaired.problem());
        QVERIFY(!Inbox("Claude", keys).paired());

        const Agents::KeyFile claudeKey = pairAgent(journal, master, "claude", keys);
        pairAgent(journal, master, "codex", keys);
        Inbox claude("claude", keys), codex("codex", keys);
        QVERIFY(claude.paired());

        const auto written = claude.write("# Today\r\nFixed the build #work", &error);
        QVERIFY2(written, qPrintable(error));
        const QString id = written->value("id").toString();
        QVERIFY(Agents::validId(id));
        QVERIFY(ownerOnly(journal + "/a/" + id + ".oma"));
        QVERIFY(ownerOnly(journal + "/a"));
        auto mine = claude.list(&error);
        QCOMPARE(mine->size(), 1);
        QCOMPARE(mine->first()["title"].toString(), QString("Today"));
        QCOMPARE(mine->first()["revision"].toInt(), 1);
        QCOMPARE(mine->first()["tags"].toArray(), QJsonArray{"work"});
        QCOMPARE(claude.read(id, &error)->value("body").toString(), QString("# Today\nFixed the build #work"));
        QCOMPARE(claude.status()["entries"].toInt(), 1);

        // Another agent can't see it, read it, change it or delete it.
        QCOMPARE(codex.list(&error)->size(), 0);
        QVERIFY(!codex.read(id, &error));
        QVERIFY(error.startsWith("None of your entries"));
        QVERIFY(!codex.edit(id, "Mine now", &error));
        QVERIFY(!codex.remove(id, &error));

        QCOMPARE(claude.edit(id, "# Today\nFixed the build, then the tests", &error)->value("revision").toInt(), 2);
        QCOMPARE(claude.read(id, &error)->value("body").toString(), QString("# Today\nFixed the build, then the tests"));
        for (const char *bad : {"../journal.key", "", "e/x"}) {
            QVERIFY(!claude.read(bad, &error));
            QVERIFY(error.contains("isn't an entry id"));
        }
        QVERIFY(!claude.write("  \n", &error));
        QVERIFY(!claude.write(QString(Inbox::maxBodySize + 1, 'x'), &error));
        QVERIFY(error.contains("too long"));

        // The app reads it as claude's, and codex's as codex's.
        const QString codexId = codex.write("Codex's note", &error)->value("id").toString();
        auto loaded = Agents::loadInbox(journal, master);
        QCOMPARE(loaded.entries.size(), 2);
        QVERIFY(loaded.errors.isEmpty());
        for (const Entry &entry : loaded.entries)
            QCOMPARE(entry.author, entry.id == id ? QString("claude") : QString("codex"));

        // A file from an agent that isn't paired, or one claude signed in
        // codex's name, is reported and not loaded.
        const QByteArray inboxKey = Crypto::inboxKeyPair(master).publicKey;
        Entry stranger(EntryStore::newId(), EntryStore::now(), "From nowhere");
        stranger.author = "stranger";
        stranger.revision = 1;
        QVERIFY(write(journal + "/a/" + stranger.id + ".oma",
                      Crypto::encryptAgentFile({Crypto::SecretKey::random(), Crypto::SecretKey::random()}, inboxKey,
                                               EntryStore::serialize(stranger))));
        Entry posing(EntryStore::newId(), EntryStore::now(), "Not really codex");
        posing.author = "codex";
        posing.revision = 1;
        QVERIFY(write(journal + "/a/" + posing.id + ".oma",
                      Crypto::encryptAgentFile(claudeKey.keys, inboxKey, EntryStore::serialize(posing))));
        loaded = Agents::loadInbox(journal, master);
        QCOMPARE(loaded.entries.size(), 2);
        QCOMPARE(loaded.errors.size(), 2);
        QVERIFY(loaded.errors.join('\n').contains("isn't paired"));
        QVERIFY(loaded.errors.join('\n').contains("someone else"));
        QFile::remove(journal + "/a/" + stranger.id + ".oma");
        QFile::remove(journal + "/a/" + posing.id + ".oma");

        // Taken over, it's in e/ as yours, and claude hears it's no longer its own.
        const Entry claudes = *std::find_if(loaded.entries.begin(), loaded.entries.end(),
                                            [&](const Entry &e) { return e.id == id; });
        const auto taken = Agents::takeOver(journal, master, claudes, &error);
        QVERIFY2(taken, qPrintable(error));
        QCOMPARE(taken->author, QString());
        QCOMPARE(taken->origin, QString("claude"));
        QVERIFY(QFileInfo::exists(journal + "/e/" + id + ".omj"));
        QVERIFY(!QFileInfo::exists(journal + "/a/" + id + ".oma"));
        QVERIFY(!claude.read(id, &error));
        QVERIFY(error.contains("no longer yours"));
        QVERIFY(!claude.edit(id, "Again", &error));
        QVERIFY(error.contains("no longer yours"));
        QCOMPARE(claude.list(&error)->size(), 0);
        QCOMPARE(EntryStore::loadAll(journal + "/e", master).entries.first().origin, QString("claude"));

        QVERIFY(codex.remove(codexId, &error));
        QCOMPARE(Agents::loadInbox(journal, master).entries.size(), 0);

        // Once removed, an agent that still has its key writes to no effect.
        auto list = *Agents::readList(journal, master);
        list.first().revoked = true;
        QVERIFY(Agents::writeList(journal, master, list));
        QVERIFY(claude.write("Too late", &error));
        loaded = Agents::loadInbox(journal, master);
        QCOMPARE(loaded.entries.size(), 0);
        QVERIFY(loaded.errors.join('\n').contains("which was removed"));
    }

    void sharedFilesOpenOnlyForTheirAgentAndEntry() {
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        const Crypto::BoxKeyPair inbox = Crypto::inboxKeyPair(master);
        const Crypto::BoxKeyPair claude = Crypto::boxKeyPairFromSeed(Crypto::SecretKey::random());
        const Crypto::BoxKeyPair codex = Crypto::boxKeyPairFromSeed(Crypto::SecretKey::random());
        const QString id = EntryStore::newId(), other = EntryStore::newId();
        const QByteArray text = Crypto::randomBytes(70000);
        const QByteArray file = Crypto::encryptSharedFile(inbox, claude.publicKey, id, text);
        QVERIFY(file.startsWith("OMS1"));
        QString error;
        QCOMPARE(Crypto::decryptSharedFile(file, claude, inbox.publicKey, id, &error).value_or(QByteArray()), text);
        // Not another agent, not as another entry, not from another journal.
        QVERIFY(!Crypto::decryptSharedFile(file, codex, inbox.publicKey, id));
        QVERIFY(!Crypto::decryptSharedFile(file, claude, inbox.publicKey, other, &error));
        QVERIFY(error.contains("another entry"));
        const Crypto::BoxKeyPair elsewhere = Crypto::inboxKeyPair(Crypto::SecretKey::random());
        QVERIFY(!Crypto::decryptSharedFile(file, claude, elsewhere.publicKey, id));
        // An agent can't forge one from the journal for another agent.
        QVERIFY(!Crypto::decryptSharedFile(Crypto::encryptSharedFile(claude, codex.publicKey, id, text), codex,
                                           inbox.publicKey, id));
        for (int at : {6, 40, 120, int(file.size()) - 1}) {
            QByteArray damaged = file;
            damaged[at] = char(damaged[at] ^ 1);
            QVERIFY2(!Crypto::decryptSharedFile(damaged, claude, inbox.publicKey, id), qPrintable(QString::number(at)));
        }
        QVERIFY(Crypto::encryptSharedFile(inbox, "short", id, text).isEmpty());
        QVERIFY(Crypto::encryptSharedFile(inbox, claude.publicKey, "../e/x", text).isEmpty());
    }

    void agentsGetOnlyWhatsSharedWithThem() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        QVERIFY(QDir().mkpath(journal));
        QVERIFY(write(journal + "/journal.key", "{}"));
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        pairAgent(journal, master, "claude", keys);
        pairAgent(journal, master, "codex", keys);
        Inbox claude("claude", keys), codex("codex", keys);
        QString error;

        Entry entry(EntryStore::newId(), EntryStore::now(), "# Dinner\nWith friends #people");
        entry.tags = {"evening"};
        entry.location = {9.93, 76.26, 20, true};
        entry.origin = "codex";
        QVERIFY(claude.listShared(&error)->isEmpty());
        QVERIFY(!claude.readShared(entry.id, &error));

        auto list = Agents::share(journal, master, "claude", entry, &error);
        QVERIFY2(list, qPrintable(error));
        QCOMPARE(list->first().shared, QStringList{entry.id});
        const QString copy = Agents::sharedPath(journal, "claude") + "/" + entry.id + ".oms";
        QVERIFY(ownerOnly(copy));
        QVERIFY(ownerOnly(Agents::sharedPath(journal, "claude")));
        QVERIFY(ownerOnly(journal + "/s"));
        // Its text, date and tags; never where it was written.
        auto read = claude.readShared(entry.id, &error);
        QVERIFY2(read, qPrintable(error));
        QCOMPARE(read->value("body").toString(), entry.body);
        QCOMPARE(read->value("tags").toArray(), QJsonArray({"evening", "people"}));
        QVERIFY(!QJsonDocument(*read).toJson().contains("9.93"));
        QCOMPARE(Agents::sharedCopy(entry).location.valid, false);
        QCOMPARE(Agents::sharedCopy(entry).origin, QString());
        QVERIFY(!codex.readShared(entry.id, &error));
        QVERIFY(codex.listShared(&error)->isEmpty());
        // Nor is it one of claude's own.
        QVERIFY(!claude.read(entry.id, &error));
        QVERIFY(!claude.edit(entry.id, "mine now", &error));

        // Copied into another agent's folder, or under another id, it won't open.
        QVERIFY(QDir().mkpath(Agents::sharedPath(journal, "codex")));
        QVERIFY(QFile::copy(copy, Agents::sharedPath(journal, "codex") + "/" + entry.id + ".oms"));
        QVERIFY(!codex.readShared(entry.id, &error));
        const QString elsewhere = EntryStore::newId();
        QVERIFY(QFile::copy(copy, Agents::sharedPath(journal, "claude") + "/" + elsewhere + ".oms"));
        QVERIFY(!claude.readShared(elsewhere, &error));
        QCOMPARE(claude.listShared(&error)->size(), 1);
        // Tidying removes every copy no grant covers.
        Agents::tidyShared(journal, *Agents::readList(journal, master));
        QVERIFY(!QFile::exists(Agents::sharedPath(journal, "codex") + "/" + entry.id + ".oms"));
        QVERIFY(!QFile::exists(Agents::sharedPath(journal, "claude") + "/" + elsewhere + ".oms"));
        // Anything under s/ that isn't a paired agent's folder goes too.
        QVERIFY(write(journal + "/s/stray", "x"));
        QVERIFY(QDir().mkpath(journal + "/s/gemini"));
        Agents::tidyShared(journal, *Agents::readList(journal, master));
        QVERIFY(!QFile::exists(journal + "/s/stray"));
        QVERIFY(!QFile::exists(journal + "/s/gemini"));
        QVERIFY(QFile::exists(copy));

        // Saving again updates the copy.
        entry.body = "# Dinner\nWith friends, and dessert";
        QVERIFY(Agents::refreshShared(journal, master, *Agents::readList(journal, master), entry, &error));
        QCOMPARE(claude.readShared(entry.id, &error)->value("body").toString(), entry.body);

        // Sharing twice is one grant; unsharing deletes the copy, and the
        // history keeps both.
        QVERIFY(Agents::share(journal, master, "claude", entry, &error));
        list = Agents::unshare(journal, master, "claude", entry.id, &error);
        QVERIFY2(list, qPrintable(error));
        QVERIFY(list->first().shared.isEmpty());
        QCOMPARE(list->first().history.size(), 2);
        QVERIFY(list->first().history.first().shared);
        QVERIFY(!list->first().history.last().shared);
        QVERIFY(!QFile::exists(copy));
        QVERIFY(!claude.readShared(entry.id, &error));
        QCOMPARE(Agents::readList(journal, master)->first().history, list->first().history);

        // Only your own entries, to paired agents, under real ids.
        Entry agents = entry;
        agents.author = "codex";
        QVERIFY(!Agents::share(journal, master, "claude", agents, &error));
        QVERIFY(!Agents::share(journal, master, "gemini", entry, &error));
        QVERIFY(!Agents::unshare(journal, master, "claude", "../journal", &error));

        // A removed agent's grants are gone, whatever the file says.
        QVERIFY(Agents::share(journal, master, "claude", entry, &error));
        auto revoked = *Agents::readList(journal, master);
        revoked.first().revoked = true;
        QVERIFY(Agents::writeList(journal, master, revoked));
        QVERIFY(Agents::readList(journal, master)->first().shared.isEmpty());
        Agents::tidyShared(journal, *Agents::readList(journal, master));
        QVERIFY(!QFile::exists(Agents::sharedPath(journal, "claude")));
        QVERIFY(!Agents::share(journal, master, "claude", entry, &error));
    }

    void mcpServesAnAgentItsOwnEntriesOnly() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        QVERIFY(QDir().mkpath(journal));
        QVERIFY(write(journal + "/journal.key", "{}"));
        const Crypto::SecretKey master = Crypto::SecretKey::random();
        McpServer server("claude", keys), codex("codex", keys);

        // It speaks the client's protocol version when it knows it.
        auto initialize = [&](const QString &version) {
            return server.handle(QJsonObject{{"jsonrpc", "2.0"}, {"id", "init"}, {"method", "initialize"},
                                             {"params", QJsonObject{{"protocolVersion", version}}}})
                ->value("result").toObject();
        };
        QCOMPARE(initialize("2025-06-18")["protocolVersion"].toString(), QString("2025-06-18"));
        QCOMPARE(initialize("1999-01-01")["protocolVersion"].toString(), McpServer::protocolVersions().last());
        QVERIFY(initialize("2025-06-18")["instructions"].toString().contains("passphrase"));
        QVERIFY(initialize("2025-06-18")["capabilities"].toObject().contains("tools"));

        // Exactly eight tools, and none takes a name.
        const auto listed = server.handle(QJsonObject{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/list"}});
        QStringList names;
        for (const QJsonValue &tool : listed->value("result")["tools"].toArray()) {
            names << tool["name"].toString();
            const QJsonObject properties = tool["inputSchema"]["properties"].toObject();
            for (const QString &property : properties.keys())
                QVERIFY2(property == "id" || property == "body", qPrintable(tool["name"].toString() + " " + property));
        }
        names.sort();
        QCOMPARE(names, QStringList({"journal_delete", "journal_edit", "journal_list_mine", "journal_list_shared",
                                     "journal_read_mine", "journal_read_shared", "journal_status", "journal_write"}));

        // Before pairing, every tool says how to pair.
        QCOMPARE(callTool(server, "journal_status").json()["paired"].toBool(), false);
        ToolAnswer answer = callTool(server, "journal_write", {{"body", "Hello"}});
        QVERIFY(answer.isError);
        QVERIFY(answer.text.contains("omajournal agents pair claude"));

        pairAgent(journal, master, "claude", keys);
        pairAgent(journal, master, "codex", keys);
        answer = callTool(server, "journal_write", {{"body", "# Notes\nFirst"}});
        QVERIFY2(!answer.isError, qPrintable(answer.text));
        const QString id = answer.json()["id"].toString();
        QCOMPARE(callTool(server, "journal_list_mine").json()["entries"].toArray().first()["id"].toString(), id);
        QVERIFY(!callTool(server, "journal_edit", {{"id", id}, {"body", "# Notes\nSecond"}}).isError);
        QCOMPARE(callTool(server, "journal_read_mine", {{"id", id}}).json()["body"].toString(), QString("# Notes\nSecond"));
        QCOMPARE(callTool(server, "journal_status").json()["entries"].toInt(), 1);
        QVERIFY(callTool(codex, "journal_read_mine", {{"id", id}}).isError);
        QVERIFY(callTool(codex, "journal_delete", {{"id", id}}).isError);
        QVERIFY(callTool(server, "journal_read_mine", {{"id", 12}}).isError);
        QVERIFY(callTool(server, "journal_write", {}).isError);
        QCOMPARE(Agents::loadInbox(journal, master).entries.first().body, QString("# Notes\nSecond"));
        QVERIFY(!callTool(server, "journal_delete", {{"id", id}}).isError);
        QCOMPARE(Agents::loadInbox(journal, master).entries.size(), 0);

        // An entry of the user's, once shared, can be read and not changed.
        Entry yours(EntryStore::newId(), EntryStore::now(), "# Plans\nFor the week #work");
        QVERIFY(callTool(server, "journal_read_shared", {{"id", yours.id}}).isError);
        QVERIFY(Agents::share(journal, master, "claude", yours));
        QCOMPARE(callTool(server, "journal_list_shared").json()["entries"].toArray().first()["title"].toString(),
                 QString("Plans"));
        QCOMPARE(callTool(server, "journal_read_shared", {{"id", yours.id}}).json()["body"].toString(), yours.body);
        QCOMPARE(callTool(server, "journal_status").json()["shared"].toInt(), 1);
        QVERIFY(callTool(server, "journal_edit", {{"id", yours.id}, {"body", "changed"}}).isError);
        QVERIFY(callTool(server, "journal_delete", {{"id", yours.id}}).isError);
        QVERIFY(callTool(codex, "journal_read_shared", {{"id", yours.id}}).isError);
        QCOMPARE(callTool(codex, "journal_list_shared").json()["entries"].toArray().size(), 0);

        // Broken requests get JSON-RPC errors, and notifications no answer.
        QCOMPARE(server.handleLine("{not json")->value("error")["code"].toInt(), -32700);
        QCOMPARE(server.handleLine("[]")->value("error")["code"].toInt(), -32600);
        QCOMPARE(server.handleLine(R"({"id":1,"method":"ping"})")->value("error")["code"].toInt(), -32600);
        QVERIFY(!server.handleLine(R"({"jsonrpc":"2.0","method":"notifications/initialized"})"));
        QCOMPARE(server.handleLine(R"({"jsonrpc":"2.0","id":3,"method":"resources/list"})")->value("error")["code"].toInt(),
                 -32601);
        QCOMPARE(server.handleLine(R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"journal_export"}})")
                     ->value("error")["code"].toInt(),
                 -32602);
        QCOMPARE(server.handleLine(R"({"jsonrpc":"2.0","id":5,"method":"ping"})")->value("id").toInt(), 5);
    }

    void cliPairsAgentsAndServesThem() {
        QTemporaryDir home;
        const QString journal = home.filePath("journal");
        QVERIFY(makeJournal(journal, "correct horse battery"));
        const QByteArray passphrase = "correct horse battery\n";
        const QString keyFile = home.filePath(".config/omajournal/agents/claude.key");

        const CliRun pair = runCli(home.path(), {"agents", "pair", "claude", "--journal", journal}, passphrase);
        QCOMPARE(pair.exitCode, 0);
        QVERIFY2(pair.out.contains("claude mcp add --scope user omajournal -- "), pair.out.constData());
        QVERIFY(pair.out.contains("mcp --as claude"));
        QVERIFY(pair.out.contains("mcp__omajournal__*"));
        QVERIFY(pair.out.contains("Read(~/journal/**)"));
        QVERIFY(pair.out.contains("\"denyRead\""));
        QVERIFY(QFileInfo::exists(keyFile));
        QVERIFY(ownerOnly(keyFile));

        const CliRun again = runCli(home.path(), {"agents", "pair", "claude", "--journal", journal}, passphrase);
        QCOMPARE(again.exitCode, 1);
        QVERIFY(again.err.contains("already paired"));
        QCOMPARE(runCli(home.path(), {"agents", "pair", "Claude", "--journal", journal}, passphrase).exitCode, 1);
        QCOMPARE(runCli(home.path(), {"agents", "pair", "codex", "--journal", journal}, "wrong passphrase\n").exitCode, 1);
        const CliRun codex = runCli(home.path(), {"agents", "pair", "codex", "--journal", journal, "--json"}, passphrase);
        QCOMPARE(codex.exitCode, 0);
        QCOMPARE(codex.json()["mcp"]["args"].toArray(), QJsonArray({"mcp", "--as", "codex"}));

        // The server over stdio, as an agent's host runs it.
        const QByteArray requests =
            R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})"
            "\n"
            R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
            "\n"
            R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})"
            "\n"
            R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"journal_write","arguments":{"body":"# From Claude\nWrote the tests."}}})"
            "\n";
        const CliRun served = runCli(home.path(), {"mcp", "--as", "claude"}, {}, requests);
        QCOMPARE(served.exitCode, 0);
        const QList<QByteArray> answers = served.out.trimmed().split('\n');
        QCOMPARE(answers.size(), 3);
        QCOMPARE(QJsonDocument::fromJson(answers[0]).object().value("id").toInt(), 1);
        QCOMPARE(QJsonDocument::fromJson(answers[1]).object().value("result")["tools"].toArray().size(), 8);
        const QJsonObject written = QJsonDocument::fromJson(answers[2]).object().value("result").toObject();
        QVERIFY(!written["isError"].toBool());
        const QString id = QJsonDocument::fromJson(written.value("content")[0]["text"].toString().toUtf8()).object()["id"].toString();
        QVERIFY(Agents::validId(id));
        QCOMPARE(runCli(home.path(), {"mcp"}).exitCode, 1);

        CliRun listed = runCli(home.path(), {"agents", "list", "--journal", journal, "--json"}, passphrase);
        QCOMPARE(listed.exitCode, 0);
        QJsonArray agents = listed.json()["agents"].toArray();
        QCOMPARE(agents.size(), 2);
        QCOMPARE(agents.at(0)["name"].toString(), QString("claude"));
        QCOMPARE(agents.at(0)["entries"].toInt(), 1);
        QCOMPARE(agents.at(1)["entries"].toInt(), 0);
        // Your own commands show it, as claude's.
        const CliRun agentsEntry = runCli(home.path(), {"show", id, "--journal", journal, "--json"}, passphrase);
        QCOMPARE(agentsEntry.exitCode, 0);
        QCOMPARE(agentsEntry.json()["entry"]["author"].toString(), QString("claude"));

        // Removing claude makes its entry yours and its key useless.
        const CliRun removed = runCli(home.path(), {"agents", "remove", "claude", "--journal", journal}, passphrase);
        QCOMPARE(removed.exitCode, 0);
        QVERIFY(removed.out.contains("Its entry is yours now."));
        QVERIFY(!QFileInfo::exists(keyFile));
        QVERIFY(QFileInfo::exists(journal + "/e/" + id + ".omj"));
        const CliRun shown = runCli(home.path(), {"show", id, "--journal", journal}, passphrase);
        QCOMPARE(shown.exitCode, 0);
        QVERIFY(shown.out.contains("origin: claude"));
        listed = runCli(home.path(), {"agents", "list", "--journal", journal, "--json"}, passphrase);
        agents = listed.json()["agents"].toArray();
        QVERIFY(agents.at(0)["removed"].toBool());
        QCOMPARE(runCli(home.path(), {"agents", "remove", "claude", "--journal", journal}, passphrase).exitCode, 1);
        // Pairing it again gives it new keys.
        QCOMPARE(runCli(home.path(), {"agents", "pair", "claude", "--journal", journal}, passphrase).exitCode, 0);
    }

    void backendSharesTheOpenEntry() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        Vault vault(dir.filePath("settings.json"), journal, Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());
        QCOMPARE(backend.pairedAgents(), QStringList());
        pairAgent(journal, *vault.key(), "claude", keys);
        // The list is read with the journal.
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_VERIFY(!backend.loading());
        QCOMPARE(backend.pairedAgents(), QStringList{"claude"});
        Inbox claude("claude", keys);
        QString error;

        // A blank page can't be shared; an entry is saved before it is.
        backend.newEntry();
        QVERIFY(!backend.shareWith("claude"));
        backend.setText("Shared thoughts");
        QVERIFY(!backend.shareWith("gemini"));
        QVERIFY(backend.shareWith("claude"));
        QCOMPARE(backend.saveState(), Backend::Saved);
        QCOMPARE(backend.currentSharedWith(), QStringList{"claude"});
        const QString id = backend.currentId();
        QCOMPARE(claude.readShared(id, &error)->value("body").toString(), QString("Shared thoughts"));

        // Saving updates claude's copy; another entry isn't shared.
        backend.setText("Shared thoughts, revised");
        QVERIFY(backend.save());
        QCOMPARE(claude.readShared(id, &error)->value("body").toString(), QString("Shared thoughts, revised"));
        backend.newEntry();
        QCOMPARE(backend.currentSharedWith(), QStringList());
        backend.setText("Private");
        QVERIFY(backend.save());
        QCOMPARE(claude.listShared(&error)->size(), 1);

        // It's remembered across a lock, and taken back on request.
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 2);
        QTRY_VERIFY(!backend.loading());
        QVERIFY(backend.openEntry(id));
        QCOMPARE(backend.currentSharedWith(), QStringList{"claude"});
        QVERIFY(backend.unshareWith("claude"));
        QCOMPARE(backend.currentSharedWith(), QStringList());
        QVERIFY(!claude.readShared(id, &error));
        QVERIFY(backend.lock());
    }

    void backendFollowsChangesMadeElsewhere() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());
        backend.newEntry();
        backend.setText("Mine");
        QVERIFY(backend.save());
        const QString id = backend.currentId();
        const QString e = vault.entriesPath();
        auto elsewhere = [&](const QString &fileId, const QString &body) {
            Entry entry(fileId, EntryStore::now(), body);
            QVERIFY(EntryStore::save(e, *vault.key(), entry));
        };

        // An entry written by the command line, or synced in, shows up.
        const QString other = EntryStore::newId();
        elsewhere(other, "From the command line");
        QTRY_VERIFY(backend.entries()->find(other));
        // Our own saves aren't news.
        backend.setText("Mine, again");
        QVERIFY(backend.save());
        QTest::qWait(500);
        QVERIFY(!backend.changedElsewhere());

        // Changed elsewhere with nothing unsaved here: it shows the change.
        elsewhere(id, "Changed on the laptop");
        QTRY_COMPARE(backend.currentText(), QString("Changed on the laptop"));

        // With edits here, nothing is saved over it until you choose.
        backend.setText("Edited here");
        elsewhere(id, "Changed on the laptop, again");
        QTRY_VERIFY(backend.changedElsewhere());
        QTest::qWait(1000);
        QVERIFY(!backend.save());
        QCOMPARE(EntryStore::loadFile(e + "/" + id + ".omj", id, *vault.key())->body,
                 QString("Changed on the laptop, again"));
        QVERIFY(backend.keepMyChanges());
        QVERIFY(!backend.changedElsewhere());
        QCOMPARE(EntryStore::loadFile(e + "/" + id + ".omj", id, *vault.key())->body, QString("Edited here"));
        backend.setText("Edited here twice");
        elsewhere(id, "Theirs");
        QTRY_VERIFY(backend.changedElsewhere());
        backend.showChangedVersion();
        QCOMPARE(backend.currentText(), QString("Theirs"));
        QCOMPARE(backend.saveState(), Backend::Saved);

        // Deleted elsewhere, it goes.
        QVERIFY(QFile::remove(e + "/" + other + ".omj"));
        QTRY_VERIFY(!backend.entries()->find(other));

        // A sync conflict's copy goes with its entry, not into the timeline.
        const int count = backend.entries()->count();
        elsewhere(id + ".sync-conflict-20261121-120000-ABCDEFG", "The other copy");
        QTRY_COMPARE(backend.currentConflict().value("text").toString(), QString("The other copy"));
        QCOMPARE(backend.entries()->count(), count);
        QVERIFY(backend.keepOwnCopy());
        QVERIFY(backend.currentConflict().isEmpty());
        QVERIFY(!QFile::exists(e + "/" + id + ".sync-conflict-20261121-120000-ABCDEFG.omj"));
        QCOMPARE(backend.currentText(), QString("Theirs"));

        // Taking the other copy saves its text, then deletes it. A copy
        // found at unlock is there too.
        elsewhere(id + ".sync-conflict-20261121-130000-ABCDEFG", "The copy to keep");
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_VERIFY(backend.entries()->find(id));
        QCOMPARE(backend.entries()->count(), count);
        QVERIFY(backend.openEntry(id));
        QCOMPARE(backend.currentConflict().value("text").toString(), QString("The copy to keep"));
        QVERIFY(backend.useConflictCopy());
        QCOMPARE(backend.currentText(), QString("The copy to keep"));
        QCOMPARE(backend.saveState(), Backend::Saved);
        QCOMPARE(EntryStore::loadFile(e + "/" + id + ".omj", id, *vault.key())->body, QString("The copy to keep"));
        QVERIFY(QDir(e).entryList({"*sync-conflict*"}).isEmpty());
        // Without its entry, a copy is an entry of its own, so nothing is hidden.
        elsewhere(EntryStore::newId() + ".sync-conflict-20261121-140000-ABCDEFG", "Orphan");
        QTRY_COMPARE(backend.entries()->count(), count + 1);
        QVERIFY(backend.lock());
    }

    void backendPairsAndRemovesAgents() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        Vault vault(dir.filePath("settings.json"), journal, Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        backend.setAgentKeyDirectory(keys);
        QSignalSpy created(&vault, &Vault::created);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());

        QVERIFY(backend.pairAgent("Claude!").isEmpty());
        QVERIFY(!backend.agentError().isEmpty());
        const QString setup = backend.pairAgent("claude");
        QVERIFY(setup.contains("claude mcp add --scope user omajournal"));
        QVERIFY(backend.agentError().isEmpty());
        QCOMPARE(backend.pairedAgents(), QStringList{"claude"});
        QVERIFY(QFile::exists(Agents::keyFilePath(keys, "claude")));
        QVERIFY(backend.pairAgent("claude").isEmpty());
        QVERIFY(backend.agentError().contains("already paired"));

        // Removing it makes its entries yours and takes back what was shared.
        Inbox claude("claude", keys);
        QString error;
        const QString written = claude.write("From Claude\nNotes.", &error)->value("id").toString();
        QTRY_VERIFY(backend.entries()->find(written));
        QVERIFY(backend.openEntry(written));
        QCOMPARE(backend.currentAuthor(), QString("claude"));
        backend.newEntry();
        backend.setText("Mine, shared");
        QVERIFY(backend.shareWith("claude"));
        const QString mine = backend.currentId();
        QVERIFY(backend.openEntry(written));
        QVERIFY(backend.removeAgent("claude"));
        QCOMPARE(backend.pairedAgents(), QStringList());
        QCOMPARE(backend.currentAuthor(), QString());
        QCOMPARE(backend.currentOrigin(), QString("claude"));
        QTRY_VERIFY(!backend.loading());
        QTRY_COMPARE(backend.entries()->find(written)->origin, QString("claude"));
        QVERIFY(!QFile::exists(Agents::keyFilePath(keys, "claude")));
        QVERIFY(!QFile::exists(Agents::sharedPath(journal, "claude") + "/" + mine + ".oms"));
        QVERIFY(!backend.removeAgent("claude"));
        // A removed name can be paired again, with new keys.
        QVERIFY(!backend.pairAgent("claude").isEmpty());
        QVERIFY(backend.lock());
    }

    void backendShowsAgentsEntriesAndTakesThemOver() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal"), keys = dir.filePath("agents");
        Vault vault(dir.filePath("settings.json"), journal, Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());
        pairAgent(journal, *vault.key(), "claude", keys);
        Inbox claude("claude", keys);
        QString error;

        // Written while the journal is open, it shows up as claude's.
        const QString id = claude.write("Claude's summary\nDone today.", &error)->value("id").toString();
        QTRY_COMPARE(backend.entries()->count(), 1);
        QCOMPARE(backend.entries()->find(id)->author, QString("claude"));
        QVERIFY(backend.openEntry(id));
        QCOMPARE(backend.currentAuthor(), QString("claude"));

        // A new revision waits for you: the timeline has it, the editor keeps
        // what's showing until you say.
        QVERIFY(claude.edit(id, "Claude's summary\nDone today, and more.", &error));
        QTRY_COMPARE(backend.newRevisionBy(), QString("claude"));
        QCOMPARE(backend.currentText(), QString("Claude's summary\nDone today."));
        QCOMPARE(backend.entries()->find(id)->body, QString("Claude's summary\nDone today, and more."));
        backend.keepRevision();
        QCOMPARE(backend.newRevisionBy(), QString());
        QCOMPARE(backend.currentText(), QString("Claude's summary\nDone today."));
        // Only a newer one asks again.
        QVERIFY(claude.edit(id, "Claude's summary\nDone today, and more.\n#work", &error));
        QTRY_COMPARE(backend.newRevisionBy(), QString("claude"));
        backend.showNewRevision();
        QCOMPARE(backend.newRevisionBy(), QString());
        QCOMPARE(backend.currentText(), QString("Claude's summary\nDone today, and more.\n#work"));
        QVERIFY(claude.edit(id, "Claude's summary\nDone today, and more.", &error));
        QTRY_COMPARE(backend.newRevisionBy(), QString("claude"));
        backend.showNewRevision();
        QCOMPARE(backend.currentText(), QString("Claude's summary\nDone today, and more."));

        backend.search()->setQuery("from:claude");
        QCOMPARE(backend.search()->count(), 1);
        QCOMPARE(backend.search()->textQuery(), QString());
        backend.search()->setQuery("from:me");
        QCOMPARE(backend.search()->count(), 0);
        backend.search()->setQuery("");

        // Editing it makes it yours, and claude loses it.
        backend.setText("Claude's summary\nDone today, and more. Mine now.");
        QTRY_COMPARE(backend.saveState(), Backend::Saved);
        QCOMPARE(backend.currentAuthor(), QString());
        QCOMPARE(backend.currentOrigin(), QString("claude"));
        QVERIFY(QFileInfo::exists(vault.entriesPath() + "/" + id + ".omj"));
        QVERIFY(!claude.read(id, &error));
        QVERIFY(error.contains("no longer yours"));
        backend.search()->setQuery("from:claude");
        QCOMPARE(backend.search()->count(), 1);
        backend.search()->setQuery("from:me");
        QCOMPARE(backend.search()->count(), 1);
        backend.search()->setQuery("");

        // What the agent deletes goes from the timeline.
        const QString other = claude.write("Second", &error)->value("id").toString();
        QTRY_COMPARE(backend.entries()->count(), 2);
        QVERIFY(claude.remove(other, &error));
        QTRY_COMPARE(backend.entries()->count(), 1);

        // A takeover cut short leaves both copies; yours is the one that loads.
        const QString third = claude.write("Third", &error)->value("id").toString();
        QTRY_COMPARE(backend.entries()->count(), 2);
        Entry copy = *backend.entries()->find(third);
        copy.author.clear();
        copy.revision = 0;
        copy.origin = "claude";
        copy.body = "Third, yours";
        QVERIFY(EntryStore::save(vault.entriesPath(), *vault.key(), copy));
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_VERIFY(!backend.loading());
        QCOMPARE(backend.entries()->count(), 2);
        QCOMPARE(backend.entries()->find(third)->body, QString("Third, yours"));
        QCOMPARE(backend.entries()->find(third)->author, QString());
        QVERIFY(backend.loadErrors().isEmpty());
    }

    // --- The vault ----------------------------------------------------------

    void vaultCreatesUnlocksAndRecovers() {
        QTemporaryDir dir;
        const QString journal = dir.filePath("journal");
        Vault vault(dir.filePath("settings.json"), journal, Crypto::KdfLimits::minimum());
        QCOMPARE(vault.path(), journal);
        QVERIFY(!vault.exists());
        QVERIFY(vault.locked());
        QCOMPARE(vault.pathProblem(), QString());

        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked), failed(&vault, &Vault::failed);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QVERIFY(vault.exists());
        QVERIFY(!vault.locked());
        const QString recovery = created.first().first().toString();
        QCOMPARE(Crypto::decodeRecoveryKey(recovery).size(), 32);
        QCOMPARE(QFileInfo(vault.keyFile()).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions());
        QCOMPARE(QFileInfo(journal).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions());

        // Something encrypted now must still open after a recovery.
        const QByteArray sealed = Crypto::encryptFile(*vault.key(), "kept");

        vault.lock();
        QVERIFY(vault.locked());
        QVERIFY(!vault.key());
        vault.unlock("wrong horse");
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY(vault.locked());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QCOMPARE(*Crypto::decryptFile(*vault.key(), sealed), QByteArray("kept"));

        vault.lock();
        vault.recover("AAAA-BBBB", "new passphrase");
        QCOMPARE(failed.size(), 2);
        vault.recover(recovery, "new passphrase");
        QTRY_COMPARE(unlocked.size(), 2);
        QCOMPARE(*Crypto::decryptFile(*vault.key(), sealed), QByteArray("kept"));

        vault.lock();
        vault.unlock("correct horse battery");
        QTRY_COMPARE(failed.size(), 3);
        vault.unlock("new passphrase");
        QTRY_COMPARE(unlocked.size(), 3);

        // Changing the passphrase needs the current one, and keeps the content.
        vault.lock();
        vault.changePassphrase("wrong", "third passphrase");
        QTRY_COMPARE(failed.size(), 4);
        vault.changePassphrase("new passphrase", "third passphrase");
        QTRY_COMPARE(unlocked.size(), 4);
        QCOMPARE(*Crypto::decryptFile(*vault.key(), sealed), QByteArray("kept"));
        vault.lock();
        vault.unlock("third passphrase");
        QTRY_COMPARE(unlocked.size(), 5);

        // The folder is remembered for the next start.
        Vault again(dir.filePath("settings.json"), dir.filePath("elsewhere"), Crypto::KdfLimits::minimum());
        QCOMPARE(again.path(), journal);
        QVERIFY(again.exists());
    }

    void vaultWontStartInAFolderWithOtherFiles() {
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("notes.txt"), "mine"));
        Vault vault(dir.filePath("settings.json"), dir.path(), Crypto::KdfLimits::minimum());
        QVERIFY(!vault.pathProblem().isEmpty());
        vault.setPath("relative/path");
        QVERIFY(!vault.pathProblem().isEmpty());
        vault.setPath(dir.filePath("notes.txt"));
        QVERIFY(!vault.pathProblem().isEmpty());
        vault.setPath(dir.filePath("fresh"));
        QCOMPARE(vault.pathProblem(), QString());
        vault.setPath("~/" + QDir::home().relativeFilePath(dir.filePath("fresh")));
        QCOMPARE(vault.path(), dir.filePath("fresh"));
    }

    void vaultShowsTheHomeFolderAsATilde() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), QDir::homePath() + "/Journal", Crypto::KdfLimits::minimum());
        QCOMPARE(vault.displayPath(), QString("~/Journal"));
        vault.setPath(QDir::homePath());
        QCOMPARE(vault.displayPath(), QString("~"));
        // A folder that only starts like the home folder keeps its name.
        vault.setPath(QDir::homePath() + "x/Journal");
        QCOMPARE(vault.displayPath(), QDir::homePath() + "x/Journal");
        vault.setPath("/srv/journal");
        QCOMPARE(vault.displayPath(), QString("/srv/journal"));
    }

    void passphraseStrengthIsAGuide() {
        QCOMPARE(Vault::passphraseStrength("short"), 0);
        QCOMPARE(Vault::passphraseStrength("eightchr"), 1);
        QCOMPARE(Vault::passphraseStrength("twelve chars"), 2);
        QCOMPARE(Vault::passphraseStrength("correct horse battery"), 3);
    }

    // --- Entries ------------------------------------------------------------

    void entriesRoundTripExactly() {
        QTemporaryDir dir;
        const Crypto::SecretKey key = Crypto::SecretKey::random();
        Entry entry{EntryStore::newId(), EntryStore::now(),
                    QString::fromUtf8("# Morning\n\nNon breaking, émojis \U0001F600\n---\nnot front matter\n"),
                    {"mood: calm"}};
        entry.tags = {"work", "ideas"};
        entry.location = {9.931233, 76.267304, 3000, true};
        QVERIFY(EntryStore::save(dir.path(), key, entry));

        QFile file(dir.filePath(entry.id + ".omj"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray onDisk = file.readAll();
        QVERIFY(!onDisk.contains("Morning"));
        QVERIFY(!onDisk.contains("created"));
        QCOMPARE(file.permissions() & (QFile::ReadGroup | QFile::ReadOther), QFileDevice::Permissions());

        const EntryStore::LoadResult loaded = EntryStore::loadAll(dir.path(), key);
        QVERIFY2(loaded.errors.isEmpty(), qPrintable(loaded.errors.join('\n')));
        QCOMPARE(loaded.entries.size(), 1);
        QCOMPARE(loaded.entries.first(), entry);
        QCOMPARE(loaded.entries.first().created.offsetFromUtc(), entry.created.offsetFromUtc());
    }

    void tagsAreFoundAndNormalized() {
        QCOMPARE(EntryStore::normalizeTag("#Work"), QString("work"));
        QCOMPARE(EntryStore::normalizeTag(QString::fromUtf8("Ünïcode_ok-2")), QString::fromUtf8("ünïcode_ok-2"));
        QCOMPARE(EntryStore::normalizeTag("two words"), QString());
        QCOMPARE(EntryStore::normalizeTag("-dash"), QString());
        QCOMPARE(EntryStore::normalizeTag(""), QString());

        const QString body = "# Heading is not a tag\n"
                             "Met #Ana about #work, then #work again. Issue #42 and a&#39; entity.\n"
                             "A link https://example.com/page#section and `#notcode`\n"
                             "```\n#notfenced\n```\n"
                             "#last";
        QCOMPARE(EntryStore::inlineTags(body), QStringList({"ana", "work", "last"}));

        Entry entry("x", EntryStore::now(), body);
        entry.tags = {"zeta", "work"};
        QCOMPARE(entry.allTags(), QStringList({"ana", "last", "work", "zeta"}));
        QVERIFY(!entry.isBlank());
        QVERIFY(Entry("y", EntryStore::now(), "").isBlank());
    }

    void unknownFrontMatterSurvives() {
        // A location line this version can't read is kept as it was.
        const auto entry = EntryStore::parse("x", "---\ncreated: 2026-11-21T09:30:00+05:30\nlocation: somewhere\n"
                                                  "tags: [\"Quoted\", plain]\n---\nbody");
        QVERIFY(entry);
        QVERIFY(!entry->location.valid);
        QCOMPARE(entry->otherFrontMatter, QStringList({"location: somewhere"}));
        QCOMPARE(entry->tags, QStringList({"quoted", "plain"}));
        QCOMPARE(entry->created.offsetFromUtc(), 19800);
    }

    void unreadableEntriesAreNamed() {
        QTemporaryDir dir;
        const Crypto::SecretKey key = Crypto::SecretKey::random();
        QVERIFY(EntryStore::save(dir.path(), key, {EntryStore::newId(), EntryStore::now(), "fine", {}}));
        QVERIFY(write(dir.filePath("broken.omj"), "OMJ1 but nothing else that makes sense here"));
        QVERIFY(EntryStore::save(dir.path(), Crypto::SecretKey::random(), {"otherkey", EntryStore::now(), "x", {}}));
        const EntryStore::LoadResult loaded = EntryStore::loadAll(dir.path(), key);
        QCOMPARE(loaded.entries.size(), 1);
        QCOMPARE(loaded.errors.size(), 2);
        QVERIFY(loaded.errors.join('\n').contains("broken.omj"));
        QVERIFY(loaded.errors.join('\n').contains("otherkey.omj"));
    }

    void timelineIsNewestFirst() {
        EntryModel model;
        const QDateTime base = EntryStore::now();
        model.setEntries({{"b", base.addDays(-1), "yesterday", {}}, {"c", base, "today", {}}});
        model.upsert({"a", base.addDays(-3), "older", {}});
        model.upsert({"d", base.addSecs(60), "newest", {}});
        QCOMPARE(model.idAt(0), QString("d"));
        QCOMPARE(model.idAt(1), QString("c"));
        QCOMPARE(model.idAt(2), QString("b"));
        QCOMPARE(model.idAt(3), QString("a"));
        model.upsert({"b", base.addDays(-1), "changed", {}});
        QCOMPARE(model.data(model.index(2), EntryModel::TitleRole).toString(), QString("changed"));
        QCOMPARE(model.data(model.index(2), EntryModel::DayRole).toString(),
                 base.addDays(-1).date().toString(Qt::ISODate));
        model.remove("c");
        QCOMPARE(model.count(), 3);
        QCOMPARE(model.indexOf("b"), 1);
    }

    void titlesAndExcerptsArePlain() {
        QCOMPARE(EntryModel::title("\n\n## **Big** day\nThen *this*"), QString("Big day"));
        QCOMPARE(EntryModel::excerpt("## Big day\n\n- one\n- two"), QString("one two"));
        QCOMPARE(EntryModel::title(""), QString());
        QCOMPARE(EntryModel::excerpt("only a title"), QString());
    }

    // --- Formatting and folding -------------------------------------------------

    void foldingIgnoresCaseAndAccents() {
        QCOMPARE(TextFold::fold(QString::fromUtf8("Café ÉCOLE ﬁn")), QString("cafe ecole fin"));
        QList<int> map;
        TextFold::fold(QString::fromUtf8("aé\U0001F600b"), &map);
        QCOMPARE(map, QList<int>({0, 1, 2, 2, 4}));
        QCOMPARE(TextFold::terms("  Page pages PAGE "), QStringList({"pages", "page"}));

        const QString text = QString::fromUtf8("Crème brûlée at the café, then crème again");
        const auto matches = TextFold::find(text, TextFold::terms("CREME cafe"));
        QCOMPARE(matches.size(), 3);
        QCOMPARE(text.mid(matches[0].start, matches[0].length), QString::fromUtf8("Crème"));
        QCOMPARE(text.mid(matches[1].start, matches[1].length), QString::fromUtf8("café"));
        QCOMPARE(text.mid(matches[2].start, matches[2].length), QString::fromUtf8("crème"));
        QVERIFY(TextFold::find(text, {}).isEmpty());
    }

    void markdownIsStyledWithoutChangingTheText() {
        QTextDocument document;
        const QString text = "# Big day\n"
                             "Some **bold**, *italic*, ~~gone~~ and `co*de*` here\n"
                             "- [x] done\n"
                             "> said\n"
                             "```\n"
                             "# not a heading\n"
                             "```\n"
                             "[site](https://example.com) and https://example.org";
        document.setPlainText(text);
        MarkdownHighlighter highlighter;
        highlighter.setBaseSize(16);
        highlighter.setMuted(QColor("#777777"));
        highlighter.setAccent(QColor("#ffd60a"));
        highlighter.setDocument(&document);
        // A new document is styled on the next pass of the event loop.
        highlighter.rehighlight();
        QCOMPARE(document.toPlainText(), text);

        // The heading is large and bold, its mark dimmed.
        QCOMPARE(formatAt(document, 0, 4).fontWeight(), int(QFont::Bold));
        QCOMPARE(formatAt(document, 0, 4).property(QTextFormat::FontPixelSize).toInt(), 26);
        QCOMPARE(formatAt(document, 0, 0).foreground().color(), QColor("#777777"));

        const QString line = text.section('\n', 1, 1);
        QCOMPARE(formatAt(document, 1, int(line.indexOf("bold"))).fontWeight(), int(QFont::Bold));
        QCOMPARE(formatAt(document, 1, int(line.indexOf("**"))).foreground().color(), QColor("#777777"));
        QVERIFY(formatAt(document, 1, int(line.indexOf("italic"))).fontItalic());
        QVERIFY(formatAt(document, 1, int(line.indexOf("gone"))).fontStrikeOut());
        QVERIFY(formatAt(document, 1, int(line.indexOf("co*"))).fontFixedPitch());
        // Inside code, a star is a star.
        QVERIFY(!formatAt(document, 1, int(line.indexOf("de*"))).fontItalic());
        QVERIFY(formatAt(document, 2, 7).fontStrikeOut());
        QVERIFY(formatAt(document, 3, 3).fontItalic());

        // A fence's lines are code, not Markdown.
        QVERIFY(formatAt(document, 5, 3).fontFixedPitch());
        QVERIFY(formatAt(document, 5, 3).fontWeight() != int(QFont::Bold));
        QCOMPARE(document.findBlockByNumber(5).userState(), int(MarkdownHighlighter::InFence));
        QCOMPARE(document.findBlockByNumber(7).userState(), int(MarkdownHighlighter::Normal));
        QVERIFY(formatAt(document, 7, 1).fontUnderline());
        QVERIFY(formatAt(document, 7, int(text.section('\n', 7, 7).indexOf("example.org"))).fontUnderline());

        // Search terms are marked wherever they are.
        highlighter.setMatchBackground(QColor("#00ff00"));
        highlighter.setSearch("BIG");
        QCOMPARE(formatAt(document, 0, 2).background().color(), QColor("#00ff00"));
        QCOMPARE(formatAt(document, 0, 2).fontWeight(), int(QFont::Bold));
        highlighter.setSearch("");
        QVERIFY(formatAt(document, 0, 2).background().style() == Qt::NoBrush);
    }

    void searchNarrowsTheTimeline() {
        EntryModel entries;
        const QDateTime now = EntryStore::now();
        entries.setEntries({{"a", now, QString::fromUtf8("# Café day\nCoffee with Ana at the café"), {}},
                            {"b", now.addDays(-1), "Rain\nA long walk in the rain", {}},
                            {"c", now.addDays(-2), "<script>\nCafe <b>not</b> html", {}}});
        SearchModel search;
        search.setSourceModel(&entries);
        QCOMPARE(search.count(), 3);
        QVERIFY(!search.active());

        // Case and accents don't matter; every word must be there.
        search.setQuery("CAFE");
        QVERIFY(search.active());
        QCOMPARE(search.count(), 2);
        QCOMPARE(search.idAt(0), QString("a"));
        QCOMPARE(search.idAt(1), QString("c"));
        QCOMPARE(search.indexOf("c"), 1);
        QCOMPARE(search.indexOf("b"), -1);
        search.setQuery("cafe ana");
        QCOMPARE(search.count(), 1);

        // Snippets mark the matches, and the entry's own text stays text.
        search.setQuery("cafe");
        const QString snippet = search.index(1, 0).data(EntryModel::SnippetRole).toString();
        QVERIFY2(snippet.startsWith("<b>Cafe</b> &lt;b&gt;not"), qPrintable(snippet));
        // Not the title again, which is shown above the snippet.
        QCOMPARE(search.index(0, 0).data(EntryModel::SnippetRole).toString(),
                 QString::fromUtf8("Coffee with Ana at the <b>café</b>"));
        // Unless only the title matched.
        search.setQuery("day");
        QCOMPARE(search.index(0, 0).data(EntryModel::SnippetRole).toString(),
                 QString::fromUtf8("Café <b>day</b> Coffee with Ana at the café"));
        search.setQuery("cafe");

        // An edit that matches joins the results, and one that doesn't leaves.
        entries.upsert({"b", now.addDays(-1), "Rain\nA long walk to the cafe", {}});
        QCOMPARE(search.count(), 3);
        entries.upsert({"a", now, "Tea instead", {}});
        QCOMPARE(search.count(), 2);

        search.setQuery("   ");
        QVERIFY(!search.active());
        QCOMPARE(search.count(), 3);
        QCOMPARE(search.index(0, 0).data(EntryModel::SnippetRole).toString(), QString());
    }

    // --- The backend ----------------------------------------------------------

    void backendSavesEncryptedAndForgetsOnLock() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());

        backend.newEntry();
        QCOMPARE(backend.entries()->count(), 1);
        const QString first = backend.currentId();
        // An empty new entry is a fresh page already, and is never written.
        backend.newEntry();
        QCOMPARE(backend.currentId(), first);
        QVERIFY(QDir(vault.entriesPath()).isEmpty());

        backend.setText("Dear diary\nsecret plans");
        QCOMPARE(backend.saveState(), Backend::Unsaved);
        QTRY_COMPARE(backend.saveState(), Backend::Saved);
        QVERIFY(QFileInfo::exists(vault.entriesPath() + "/" + first + ".omj"));

        // Typing back to the saved text is clean again without a save.
        backend.setText("Dear diary\nsecret plans!");
        QCOMPARE(backend.saveState(), Backend::Unsaved);
        backend.setText("Dear diary\nsecret plans");
        QCOMPARE(backend.saveState(), Backend::Saved);

        // Leaving an empty new entry drops it.
        backend.newEntry();
        QCOMPARE(backend.entries()->count(), 2);
        QVERIFY(backend.openEntry(first));
        QCOMPARE(backend.entries()->count(), 1);
        QCOMPARE(backend.currentText(), QString("Dear diary\nsecret plans"));

        backend.setText("Dear diary\nsecret plans, revised");
        QVERIFY(backend.lock());
        QVERIFY(vault.locked());
        QCOMPARE(backend.entries()->count(), 0);
        QCOMPARE(backend.currentId(), QString());

        QSignalSpy unlocked(&vault, &Vault::unlocked);
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_COMPARE(backend.entries()->count(), 1);
        QCOMPARE(backend.currentId(), first);
        QCOMPARE(backend.currentText(), QString("Dear diary\nsecret plans, revised"));
    }

    void calendarKnowsWhichDaysHaveEntries() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        const QDateTime now = EntryStore::now();
        const QString today = now.date().toString(Qt::ISODate);
        const QString yesterday = now.addDays(-1).date().toString(Qt::ISODate);
        QVERIFY(EntryStore::save(vault.entriesPath(), *vault.key(), {"aa", now.addDays(-1).addSecs(-60), "early", {}}));
        QVERIFY(EntryStore::save(vault.entriesPath(), *vault.key(), {"bb", now.addDays(-1), "late", {}}));
        QVERIFY(EntryStore::save(vault.entriesPath(), *vault.key(), {"cc", now, "today", {}}));
        vault.lock();
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_COMPARE(backend.entries()->count(), 3);

        QSignalSpy daysChanged(&backend, &Backend::entryDaysChanged);
        QCOMPARE(backend.entryDays().value(yesterday).toInt(), 2);
        QCOMPARE(backend.entryDays().value(today).toInt(), 1);
        QCOMPARE(backend.currentDay(), today);

        // A day opens at its newest entry.
        QVERIFY(backend.openDay(yesterday));
        QCOMPARE(backend.currentId(), QString("bb"));
        QCOMPARE(backend.currentDay(), yesterday);
        QVERIFY(!backend.openDay(now.addDays(-30).date().toString(Qt::ISODate)));
        QCOMPARE(backend.currentId(), QString("bb"));

        // Typing changes no days; a new entry does.
        backend.setText("late, revised");
        QCOMPARE(daysChanged.size(), 0);
        backend.newEntry();
        QCOMPARE(backend.entryDays().value(today).toInt(), 2);
        QCOMPARE(daysChanged.size(), 1);
        QVERIFY(backend.lock());
    }

    void newEntryOnAnotherDay() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        const QDate past = EntryStore::now().date().addDays(-40);
        const QDate future = EntryStore::now().date().addDays(40);

        QVERIFY(!backend.newEntryOn("not a day"));
        QVERIFY(backend.newEntryOn(past.toString(Qt::ISODate)));
        QCOMPARE(backend.currentDay(), past.toString(Qt::ISODate));
        backend.setText("looking back");
        QTRY_COMPARE(backend.saveState(), Backend::Saved);
        QVERIFY(backend.newEntryOn(future.toString(Qt::ISODate)));
        QCOMPARE(backend.currentDay(), future.toString(Qt::ISODate));
        backend.setText("looking ahead");
        QCOMPARE(backend.entryDays().value(past.toString(Qt::ISODate)).toInt(), 1);
        QCOMPARE(backend.entryDays().value(future.toString(Qt::ISODate)).toInt(), 1);
        QVERIFY(backend.lock());
    }

    void tagsLocationAndDateAreSavedWithTheEntry() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        FakeLocation location;
        Backend backend(&vault, &location);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());

        backend.newEntry();
        const QString first = backend.currentId();
        // A tag alone is something to keep, so the entry is no longer blank.
        QVERIFY(backend.addTag("#Work"));
        QVERIFY(!backend.addTag("two words"));
        QCOMPARE(backend.currentTags(), QStringList({"work"}));
        QCOMPARE(backend.saveState(), Backend::Unsaved);
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        backend.setText("Notes on #idea and #work");
        QCOMPARE(backend.currentInlineTags(), QStringList({"idea", "work"}));
        QCOMPARE(backend.tagCounts().first().toMap().value("tag").toString(), QString("idea"));
        QCOMPARE(backend.tagCounts().size(), 2);

        // The location arrives later, for the entry it was asked for.
        backend.locate();
        QVERIFY(backend.locating());
        QCOMPARE(location.requests, 1);
        emit location.located(9.931233, 76.267304, 120);
        QVERIFY(!backend.locating());
        QCOMPARE(backend.currentLocation().value("latitude").toDouble(), 9.931233);

        // A day and time of its own, in the offset it was written with.
        const int offset = backend.currentCreated().offsetFromUtc();
        const QString yesterday = backend.currentCreated().date().addDays(-1).toString(Qt::ISODate);
        QVERIFY(!backend.setCreated("2026-02-30", "07:05"));
        QVERIFY(!backend.setCreated(yesterday, "25:00"));
        QVERIFY(backend.setCreated(yesterday, "7:05"));
        QCOMPARE(backend.currentDay(), yesterday);
        QCOMPARE(backend.currentTime(), QString("07:05"));
        QCOMPARE(backend.currentCreated().offsetFromUtc(), offset);
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // A second entry, today, now sorts above the first.
        backend.newEntry();
        backend.setText("Today");
        QCOMPARE(backend.entries()->idAt(1), first);
        QCOMPARE(backend.entryDays().value(yesterday).toInt(), 1);

        // An answer for an entry that's no longer open is dropped.
        backend.locate();
        QVERIFY(backend.openEntry(first));
        emit location.located(1, 2, 3);
        QCOMPARE(backend.currentLocation().value("latitude").toDouble(), 9.931233);
        backend.locate();
        emit location.failed("No location here.");
        QCOMPARE(backend.locationError(), QString("No location here."));

        // A tag narrows the timeline.
        backend.search()->setTag("idea");
        QCOMPARE(backend.search()->count(), 1);
        QVERIFY(backend.search()->active());
        backend.search()->setTag("");

        backend.removeTag("work");
        QCOMPARE(backend.currentTags(), QStringList());
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_COMPARE(backend.entries()->count(), 2);
        QVERIFY(backend.openEntry(first));
        QCOMPARE(backend.currentTags(), QStringList());
        QCOMPARE(backend.currentInlineTags(), QStringList({"idea", "work"}));
        QCOMPARE(backend.currentLocation().value("longitude").toDouble(), 76.267304);
        QCOMPARE(backend.currentTime(), QString("07:05"));
        QCOMPARE(backend.currentDay(), yesterday);
        QVERIFY(backend.lock());
    }

    void backendKeepsTheEntryWhenASaveFails() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());

        backend.newEntry();
        QVERIFY(QFile::setPermissions(vault.entriesPath(), QFile::ReadOwner | QFile::ExeOwner));
        backend.setText("can't be written");
        QVERIFY(!backend.save());
        QCOMPARE(backend.saveState(), Backend::Failed);
        QVERIFY(!backend.lock());
        QVERIFY(!vault.locked());
        QCOMPARE(backend.currentText(), QString("can't be written"));
        QVERIFY(QFile::setPermissions(vault.entriesPath(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(backend.lock());
    }

    void backendLocksByItselfKeepingWhatItCouldntSave() {
        QTemporaryDir dir;
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        Backend backend(&vault);
        QSignalSpy created(&vault, &Vault::created), unlocked(&vault, &Vault::unlocked);
        vault.create("correct horse battery");
        QTRY_COMPARE(created.size(), 1);
        QTRY_VERIFY(!backend.loading());

        // A lock with nothing unsaved keeps nothing.
        backend.newEntry();
        backend.setText("saved before");
        backend.lockKeepingUnsaved();
        QVERIFY(vault.locked());
        QVERIFY(!backend.savePending());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 1);
        QTRY_COMPARE(backend.entries()->count(), 1);
        QCOMPARE(backend.currentText(), QString("saved before"));

        // The screen locks while a save fails: the journal locks anyway, and
        // the edits wait in memory, out of the timeline.
        QVERIFY(QFile::setPermissions(vault.entriesPath(), QFile::ReadOwner | QFile::ExeOwner));
        backend.setText("saved before, and after");
        QVERIFY(!backend.save());
        QSignalSpy pending(&backend, &Backend::savePendingChanged);
        backend.lockKeepingUnsaved();
        QVERIFY(vault.locked());
        QVERIFY(backend.savePending());
        QCOMPARE(pending.size(), 1);
        QCOMPARE(backend.currentText(), QString());
        QCOMPARE(backend.entries()->count(), 0);

        // Once unlocked it's open again and saved.
        QVERIFY(QFile::setPermissions(vault.entriesPath(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 2);
        QTRY_VERIFY(!backend.savePending());
        QCOMPARE(backend.currentText(), QString("saved before, and after"));
        QCOMPARE(backend.saveState(), Backend::Saved);
        QCOMPARE(backend.entries()->count(), 1);
        QVERIFY(backend.lock());
        vault.unlock("correct horse battery");
        QTRY_COMPARE(unlocked.size(), 3);
        QTRY_COMPARE(backend.currentText(), QString("saved before, and after"));
        QVERIFY(backend.lock());
    }

    // --- Locking by itself ----------------------------------------------------

    void lockerSeesHyprlandsSessionLock() {
        QTemporaryDir hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"),
                      R"([{"name":"eDP-1","solitaryBlockedBy":["CANDIDATE"]}])"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        Locker locker(nullptr, command, events.fullServerName(), false);
        QSignalSpy requested(&locker, &Locker::lockRequested);
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();

        // Locked, but nothing is open to lock: Hyprland isn't asked.
        hyprland->write("activewindow>>,\n");
        hyprland->flush();
        QTest::qWait(200);
        QCOMPARE(lines(hypr.filePath("calls")), 0);

        locker.setArmed(true);
        // Another window taking focus isn't a lock.
        hyprland->write("activewindow>>kitty,~\n");
        hyprland->flush();
        QTest::qWait(200);
        QCOMPARE(lines(hypr.filePath("calls")), 0);
        // Nothing focused is asked about; a desktop with no windows isn't locked.
        hyprland->write("activewindow>>,\n");
        hyprland->flush();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 1);
        QTest::qWait(200);
        QCOMPARE(requested.size(), 0);
        // A session lock is.
        QVERIFY(write(hypr.filePath("response.json"),
                      R"([{"name":"eDP-1","solitaryBlockedBy":["LOCK"]},{"name":"DP-1"}])"));
        hyprland->write("activewindow>>,\n");
        hyprland->flush();
        QTRY_COMPARE(requested.size(), 1);
        QCOMPARE(requested.first().first().value<Locker::Reason>(), Locker::ScreenLocked);
    }

    void lockerLocksAfterIdling() {
        // Neither Hyprland nor logind: only the timer.
        QTemporaryDir dir;
        Locker locker(nullptr, dir.filePath("no-hyprctl"), dir.filePath("no.sock"), false);
        QSignalSpy requested(&locker, &Locker::lockRequested);
        QWindow window;
        locker.setIdleTimeout(300);
        QTest::qWait(450);
        QCOMPARE(requested.size(), 0);

        locker.setArmed(true);
        // Input keeps it open.
        for (int i = 0; i < 5; ++i) {
            QTest::qWait(120);
            QKeyEvent press(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, "a");
            QCoreApplication::sendEvent(&window, &press);
        }
        QCOMPARE(requested.size(), 0);
        QTRY_COMPARE(requested.size(), 1);
        QCOMPARE(requested.first().first().value<Locker::Reason>(), Locker::Idle);
        // Once, until it's armed again.
        QTest::qWait(450);
        QCOMPARE(requested.size(), 1);
        // Never: no timer at all.
        locker.setIdleTimeout(0);
        locker.setArmed(true);
        QTest::qWait(450);
        QCOMPARE(requested.size(), 1);
    }

    void clipboardCopiesAreMarkedAndClearedOnLock() {
        QClipboard *clipboard = QGuiApplication::clipboard();
        ClipboardGuard guard;
        clipboard->setText("a line from the journal");
        if (!clipboard->ownsClipboard())
            QSKIP("This platform doesn't tell who owns the clipboard.");
        QVERIFY(clipboard->mimeData()->hasFormat(ClipboardGuard::hintFormat));
        QCOMPARE(clipboard->mimeData()->data(ClipboardGuard::hintFormat), QByteArray("secret"));
        QCOMPARE(clipboard->text(), QString("a line from the journal"));
        guard.clearOwned();
        QCOMPARE(clipboard->text(), QString());
    }

    // --- The command line -----------------------------------------------------

    void cliPrintsUsage() {
        QTemporaryDir home;
        const CliRun bare = runCli(home.path(), {});
        QCOMPARE(bare.exitCode, 0);
        QVERIFY(bare.out.contains("open "));
        QVERIFY(bare.out.contains("passwd"));
        const CliRun unknown = runCli(home.path(), {"frobnicate"});
        QCOMPARE(unknown.exitCode, 1);
        QVERIFY(unknown.err.contains("no command frobnicate"));
        const CliRun missing = runCli(home.path(), {"list", "--journal", home.filePath("none")}, "whatever\n");
        QCOMPARE(missing.exitCode, 1);
        QVERIFY(missing.err.contains("No journal in"));
    }

    void cliWritesListsSearchesAndShows() {
        QTemporaryDir home;
        const QString journal = home.filePath("journal");
        QVERIFY(makeJournal(journal, "correct horse battery"));
        const QStringList at{"--journal", journal};
        const QByteArray pass = "correct horse battery\n";

        CliRun run = runCli(home.path(),
                            QStringList{"new", "--json", "--text", "# Morning\n\nCoffee at the café & a <walk>.",
                                        "--tag", "Walks", "--date", "2026-03-04", "--time", "07:30"} + at,
                            pass);
        QVERIFY2(run.exitCode == 0, run.err.constData());
        const QJsonObject first = run.json()["entry"].toObject();
        const QString firstId = first["id"].toString();
        QCOMPARE(firstId.size(), 32);
        QVERIFY(first["created"].toString().startsWith("2026-03-04T07:30:00"));
        QCOMPARE(first["tags"].toArray(), QJsonArray{"walks"});

        run = runCli(home.path(), QStringList{"new"} + at, pass, "Second entry about #work\n");
        QVERIFY2(run.exitCode == 0, run.err.constData());
        const QString secondId = QString::fromUtf8(run.out).trimmed();
        QCOMPARE(secondId.size(), 32);

        // Nothing to write, a bad tag and a wrong passphrase all fail.
        QCOMPARE(runCli(home.path(), QStringList{"new", "--text", ""} + at, pass).exitCode, 1);
        QCOMPARE(runCli(home.path(), QStringList{"new", "--text", "x", "--tag", "no spaces"} + at, pass).exitCode, 1);
        run = runCli(home.path(), QStringList{"list"} + at, "wrong horse battery\n");
        QCOMPARE(run.exitCode, 1);
        QVERIFY(run.err.contains("That passphrase doesn't open this journal."));

        run = runCli(home.path(), QStringList{"list", "--json"} + at, pass);
        QCOMPARE(run.exitCode, 0);
        QJsonArray entries = run.json()["entries"].toArray();
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries[0].toObject()["id"].toString(), secondId);
        QCOMPARE(entries[1].toObject()["title"].toString(), QString("Morning"));
        run = runCli(home.path(), QStringList{"list", "--json", "--month", "2026-03"} + at, pass);
        QCOMPARE(run.json()["entries"].toArray().size(), 1);
        run = runCli(home.path(), QStringList{"list", "--json", "--tag", "#Work"} + at, pass);
        entries = run.json()["entries"].toArray();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries[0].toObject()["id"].toString(), secondId);
        run = runCli(home.path(), QStringList{"list"} + at, pass);
        QVERIFY(run.out.contains(firstId.left(8).toUtf8() + "  2026-03-04 07:30  Morning  #walks"));

        // Search ignores case and accents, and its snippet is plain text.
        run = runCli(home.path(), QStringList{"search", "--json", "CAFE", "walk"} + at, pass);
        QCOMPARE(run.exitCode, 0);
        entries = run.json()["entries"].toArray();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries[0].toObject()["snippet"].toString(), QString("Coffee at the café & a <walk>."));
        run = runCli(home.path(), QStringList{"search", "--json", "coffee", "--tag", "work"} + at, pass);
        QCOMPARE(run.json()["entries"].toArray().size(), 0);
        QCOMPARE(runCli(home.path(), QStringList{"search"} + at, pass).exitCode, 1);

        // An id's start is enough.
        run = runCli(home.path(), QStringList{"show", firstId.left(6)} + at, pass);
        QVERIFY2(run.exitCode == 0, run.err.constData());
        QVERIFY(run.out.startsWith("---\ncreated: 2026-03-04T07:30:00"));
        QVERIFY(run.out.contains("tags: [walks]\n"));
        QVERIFY(run.out.contains("Coffee at the café & a <walk>."));
        run = runCli(home.path(), QStringList{"show", "--json", secondId} + at, pass);
        QCOMPARE(run.json()["entry"].toObject()["body"].toString(), QString("Second entry about #work\n"));
        QVERIFY(run.json()["entry"].toObject()["location"].isNull());
        run = runCli(home.path(), QStringList{"show", "zzzz"} + at, pass);
        QCOMPARE(run.exitCode, 1);
        QVERIFY(run.err.contains("No entry has the id zzzz."));
    }

    void cliExportsAndImports() {
        QTemporaryDir home;
        const QString journal = home.filePath("journal");
        QVERIFY(makeJournal(journal, "correct horse battery"));
        const QStringList at{"--journal", journal};
        const QByteArray pass = "correct horse battery\n";
        QCOMPARE(runCli(home.path(),
                        QStringList{"new", "--text", "Day one", "--tag", "trip", "--date", "2026-05-01", "--time",
                                    "09:15"} + at,
                        pass).exitCode,
                 0);
        QCOMPARE(runCli(home.path(), QStringList{"new", "--text", "Day two"} + at, pass).exitCode, 0);

        const QString out = home.filePath("out");
        QCOMPARE(runCli(home.path(), QStringList{"export", out} + at, pass).exitCode, 1);
        CliRun run = runCli(home.path(), QStringList{"export", "--decrypt", "--json", out} + at, pass);
        QVERIFY2(run.exitCode == 0, run.err.constData());
        QVERIFY(run.err.contains("Warning"));
        const QJsonArray files = run.json()["files"].toArray();
        QCOMPARE(files.size(), 2);
        const QString name = files[1].toObject()["file"].toString();
        QVERIFY2(QRegularExpression("^2026-05-01-0915-[0-9a-f]{8}\\.md$").match(name).hasMatch(), qPrintable(name));
        struct stat info;
        QCOMPARE(stat(QFile::encodeName(out + "/" + name).constData(), &info), 0);
        QCOMPARE(info.st_mode & 0777, mode_t(0600));
        QCOMPARE(stat(QFile::encodeName(out).constData(), &info), 0);
        QCOMPARE(info.st_mode & 0777, mode_t(0700));
        // A folder that already holds files is never written into.
        QCOMPARE(runCli(home.path(), QStringList{"export", "--decrypt", out} + at, pass).exitCode, 1);

        // A plain file without front matter is dated by when it last changed.
        QVERIFY(write(out + "/notes.md", "Plain notes\n"));
        const QDateTime changed(QDate(2025, 12, 24), QTime(18, 0));
        QFile notes(out + "/notes.md");
        QVERIFY(notes.open(QIODevice::ReadWrite));
        QVERIFY(notes.setFileTime(changed, QFileDevice::FileModificationTime));
        notes.close();

        const QString other = home.filePath("other");
        QVERIFY(makeJournal(other, "another passphrase"));
        run = runCli(home.path(), {"import", "--json", out, "--journal", other}, "another passphrase\n");
        QVERIFY2(run.exitCode == 0, run.err.constData());
        QCOMPARE(run.json()["entries"].toArray().size(), 3);
        run = runCli(home.path(), {"list", "--json", "--journal", other}, "another passphrase\n");
        const QJsonArray entries = run.json()["entries"].toArray();
        QCOMPARE(entries.size(), 3);
        QCOMPARE(entries[1].toObject()["title"].toString(), QString("Day one"));
        QVERIFY(entries[1].toObject()["created"].toString().startsWith("2026-05-01T09:15:00"));
        QCOMPARE(entries[1].toObject()["tags"].toArray(), QJsonArray{"trip"});
        QCOMPARE(entries[2].toObject()["title"].toString(), QString("Plain notes"));
        QCOMPARE(QDateTime::fromString(entries[2].toObject()["created"].toString(), Qt::ISODate), changed);

        // A file that can't be read stops the import before anything is saved.
        QVERIFY(write(out + "/zz-broken.md", "---\nno end to the front matter\n"));
        run = runCli(home.path(), {"import", out, "--journal", other}, "another passphrase\n");
        QCOMPARE(run.exitCode, 1);
        QVERIFY(run.err.contains("zz-broken.md"));
        QCOMPARE(QDir(other + "/e").entryList(QDir::Files).size(), 3);
    }

    // While omajournal waits for a passphrase, another process running as the
    // same user can't read its memory or environment through /proc.
    void binaryHidesItsMemory() {
        QTemporaryDir home;
        const QString journal = home.filePath("journal");
        QVERIFY(makeJournal(journal, "correct horse battery"));
        int fds[2] = {-1, -1};
        QVERIFY(pipe2(fds, O_CLOEXEC) == 0);
        QProcess process;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert("HOME", home.path());
        process.setProcessEnvironment(environment);
        const int readEnd = fds[0];
        process.setChildProcessModifier([readEnd] { dup2(readEnd, 3); });
        process.start(OMAJOURNAL_BINARY, {"list", "--journal", journal, "--passphrase-fd", "3"});
        close(readEnd);
        QVERIFY(process.waitForStarted());

        // The passphrase hasn't arrived, so by now it is blocked reading fd 3,
        // well after main() began.
        const QString proc = QString("/proc/%1/").arg(process.processId());
        QTest::qWait(500);
        QCOMPARE(process.state(), QProcess::Running);
        for (const char *name : {"mem", "environ"}) {
            QFile file(proc + name);
            QVERIFY2(!file.open(QIODevice::ReadOnly) || file.read(1).isEmpty(), name);
        }

        QVERIFY(::write(fds[1], "correct horse battery\n", 22) == 22);
        close(fds[1]);
        QVERIFY(process.waitForFinished(30000));
        QCOMPARE(process.exitCode(), 0);
    }

    void cliChangesThePassphrase() {
        QTemporaryDir home;
        const QString journal = home.filePath("journal");
        QVERIFY(makeJournal(journal, "correct horse battery"));
        const QStringList at{"--journal", journal};
        QCOMPARE(runCli(home.path(), QStringList{"new", "--text", "Kept"} + at, "correct horse battery\n").exitCode, 0);

        CliRun run = runCli(home.path(), QStringList{"passwd"} + at, "correct horse battery\nshort\n");
        QCOMPARE(run.exitCode, 1);
        QVERIFY(run.err.contains("at least 8 characters"));
        run = runCli(home.path(), QStringList{"passwd"} + at, "wrong horse battery\nnew stapler pony\n");
        QCOMPARE(run.exitCode, 1);
        run = runCli(home.path(), QStringList{"passwd"} + at, "correct horse battery\n");
        QCOMPARE(run.exitCode, 1);
        run = runCli(home.path(), QStringList{"passwd"} + at, "correct horse battery\nnew stapler pony\n");
        QVERIFY2(run.exitCode == 0, run.err.constData());

        QCOMPARE(runCli(home.path(), QStringList{"list"} + at, "correct horse battery\n").exitCode, 1);
        run = runCli(home.path(), QStringList{"list", "--json"} + at, "new stapler pony\n");
        QCOMPARE(run.exitCode, 0);
        QCOMPARE(run.json()["entries"].toArray().size(), 1);
        // The journal keeps its cheap limits, so the key file says the same.
        QFile key(journal + "/journal.key");
        QVERIFY(key.open(QIODevice::ReadOnly));
        const QJsonObject kdf = QJsonDocument::fromJson(key.readAll()).object()["kdf"].toObject();
        QCOMPARE(qulonglong(kdf["opslimit"].toDouble()), qulonglong(Crypto::KdfLimits::minimum().ops));
    }

    void preferencesKeepTheFontBesideTheJournal() {
        QTemporaryDir dir;
        const QString settings = dir.filePath("settings.json");
        QVERIFY(write(settings, "{\"journal\": \"/somewhere/Journal\"}"));
        {
            Preferences preferences(settings);
            QCOMPARE(preferences.fontFamily(), QString());
            QCOMPARE(preferences.fontSize(), Preferences::defaultSize);
            QVERIFY(preferences.fontInstalled());
            QSignalSpy changed(&preferences, &Preferences::fontChanged);
            // A font being tried shows, but isn't kept.
            preferences.previewFont("monospace");
            QCOMPARE(preferences.editorFamily(), QString("monospace"));
            QCOMPARE(preferences.fontFamily(), QString());
            preferences.endPreview();
            QCOMPARE(preferences.editorFamily(), QString());
            QCOMPARE(changed.size(), 2);
            changed.clear();
            preferences.setFontFamily("serif");
            preferences.setFontSize(99);
            QCOMPARE(preferences.fontSize(), Preferences::maximumSize);
            preferences.setFontSize(Preferences::maximumSize);
            QCOMPARE(changed.size(), 2);
            QVERIFY(preferences.fontInstalled());
            // The short list: the desktop's font first, serif and monospace
            // always, and a font chosen outside it added at the end.
            auto families = [&] {
                QStringList list;
                for (const QVariant &choice : preferences.fontChoices())
                    list << choice.toMap().value("family").toString();
                return list;
            };
            QCOMPARE(families().first(), QString());
            QVERIFY(families().contains("serif") && families().contains("monospace"));
            QVERIFY(families().size() <= 6);
            preferences.setFontFamily("No Such Font Anywhere");
            QVERIFY(!preferences.fontInstalled());
            QCOMPARE(families().last(), QString("No Such Font Anywhere"));
            QVERIFY(preferences.saveError().isEmpty());
        }
        Preferences again(settings);
        QCOMPARE(again.fontFamily(), QString("No Such Font Anywhere"));
        QCOMPARE(again.fontSize(), Preferences::maximumSize);
        // The vault's key is left as it was, and the vault keeps the font's.
        QCOMPARE(Vault(settings).path(), QString("/somewhere/Journal"));
        again.setFontFamily("");
        again.resetFontSize();
        const QJsonObject saved = QJsonDocument::fromJson([&] {
            QFile file(settings);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        }()).object();
        QCOMPARE(saved, QJsonObject({{"journal", "/somewhere/Journal"}}));
    }

    void preferencesKeepTheLockTime() {
        QTemporaryDir dir;
        const QString settings = dir.filePath("settings.json");
        {
            Preferences preferences(settings);
            QCOMPARE(preferences.lockAfter(), Preferences::defaultLockAfter);
            QSignalSpy changed(&preferences, &Preferences::lockAfterChanged);
            preferences.lockSooner();
            QCOMPARE(preferences.lockAfter(), 2);
            preferences.lockSooner();
            preferences.lockSooner();
            QCOMPARE(preferences.lockAfter(), 1);
            QCOMPARE(changed.size(), 2);
            // Only the steps on offer.
            preferences.setLockAfter(7);
            QCOMPARE(preferences.lockAfter(), 1);
            preferences.setLockAfter(60);
            preferences.lockLater();
            QCOMPARE(preferences.lockAfter(), 0);
            preferences.lockLater();
            QCOMPARE(preferences.lockAfter(), 0);
        }
        QCOMPARE(Preferences(settings).lockAfter(), 0);
        QVERIFY(write(settings, "{\"lockAfter\": 7}"));
        QCOMPARE(Preferences(settings).lockAfter(), Preferences::defaultLockAfter);
    }

    void themeKeepsSecondaryTextReadable() {
        auto contrast = [](const QColor &a, const QColor &b) {
            auto lum = [](const QColor &c) {
                auto f = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
                return .2126 * f(c.redF()) + .7152 * f(c.greenF()) + .0722 * f(c.blueF());
            };
            const double x = lum(a), y = lum(b);
            return (std::max(x, y) + .05) / (std::min(x, y) + .05);
        };
        // Solitude's muted color is for marks; too dim to read text in.
        QTemporaryDir dim;
        QVERIFY(QDir(dim.path()).mkpath("theme"));
        QVERIFY(write(dim.path() + "/theme/colors.toml", "background = \"#101315\"\nforeground = \"#cacccc\"\n"
                                                         "selection = \"#343d41\"\nmuted = \"#4b4e55\"\n"));
        Theme solitude(dim.path());
        QVERIFY(contrast(solitude.secondaryText(), solitude.background()) >= 4.5);
        QVERIFY(contrast(solitude.secondaryText(), QColor("#343d41")) >= 4.5);
        QVERIFY(solitude.secondaryText() != solitude.foreground());
        // A muted color that already reads is used as it is.
        QTemporaryDir fine;
        QVERIFY(QDir(fine.path()).mkpath("theme"));
        QVERIFY(write(fine.path() + "/theme/colors.toml", "background = \"#000000\"\nforeground = \"#ffffff\"\n"
                                                          "selection = \"#202020\"\nmuted = \"#999999\"\n"));
        Theme readable(fine.path());
        QCOMPARE(readable.secondaryText(), QColor("#999999"));
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowSetsUpWritesLocksAndUnlocks() {
        // A temp language, theme and journal, so the test never touches the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        Vault vault(dir.filePath("settings.json"), dir.filePath("journal"), Crypto::KdfLimits::minimum());
        FakeLocation location;
        Backend backend(&vault, &location);
        // Never the real ~/.config/omajournal/agents.
        backend.setAgentKeyDirectory(dir.filePath("agents"));
        Preferences preferences(dir.filePath("settings.json"));

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("vault", &vault);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("preferences", &preferences);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto item = [&](const char *name) { return window->findChild<QQuickItem *>(name); };
        auto click = [&](QQuickItem *target) {
            QVERIFY(target);
            // Items just shown are laid out on the next polish; until then
            // their position is stale.
            const auto centre = [&] { return target->mapToScene(QPointF(target->width() / 2, target->height() / 2)); };
            QVERIFY2(QTest::qWaitFor([&] {
                         return target->isVisible() && QRectF(0, 0, window->width(), window->height()).contains(centre());
                     }),
                     qPrintable(target->objectName() + " is never inside the window"));
            QTest::mouseClick(window, Qt::LeftButton, {}, centre().toPoint());
        };

        // Setup: the folder, the passphrase twice, then the recovery key.
        QTRY_VERIFY(item("setupWizard"));
        QCOMPARE(item("folderField")->property("text").toString(), vault.path());
        // The main action is filled with the accent, whatever Material.background says.
        auto *continueBackground = item("continueButton")->property("background").value<QQuickItem *>();
        QCOMPARE(continueBackground->property("color").value<QColor>(), theme.accent());
        click(item("continueButton"));
        QTRY_VERIFY(item("passphraseField")->hasActiveFocus());
        typeText(window, "correct horse battery");
        click(item("repeatField"));
        typeText(window, "correct horse battery");
        QTRY_VERIFY(item("createButton")->isEnabled());
        click(item("createButton"));
        QTRY_VERIFY(!item("recoveryKey")->property("text").toString().isEmpty());
        const QString recovery = item("recoveryKey")->property("text").toString();
        QVERIFY(!item("doneButton")->isEnabled());
        QTRY_VERIFY(item("confirmField")->hasActiveFocus());
        typeText(window, recovery.right(9));
        QTRY_VERIFY(item("doneButton")->isEnabled());
        click(item("doneButton"));
        QTRY_VERIFY(item("journalView"));

        // A new entry, typed into the editor, saved encrypted on its own.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QTRY_VERIFY(item("editor")->hasActiveFocus());
        typeText(window, "Morning pages");
        QTest::keyClick(window, Qt::Key_Return);
        typeText(window, "Woke early");
        QCOMPARE(backend.entries()->count(), 1);
        QCOMPARE(backend.entries()->data(backend.entries()->index(0), EntryModel::TitleRole).toString(),
                 QString("Morning pages"));
        QTRY_COMPARE(backend.saveState(), Backend::Saved);
        QCOMPARE(backend.currentText(), QString("Morning pages\nWoke early"));
        const QStringList files = QDir(vault.entriesPath()).entryList(QDir::Files);
        QCOMPARE(files.size(), 1);
        QFile file(vault.entriesPath() + "/" + files.first());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(!file.readAll().contains("Woke early"));

        // A non-breaking space comes through as itself.
        item("editor")->setProperty("text", QString::fromUtf8("Morning pages"));
        QCOMPARE(backend.currentText(), QString::fromUtf8("Morning pages"));
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // The shortcuts overlay.
        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, Qt::Key_F1);
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Locking forgets the entry; unlocking brings it back.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(item("unlockScreen"));
        QVERIFY(vault.locked());
        QCOMPARE(backend.entries()->count(), 0);
        QVERIFY(!item("journalView"));
        QTRY_VERIFY(item("unlockField")->hasActiveFocus());
        typeText(window, "wrong passphrase");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(item("unlockError")->isVisible());
        QTRY_VERIFY(item("unlockField")->hasActiveFocus());
        typeText(window, "correct horse battery");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(item("journalView"));
        QTRY_COMPARE(backend.entries()->count(), 1);
        QTRY_COMPARE(backend.currentText(), QString::fromUtf8("Morning\u00a0pages"));
        // The editor's text property shows a non-breaking space as a space, but
        // editing the reopened entry keeps it, since saving reads the document.
        item("editor")->forceActiveFocus();
        QTRY_VERIFY(item("editor")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        typeText(window, "!");
        QCOMPARE(backend.currentText(), QString::fromUtf8("Morning\u00a0pages!"));
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // The screen locking locks the journal too, without asking.
        QVERIFY(QMetaObject::invokeMethod(window, "autoLock"));
        QTRY_VERIFY(item("unlockScreen"));
        QVERIFY(vault.locked());
        QVERIFY(!item("savePending")->isVisible());
        QTRY_VERIFY(item("unlockField")->hasActiveFocus());
        typeText(window, "correct horse battery");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(item("journalView"));
        QTRY_COMPARE(backend.currentText(), QString::fromUtf8("Morning\u00a0pages!"));

        // Formatting marks toggle around the selection.
        // A new entry starts beside existing ones, and stays open.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QCOMPARE(backend.entries()->count(), 2);
        QCOMPARE(backend.currentText(), QString());
        QTRY_VERIFY(item("editor")->hasActiveFocus());
        typeText(window, "word");
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier);
        QCOMPARE(backend.currentText(), QString("**word**"));
        QTest::keyClick(window, Qt::Key_B, Qt::ControlModifier);
        QCOMPARE(backend.currentText(), QString("word"));
        QTest::keyClick(window, Qt::Key_I, Qt::ControlModifier);
        QCOMPARE(backend.currentText(), QString("*word*"));
        QTest::keyClick(window, Qt::Key_I, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_End, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_E, Qt::ControlModifier);
        typeText(window, "x");
        QCOMPARE(backend.currentText(), QString("word`x`"));
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // Ctrl+F narrows the timeline; Escape brings it all back.
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(item("searchField")->hasActiveFocus());
        typeText(window, "MORNING");
        QTRY_COMPARE(backend.search()->count(), 1);
        QVERIFY(backend.search()->active());
        QTRY_VERIFY(item("searchCount")->isVisible());
        QTest::keyClick(window, Qt::Key_Down);
        QTRY_VERIFY(item("timeline")->hasActiveFocus());
        QCOMPARE(backend.currentText(), QString::fromUtf8("Morning\u00a0pages!"));
        QCOMPARE(item("timeline")->property("currentIndex").toInt(), 0);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!backend.search()->active());
        QTRY_VERIFY(!item("searchField")->isVisible());
        QCOMPARE(item("timeline")->property("count").toInt(), 2);

        // Ctrl+T adds a tag, Ctrl+G asks where we are, Ctrl+D changes the time.
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier);
        QTRY_VERIFY(item("tagField")->hasActiveFocus());
        typeText(window, "Trip");
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(backend.currentTags(), QStringList({"trip"}));
        QTRY_VERIFY(item("editor")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_G, Qt::ControlModifier);
        QCOMPARE(location.requests, 1);
        emit location.failed("Location isn't available here.");
        QTRY_VERIFY(item("locationError")->isVisible());
        QTest::keyClick(window, Qt::Key_G, Qt::ControlModifier);
        emit location.located(51.5, -0.12, 50);
        QTRY_VERIFY(item("locationChip")->isVisible());
        QVERIFY(!item("locationError")->isVisible());
        QTest::keyClick(window, Qt::Key_D, Qt::ControlModifier);
        auto *dateTime = window->findChild<QObject *>("dateTimePopup");
        QTRY_VERIFY(dateTime->property("opened").toBool());
        QTRY_VERIFY(item("timeField")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_A, Qt::ControlModifier);
        typeText(window, "06:30");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(!dateTime->property("visible").toBool());
        QCOMPARE(backend.currentTime(), QString("06:30"));
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // Tags already in use are suggested as you type.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QTRY_VERIFY(item("editor")->hasActiveFocus());
        typeText(window, "Another");
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier);
        QTRY_VERIFY(item("tagField")->hasActiveFocus());
        typeText(window, "t");
        auto *suggestions = window->findChild<QObject *>("tagSuggestions");
        QTRY_VERIFY(suggestions->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(backend.currentTags(), QStringList({"trip"}));
        QTRY_VERIFY(!suggestions->property("visible").toBool());
        QTRY_COMPARE(backend.saveState(), Backend::Saved);

        // Settings (Ctrl+,): moving through the fonts previews each in the
        // editor, Escape goes back, and Enter keeps one. Typing goes back to
        // the entry when they close.
        auto *editor = item("editor");
        auto editorFamily = [&] { return editor->property("font").value<QFont>().family(); };
        const QString defaultFamily = editorFamily();
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        auto *settings = window->findChild<QObject *>("settingsPopup");
        QTRY_VERIFY(settings->property("opened").toBool());
        QTRY_VERIFY(item("fontList")->hasActiveFocus());
        // Default is first; what follows depends on the fonts installed.
        const QString second = preferences.fontChoices().value(1).toMap().value("family").toString();
        QVERIFY(!second.isEmpty());
        QTest::keyClick(window, Qt::Key_Down);
        QCOMPARE(editorFamily(), second);
        QCOMPARE(preferences.fontFamily(), QString());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settings->property("visible").toBool());
        QCOMPARE(editorFamily(), defaultFamily);
        QTRY_VERIFY(editor->hasActiveFocus());

        click(item("settingsButton"));
        QTRY_VERIFY(settings->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Down);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(preferences.fontFamily(), second);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settings->property("visible").toBool());
        QCOMPARE(editorFamily(), second);
        QTest::keyClick(window, Qt::Key_Equal, Qt::ControlModifier);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), Preferences::defaultSize + 1);
        QTest::keyClick(window, Qt::Key_0, Qt::ControlModifier);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), Preferences::defaultSize);
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settings->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Up);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(preferences.fontFamily(), QString());
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(!settings->property("visible").toBool());
        // It shows where the journal is, and its close button closes it.
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settings->property("opened").toBool());
        auto *settingsContent = settings->property("contentItem").value<QQuickItem *>();
        QCOMPARE(descendant(settingsContent, "journalPath")->property("text").toString(), vault.displayPath());
        click(descendant(settings->property("contentItem").value<QQuickItem *>(), "settingsClose"));
        QTRY_VERIFY(!settings->property("visible").toBool());

        // The calendar takes the keyboard, and pages through months.
        QTest::keyClick(window, Qt::Key_1, Qt::ControlModifier);
        QTRY_VERIFY(item("calendar")->hasActiveFocus());
        const QString month = item("calendarMonth")->property("text").toString();
        QTest::keyClick(window, Qt::Key_PageDown);
        QTRY_VERIFY(item("calendarMonth")->property("text").toString() != month);
        QTest::keyClick(window, Qt::Key_Home);
        QTRY_COMPARE(item("calendarMonth")->property("text").toString(), month);
        QTest::keyClick(window, Qt::Key_Return);
        QCOMPARE(backend.currentDay(), QDate::currentDate().toString(Qt::ISODate));

        // Half a screen wide, the calendar folds into the timeline's pane.
        window->resize(800, 700);
        QTRY_VERIFY(!item("calendar")->isVisible());
        QTRY_VERIFY(item("narrowCalendar")->isVisible());
        QTest::keyClick(window, Qt::Key_1, Qt::ControlModifier);
        QTRY_VERIFY(item("narrowCalendar")->hasActiveFocus());
        window->resize(1100, 720);
        QTRY_VERIFY(item("calendar")->isVisible());

        // An agent's entry says who wrote it, in words, until you edit it.
        const QString keys = dir.filePath("agents");
        pairAgent(vault.path(), *vault.key(), "claude", keys);
        QString error;
        const QString agentEntry = Inbox("claude", keys).write("From Claude\nA summary.", &error)->value("id").toString();
        QTRY_VERIFY(backend.entries()->find(agentEntry));
        QVERIFY(backend.openEntry(agentEntry));
        QQuickItem *chip = item("entryAuthor");
        QVERIFY(chip);
        QTRY_VERIFY(chip->isVisible());
        QCOMPARE(chip->property("description").toString(), QString("Written by claude. Editing it makes it yours."));
        // A new revision from claude waits behind a banner until asked for.
        QVERIFY(Inbox("claude", keys).edit(agentEntry, "From Claude\nA longer summary.", &error));
        QTRY_VERIFY(item("newRevisionBanner")->isVisible());
        QCOMPARE(backend.currentText(), QString("From Claude\nA summary."));
        // The banner's row lays out its actions after it shows.
        QTRY_VERIFY(item("showNewRevision")->x() > 0);
        click(item("showNewRevision"));
        QTRY_COMPARE(backend.currentText(), QString("From Claude\nA longer summary."));
        QTRY_VERIFY(!item("newRevisionBanner")->isVisible());
        QQuickItem *rowChip = nullptr;
        QTRY_VERIFY((rowChip = descendant(item("timeline"), "rowAuthor")) && rowChip->isVisible());
        backend.setText("From Claude\nA summary, edited.");
        QTRY_COMPARE(backend.saveState(), Backend::Saved);
        QTRY_COMPARE(chip->property("description").toString(), QString("Written by claude, now yours."));

        // Sharing: an agent paired since the journal opened shows once it's
        // unlocked again; picking it shares the entry, and × takes it back.
        QVERIFY(backend.lock());
        QTRY_VERIFY(item("unlockField") && item("unlockField")->hasActiveFocus());
        typeText(window, "correct horse battery");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_VERIFY(item("journalView"));
        QTRY_VERIFY(backend.entries()->find(agentEntry));
        QVERIFY(backend.openEntry(agentEntry));
        QTRY_VERIFY(item("shareButton") && item("shareButton")->isVisible());
        // The chips before it go first in the row, once the Flow lays it out.
        QTRY_VERIFY(item("shareButton")->x() > 0);
        click(item("shareButton"));
        auto *shareMenu = window->findChild<QObject *>("shareMenu");
        QVERIFY(shareMenu);
        QTRY_VERIFY(shareMenu->property("visible").toBool());
        click(descendant(shareMenu->property("contentItem").value<QQuickItem *>(), "shareWith_claude"));
        QTRY_COMPARE(backend.currentSharedWith(), QStringList{"claude"});
        // A closing menu still takes the keys, as it does for a person.
        QTRY_VERIFY(!shareMenu->property("visible").toBool());
        QCOMPARE(Inbox("claude", keys).readShared(agentEntry, &error)->value("body").toString(),
                 QString("From Claude\nA summary, edited."));
        QTRY_VERIFY(!item("shareButton")->isVisible());
        QQuickItem *shared = nullptr;
        QTRY_VERIFY((shared = descendant(item("entryMeta"), "sharedWith_claude")) && shared->isVisible());
        click(descendant(shared, "unshare_claude"));
        QTRY_COMPARE(backend.currentSharedWith(), QStringList());
        QVERIFY(!Inbox("claude", keys).readShared(agentEntry, &error));

        // Settings pairs an agent and shows how to set it up, and removes one
        // after asking.
        QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(settings->property("opened").toBool());
        auto *settingsItem = settings->property("contentItem").value<QQuickItem *>();
        QQuickItem *nameField = descendant(settingsItem, "agentNameField");
        QVERIFY(nameField);
        // Scrolled into view first, should the window be short.
        click(nameField);
        QTRY_VERIFY(nameField->hasActiveFocus());
        typeText(window, "codex");
        QTest::keyClick(window, Qt::Key_Return);
        auto *setup = window->findChild<QObject *>("agentSetup");
        QTRY_VERIFY(setup->property("opened").toBool());
        // The test binary isn't on the PATH, so it's named by its full path.
        QVERIFY(setup->property("text").toString().contains("mcp --as codex"));
        QCOMPARE(backend.pairedAgents(), QStringList({"claude", "codex"}));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!setup->property("visible").toBool());
        QTRY_VERIFY(settings->property("opened").toBool());
        click(descendant(settingsItem, "removeAgent_codex"));
        auto *confirm = window->findChild<QObject *>("confirmRemoveAgent");
        QTRY_VERIFY(confirm->property("opened").toBool());
        click(descendant(confirm->property("footer").value<QQuickItem *>(), "confirmRemoveButton"));
        QTRY_COMPARE(backend.pairedAgents(), QStringList{"claude"});
        QVERIFY(!QFile::exists(Agents::keyFilePath(keys, "codex")));
        QTRY_VERIFY(!confirm->property("visible").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!settings->property("visible").toBool());

        // A sync conflict's copy: a banner, the copy beside the choice, and
        // taking it.
        QVERIFY(backend.openEntry(agentEntry));
        Entry conflictCopy(agentEntry + ".sync-conflict-20261121-120000-ABCDEFG", EntryStore::now(),
                           "From Claude\nAs edited on the laptop.");
        QVERIFY(EntryStore::save(vault.entriesPath(), *vault.key(), conflictCopy));
        QTRY_VERIFY(item("conflictBanner")->isVisible());
        QTRY_VERIFY(item("compareConflict")->x() > 0);
        click(item("compareConflict"));
        auto *conflictDialog = window->findChild<QObject *>("conflictDialog");
        QTRY_VERIFY(conflictDialog->property("opened").toBool());
        QCOMPARE(descendant(conflictDialog->property("contentItem").value<QQuickItem *>(), "conflictText")
                     ->property("text").toString(),
                 QString("From Claude\nAs edited on the laptop."));
        click(descendant(conflictDialog->property("footer").value<QQuickItem *>(), "useConflictButton"));
        QTRY_COMPARE(backend.currentText(), QString("From Claude\nAs edited on the laptop."));
        QTRY_VERIFY(!item("conflictBanner")->isVisible());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QVERIFY(backend.lock());
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(OmajournalTests)
#include "omajournal_tests.moc"
