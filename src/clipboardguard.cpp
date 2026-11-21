#include "clipboardguard.h"

#include <QClipboard>
#include <QGuiApplication>
#include <QMimeData>

ClipboardGuard::ClipboardGuard(QObject *parent) : QObject(parent) {
    // Emitted inside setMimeData, so the marked copy replaces the plain one
    // before either reaches the compositor.
    connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, this, &ClipboardGuard::mark);
}

void ClipboardGuard::mark() {
    QClipboard *clipboard = QGuiApplication::clipboard();
    if (!clipboard->ownsClipboard())
        return;
    const QMimeData *copied = clipboard->mimeData();
    if (!copied || copied->hasFormat(hintFormat))
        return;
    auto *marked = new QMimeData;
    for (const QString &format : copied->formats())
        marked->setData(format, copied->data(format));
    marked->setData(hintFormat, "secret");
    clipboard->setMimeData(marked);
}

void ClipboardGuard::clearOwned() {
    QClipboard *clipboard = QGuiApplication::clipboard();
    if (clipboard->ownsClipboard())
        clipboard->clear(QClipboard::Clipboard);
    // Selecting text offers it as the primary selection, for middle-click.
    if (clipboard->supportsSelection() && clipboard->ownsSelection())
        clipboard->clear(QClipboard::Selection);
}
