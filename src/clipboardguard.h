#pragma once

#include <QObject>

// Keeps what's copied from the journal out of clipboard histories, and off
// the clipboard once the journal locks.
//
// Every copy the app makes is offered again with x-kde-passwordManagerHint
// set to "secret", the mark password managers use; Omarchy's clipboard
// history, which saves to disk in plain text, and wl-clipboard's watchers
// skip a copy that carries it. That covers every way text leaves the app
// (keys, the editor's menu, the recovery key's Copy button) without each
// one having to remember.
class ClipboardGuard : public QObject {
    Q_OBJECT

public:
    static constexpr const char *hintFormat = "x-kde-passwordManagerHint";

    explicit ClipboardGuard(QObject *parent = nullptr);

    // Empties the clipboard and the primary selection where they still hold
    // something this app copied; what other apps copied since stays.
    void clearOwned();

private:
    void mark();
};
