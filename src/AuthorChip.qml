import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// Who wrote an entry, when it wasn't you: the agent's name in the accent
// while the entry is the agent's, dimmer once it's yours. Your own entries
// show nothing. The name comes from the agent's verified signature, never
// from what the agent wrote.
Rectangle {
    id: chip

    property string author: ""
    property string origin: ""
    property bool small: false

    readonly property string agent: author !== "" ? author : origin
    readonly property bool agents: author !== ""
    readonly property string description: agents ? qsTr("Written by %1. Editing it makes it yours.").arg(agent)
                                                 : qsTr("Written by %1, now yours.").arg(agent)

    visible: agent !== ""
    implicitHeight: small ? 18 : 24
    implicitWidth: label.implicitWidth + (small ? 10 : 16)
    radius: Math.min(4, theme.radius)
    color: agents ? theme.accent : "transparent"
    border.width: agents ? 0 : 1
    border.color: theme.colors.selection

    Accessible.role: Accessible.StaticText
    Accessible.name: description

    Label {
        id: label
        anchors.centerIn: parent
        text: chip.agents ? chip.agent : qsTr("%1 · now yours").arg(chip.agent)
        font.pixelSize: chip.small ? 11 : 12
        color: chip.agents ? theme.accentForeground : theme.secondaryText
    }

    HoverHandler { id: hover }
    ToolTip.visible: hover.hovered
    ToolTip.delay: 600
    ToolTip.text: description
}
