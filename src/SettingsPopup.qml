import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// Settings, on Ctrl+, as in most desktop apps: the writing font and its
// size, when the journal locks by itself, and where it lives. The fonts are a
// short list: moving through it shows each font in the editor; Enter or a
// click keeps it, and Escape or closing goes back to the font from before.
// The editor stays in view, so the popup doesn't dim it.
Popup {
    id: popup
    objectName: "settingsPopup"

    property bool rightToLeft: false
    // The fonts on offer, read when the popup opens: a preview changes the
    // font, and a live binding would reset the list under the highlight.
    property var rows: []

    // Shows the highlighted font in the editor without choosing it.
    function browse() {
        if (list.currentIndex >= 0 && list.currentIndex < rows.length)
            preferences.previewFont(rows[list.currentIndex].family)
    }
    function choose(index) {
        if (index < 0 || index >= rows.length)
            return
        preferences.fontFamily = rows[index].family
        // Ending the preview also takes the highlight to the chosen row.
        preferences.endPreview()
        // The chosen font may drop a row it had added before.
        rows = preferences.fontChoices
        list.currentIndex = rows.findIndex((r) => r.family === preferences.fontFamily)
    }

    // Over the calendar and timeline, so the editor stays in view while a
    // font is tried; mirrored for right-to-left languages.
    parent: Overlay.overlay
    x: rightToLeft ? parent.width - width - 24 : 24
    y: 72
    width: Math.min(440, parent.width - 48)
    // It scrolls when the window is too short for all of it.
    height: Math.min(implicitHeight, parent.height - y - 24)
    modal: true
    dim: false
    focus: true
    padding: 20
    background: Rectangle {
        color: theme.background
        border.color: theme.colors.selection
        radius: theme.radius
    }

    onAboutToShow: {
        rows = preferences.fontChoices
        list.currentIndex = rows.findIndex((r) => r.family === preferences.fontFamily)
        list.forceActiveFocus()
    }
    // Whatever closed it, only a chosen font stays; a font being tried goes.
    onClosed: preferences.endPreview()

    // The window's own shortcuts wait while the popup is open, so the key
    // that opened it closes it from here.
    Shortcut {
        sequence: "Ctrl+,"
        enabled: popup.opened
        onActivated: popup.close()
    }

    function pair() {
        const name = agentName.text.trim()
        if (name === "")
            return
        const setup = backend.pairAgent(name)
        if (setup !== "") {
            agentName.clear()
            setupDialog.agent = name
            setupDialog.text = setup
            setupDialog.open()
        }
    }

    ScrollView {
        id: scroller
        anchors.fill: parent
        contentWidth: availableWidth
        clip: true

        ColumnLayout {
            width: scroller.availableWidth
            spacing: 10
            // A popup doesn't inherit the window's mirroring.
            LayoutMirroring.enabled: popup.rightToLeft
            LayoutMirroring.childrenInherit: true

            RowLayout {
                Layout.fillWidth: true
                Label {
                    Layout.fillWidth: true
                    text: qsTr("Settings")
                    font.bold: true
                    font.pixelSize: 16
                }
                ToolButton {
                    objectName: "settingsClose"
                    text: "✕"
                    font.pixelSize: 18
                    focusPolicy: Qt.NoFocus
                    Material.roundedScale: theme.radius
                    Layout.preferredWidth: 36
                    Layout.preferredHeight: 36
                    Accessible.name: qsTr("Close")
                    onClicked: popup.close()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: qsTr("Close (Esc)")
                }
            }
            Label {
                Layout.topMargin: 4
                text: qsTr("Writing font")
                font.bold: true
            }

            ListView {
                id: list
                objectName: "fontList"
                Layout.fillWidth: true
                Layout.preferredHeight: contentHeight
                interactive: false
                model: popup.rows
                focus: true
                keyNavigationEnabled: false
                Keys.onDownPressed: {
                    incrementCurrentIndex()
                    popup.browse()
                }
                Keys.onUpPressed: {
                    decrementCurrentIndex()
                    popup.browse()
                }
                Keys.onReturnPressed: popup.choose(currentIndex)
                Keys.onEnterPressed: popup.choose(currentIndex)

                delegate: Column {
                    id: row
                    required property var modelData
                    required property int index
                    readonly property bool chosen: preferences.fontFamily === modelData.family
                    width: ListView.view.width

                    Rectangle {
                        width: parent.width
                        height: 34
                        radius: Math.min(4, theme.radius)
                        color: row.index === list.currentIndex ? theme.colors.selection
                             : rowHover.hovered ? Qt.rgba(theme.colors.selection.r, theme.colors.selection.g,
                                                          theme.colors.selection.b, 0.5)
                             : "transparent"

                        // The name in the window's font, since a symbol font can't
                        // spell its own; a sample beside it in the font itself.
                        Row {
                            anchors.left: parent.left
                            anchors.leftMargin: 10
                            anchors.right: sample.left
                            anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 6
                            clip: true
                            Label {
                                text: row.modelData.name
                                font.bold: row.chosen
                                color: row.chosen ? theme.accent : theme.foreground
                            }
                            Label {
                                visible: row.modelData.detail !== ""
                                text: "· " + row.modelData.detail
                                color: theme.secondaryText
                            }
                        }
                        Label {
                            id: sample
                            anchors.right: parent.right
                            anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            text: "Aa Bb 123"
                            font.family: row.modelData.family !== "" ? row.modelData.family : Qt.application.font.family
                            font.styleName: preferences.regularStyle(row.modelData.family)
                            font.pixelSize: 16
                            color: theme.secondaryText
                        }
                        HoverHandler { id: rowHover; cursorShape: Qt.PointingHandCursor }
                        TapHandler { onTapped: popup.choose(row.index) }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 6

                Label { text: qsTr("Size") }
                SmallAction {
                    objectName: "fontSmaller"
                    text: "−"
                    shortcut: "Ctrl+−"
                    onClicked: preferences.shrinkFont()
                }
                Label {
                    objectName: "fontSizeLabel"
                    Layout.minimumWidth: 28
                    horizontalAlignment: Text.AlignHCenter
                    text: { translator.language; return preferences.fontSize.toLocaleString(Qt.locale(), "f", 0) }
                }
                SmallAction {
                    objectName: "fontLarger"
                    text: "+"
                    shortcut: "Ctrl++"
                    onClicked: preferences.enlargeFont()
                }
                Item { Layout.fillWidth: true }
                SmallAction {
                    text: qsTr("Reset size")
                    shortcut: "Ctrl+0"
                    onClicked: preferences.resetFontSize()
                }
            }

            Label {
                objectName: "fontMissing"
                visible: !preferences.fontInstalled
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.yellow
                text: qsTr("%1 isn't installed, so another font is shown in its place.").arg(preferences.fontFamily)
            }
            Label {
                visible: preferences.saveError !== ""
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.red
                text: preferences.saveError
            }

            // How long the journal stays open without input.
            Label {
                Layout.topMargin: 10
                text: qsTr("Locking")
                font.bold: true
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6

                Label { text: qsTr("Lock after") }
                SmallAction {
                    objectName: "lockSooner"
                    text: "−"
                    enabled: preferences.lockAfter !== 1
                    onClicked: preferences.lockSooner()
                }
                Label {
                    objectName: "lockAfterLabel"
                    Layout.minimumWidth: 96
                    horizontalAlignment: Text.AlignHCenter
                    text: preferences.lockAfter === 0 ? qsTr("Never")
                        : qsTr("%Ln minutes", "", preferences.lockAfter)
                }
                SmallAction {
                    objectName: "lockLater"
                    text: "+"
                    enabled: preferences.lockAfter !== 0
                    onClicked: preferences.lockLater()
                }
                Item { Layout.fillWidth: true }
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.secondaryText
                text: qsTr("Without input. The journal also locks when the screen locks and before the computer sleeps.")
            }

            // Agents that write through MCP, and read only what's shared with them.
            Label {
                Layout.topMargin: 10
                text: qsTr("Agents")
                font.bold: true
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.secondaryText
                text: qsTr("Agents such as Claude Code write entries through MCP, and read only the entries you share with them.")
            }
            Repeater {
                model: backend.pairedAgents
                delegate: RowLayout {
                    id: agentRow
                    required property string modelData
                    Layout.fillWidth: true
                    spacing: 6
                    Label {
                        Layout.fillWidth: true
                        text: agentRow.modelData
                        elide: Text.ElideRight
                    }
                    SmallAction {
                        objectName: "removeAgent_" + agentRow.modelData
                        text: qsTr("Remove")
                        onClicked: {
                            confirmRemove.agent = agentRow.modelData
                            confirmRemove.open()
                        }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6
                TextField {
                    id: agentName
                    objectName: "agentNameField"
                    Layout.fillWidth: true
                    Layout.preferredHeight: 36
                    topPadding: 4
                    bottomPadding: 4
                    font.pixelSize: 13
                    placeholderText: qsTr("Agent's name, such as claude")
                    Material.containerStyle: Material.Outlined
                    Material.roundedScale: theme.radius
                    onAccepted: popup.pair()
                }
                SmallAction {
                    objectName: "pairAgent"
                    text: qsTr("Pair")
                    enabled: agentName.text.trim() !== ""
                    onClicked: popup.pair()
                }
            }
            Label {
                objectName: "agentError"
                visible: backend.agentError !== ""
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: 12
                color: theme.colors.red
                text: backend.agentError
            }

            // Where the journal lives, so it can be found for a backup or sync.
            // It's chosen at setup and doesn't move from here.
            Label {
                Layout.topMargin: 10
                text: qsTr("Journal folder")
                font.bold: true
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 6
                // Selectable, so the path can be copied.
                TextEdit {
                    objectName: "journalPath"
                    Layout.fillWidth: true
                    readOnly: true
                    selectByMouse: true
                    activeFocusOnPress: false
                    wrapMode: TextEdit.WrapAnywhere
                    text: vault.displayPath
                    color: theme.secondaryText
                    selectionColor: theme.colors.selection
                    selectedTextColor: theme.foreground
                    font: Qt.application.font
                }
                SmallAction {
                    objectName: "openJournalFolder"
                    text: qsTr("Open folder")
                    onClicked: Qt.openUrlExternally("file://" + encodeURI(vault.path))
                }
            }
        }
    }

    // How to set up an agent just paired, to copy into its host.
    Dialog {
        id: setupDialog
        objectName: "agentSetup"
        property string agent: ""
        property string text: ""
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(680, parent.width - 48)
        height: Math.min(560, parent.height - 48)
        modal: true
        title: qsTr("Set up %1").arg(agent)
        // Keys go back to Settings, so Escape still closes it.
        onClosed: list.forceActiveFocus()
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ScrollView {
            anchors.fill: parent
            clip: true
            TextArea {
                objectName: "agentSetupText"
                readOnly: true
                selectByMouse: true
                wrapMode: TextEdit.Wrap
                textFormat: TextEdit.PlainText
                text: setupDialog.text
                font.family: "monospace"
                font.pixelSize: 12
                background: null
            }
        }

        footer: DialogButtonBox {
            Button {
                text: qsTr("Copy")
                flat: true
                Material.roundedScale: theme.radius
                onClicked: copier.copyAll()
                // A hidden field copies through the clipboard, which marks it
                // as the app's other copies are.
                TextEdit {
                    id: copier
                    visible: false
                    text: setupDialog.text
                    function copyAll() {
                        selectAll()
                        copy()
                        deselect()
                    }
                }
            }
            Button {
                text: qsTr("Done")
                flat: true
                Material.roundedScale: theme.radius
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    Dialog {
        id: confirmRemove
        objectName: "confirmRemoveAgent"
        property string agent: ""
        parent: Overlay.overlay
        anchors.centerIn: parent
        modal: true
        title: qsTr("Remove %1?").arg(agent)
        onClosed: list.forceActiveFocus()
        // Escape and closing keep it: the answer that changes nothing.
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        // As the save dialog does: a column, and text no wider than 420.
        ColumnLayout {
            Label {
                Layout.maximumWidth: 420
                wrapMode: Text.Wrap
                text: qsTr("Its entries become yours, anything you shared with it is taken back, and it can't write to the journal any more.")
            }
        }

        footer: DialogButtonBox {
            Button {
                text: qsTr("Cancel")
                flat: true
                Material.roundedScale: theme.radius
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
            Button {
                objectName: "confirmRemoveButton"
                text: qsTr("Remove")
                flat: true
                Material.roundedScale: theme.radius
                Material.foreground: theme.colors.red
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    confirmRemove.close()
                    backend.removeAgent(confirmRemove.agent)
                }
            }
        }
    }
}
