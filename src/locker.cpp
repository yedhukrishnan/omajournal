#include "locker.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QWindow>
#include <algorithm>

namespace {

const QString login1 = "org.freedesktop.login1";

// Whether `hyprctl -j monitors` shows a session lock on any monitor.
bool sessionLocked(const QByteArray &monitors) {
    const QJsonArray list = QJsonDocument::fromJson(monitors).array();
    return std::any_of(list.begin(), list.end(), [](const QJsonValue &monitor) {
        return monitor.toObject().value("solitaryBlockedBy").toArray().contains(QJsonValue("LOCK"));
    });
}

} // namespace

Locker::Locker(QObject *parent, const QString &hyprctl, const QString &hyprlandEvents, bool systemBus)
    : QObject(parent) {
    m_idle.setSingleShot(true);
    connect(&m_idle, &QTimer::timeout, this, [this] { request(Idle); });
    qApp->installEventFilter(this);

    // Focus leaving starts the idle countdown from now, and may be the
    // screen locking.
    connect(qApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
        if (state == Qt::ApplicationActive || !m_armed)
            return;
        restartIdle();
        checkSessionLock();
        m_recheck.start();
    });
    m_recheck.setSingleShot(true);
    m_recheck.setInterval(1500);
    connect(&m_recheck, &QTimer::timeout, this, &Locker::checkSessionLock);

    const bool hyprland = hyprctl.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl : hyprland ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_queryTimeout.setSingleShot(true);
    m_queryTimeout.setInterval(1000);
    connect(&m_queryTimeout, &QTimer::timeout, &m_query, &QProcess::kill);
    connect(&m_query, &QProcess::errorOccurred, this, [this] { m_queryTimeout.stop(); });
    connect(&m_query, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_queryTimeout.stop();
        if (code == 0 && status == QProcess::NormalExit && sessionLocked(m_query.readAllStandardOutput()))
            request(ScreenLocked);
        if (m_queryAgain) {
            m_queryAgain = false;
            checkSessionLock();
        }
    });

    // An empty active window is what the lock surface taking the keyboard
    // looks like from here; Hyprland has no event for the lock itself.
    const QString events = !hyprlandEvents.isEmpty() ? hyprlandEvents
                         : hyprland ? qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/"
                                          + qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket2.sock"
                                    : QString();
    connect(&m_events, &QLocalSocket::readyRead, this, [this] {
        while (m_events.canReadLine())
            if (m_events.readLine().trimmed() == "activewindow>>,")
                checkSessionLock();
    });
    connect(&m_events, &QLocalSocket::connected, this, [this] { m_reconnect.setInterval(1000); });
    m_reconnect.setSingleShot(true);
    m_reconnect.setInterval(1000);
    connect(&m_events, &QLocalSocket::disconnected, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_events, &QLocalSocket::errorOccurred, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_reconnect, &QTimer::timeout, this, [this, events] {
        m_reconnect.setInterval(std::min(m_reconnect.interval() * 2, 60000));
        m_events.abort();
        m_events.connectToServer(events, QIODevice::ReadOnly);
    });
    if (!events.isEmpty())
        m_events.connectToServer(events, QIODevice::ReadOnly);

    if (systemBus)
        connectLogind();
}

Locker::~Locker() {
    m_events.disconnect();
    m_query.disconnect();
    if (m_query.state() != QProcess::NotRunning) {
        m_query.kill();
        m_query.waitForFinished(1000);
    }
}

void Locker::setArmed(bool armed) {
    m_armed = armed;
    if (armed)
        restartIdle();
    else
        m_idle.stop();
}

void Locker::setIdleTimeout(int milliseconds) {
    m_idleTimeout = std::max(0, milliseconds);
    restartIdle();
}

void Locker::restartIdle() {
    if (m_armed && m_idleTimeout > 0)
        m_idle.start(m_idleTimeout);
    else
        m_idle.stop();
}

bool Locker::eventFilter(QObject *watched, QEvent *event) {
    // Input reaches the window first and its items after, so counting it
    // at the window sees each press once.
    if (m_armed && qobject_cast<QWindow *>(watched)) {
        switch (event->type()) {
        case QEvent::KeyPress:
        case QEvent::MouseButtonPress:
        case QEvent::MouseMove:
        case QEvent::Wheel:
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TabletPress:
            restartIdle();
            break;
        default:
            break;
        }
    }
    return QObject::eventFilter(watched, event);
}

void Locker::checkSessionLock() {
    if (!m_armed || m_hyprctl.isEmpty())
        return;
    // A query still running may have looked before the lock was in place.
    if (m_query.state() != QProcess::NotRunning) {
        m_queryAgain = true;
        return;
    }
    m_query.start(m_hyprctl, {"-j", "monitors"});
    m_queryTimeout.start();
}

void Locker::request(Reason reason) {
    if (!m_armed)
        return;
    m_idle.stop();
    m_recheck.stop();
    emit lockRequested(reason);
}

void Locker::connectLogind() {
    QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected())
        return;
    bus.connect(login1, "/org/freedesktop/login1", login1 + ".Manager", "PrepareForSleep", this,
                SLOT(onPrepareForSleep(bool)));

    // "auto" is this process's session, or the user's graphical one when the
    // app was started outside it (from the launcher, in its own scope).
    QDBusMessage call = QDBusMessage::createMethodCall(login1, "/org/freedesktop/login1", login1 + ".Manager",
                                                       "GetSession");
    call << QString("auto");
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(call), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, bus](QDBusPendingCallWatcher *reply) mutable {
        reply->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> session = *reply;
        if (session.isError())
            return;
        const QString path = session.value().path();
        bus.connect(login1, path, login1 + ".Session", "Lock", this, SLOT(onSessionLock()));
        bus.connect(login1, path, "org.freedesktop.DBus.Properties", "PropertiesChanged", this,
                    SLOT(onSessionPropertiesChanged(QString, QVariantMap, QStringList)));
    });
}

void Locker::onSessionLock() { request(ScreenLocked); }

void Locker::onSessionPropertiesChanged(const QString &, const QVariantMap &changed, const QStringList &) {
    if (changed.value("LockedHint").toBool())
        request(ScreenLocked);
}

void Locker::onPrepareForSleep(bool sleeping) {
    if (sleeping)
        request(Sleep);
}
