import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// A line above the entry that asks something about it, with two answers:
// a newer version from an agent, a change made elsewhere, a sync conflict.
Rectangle {
    id: banner

    property string text: ""
    property string firstAction: ""
    property string secondAction: ""
    // objectNames for the two actions, for tests.
    property string firstName: ""
    property string secondName: ""
    signal first()
    signal second()

    implicitHeight: row.implicitHeight + 12
    radius: Math.min(4, theme.radius)
    color: "transparent"
    border.color: theme.accent

    RowLayout {
        id: row
        anchors.fill: parent
        anchors.leftMargin: 10
        anchors.rightMargin: 6
        spacing: 6
        Label {
            Layout.fillWidth: true
            wrapMode: Text.Wrap
            font.pixelSize: 12
            text: banner.text
        }
        SmallAction {
            objectName: banner.firstName
            text: banner.firstAction
            onClicked: banner.first()
        }
        SmallAction {
            objectName: banner.secondName
            text: banner.secondAction
            onClicked: banner.second()
        }
    }
}
