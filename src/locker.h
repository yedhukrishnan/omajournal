#pragma once

#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QTimer>

// Asks for the journal to lock when the screen locks, before the computer
// sleeps, and after a while without input. Every trigger is an event: the
// idle timer is single-shot and restarts on input, so nothing polls.
//
// Omarchy's locker is an ext-session-lock client that tells logind nothing,
// so the screen lock is seen through Hyprland: a held session lock shows as
// LOCK among a monitor's solitaryBlockedBy reasons. It's checked when focus
// leaves the window and when Hyprland's active window becomes empty, which
// is what a lock surface taking the keyboard looks like. logind's Lock,
// LockedHint and PrepareForSleep cover other desktops and suspending.
class Locker : public QObject {
    Q_OBJECT

public:
    enum Reason { ScreenLocked, Idle, Sleep };
    Q_ENUM(Reason)

    // Tests pass a fake hyprctl and their own event socket, and leave the
    // system bus out.
    explicit Locker(QObject *parent = nullptr, const QString &hyprctl = {}, const QString &hyprlandEvents = {},
                    bool systemBus = true);
    ~Locker() override;

    // Only an open journal is watched; a locked one has nothing to lock.
    void setArmed(bool armed);
    bool armed() const { return m_armed; }
    // Milliseconds without input before locking; 0 never locks for idling.
    void setIdleTimeout(int milliseconds);
    int idleTimeout() const { return m_idleTimeout; }

    // Asks Hyprland whether the session is locked.
    void checkSessionLock();

signals:
    void lockRequested(Locker::Reason reason);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    // From logind, on the system bus.
    void onSessionLock();
    void onSessionPropertiesChanged(const QString &interface, const QVariantMap &changed,
                                    const QStringList &invalidated);
    void onPrepareForSleep(bool sleeping);

private:
    void request(Reason reason);
    void restartIdle();
    void connectLogind();

    bool m_armed = false;
    int m_idleTimeout = 0;
    QTimer m_idle;
    QString m_hyprctl;
    QProcess m_query;
    QTimer m_queryTimeout;
    bool m_queryAgain = false;
    // A second look a moment after focus leaves, since the lock may only be
    // in place once its surface has taken the keyboard.
    QTimer m_recheck;
    QLocalSocket m_events;
    QTimer m_reconnect;
};
