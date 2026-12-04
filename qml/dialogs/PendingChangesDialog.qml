import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Changes and worklogs that have not reached their tracker yet (AppController::pendingRemoteChanges).
Dialog {
    id: pendingDialog
    objectName: "pendingChangesDialog"
    title: qsTr("Waiting for the tracker")
    anchors.centerIn: parent
    width: 640
    height: 420
    modal: true
    standardButtons: Dialog.Close

    property var entries: []

    function refresh() {
        entries = (typeof app !== "undefined" && app) ? app.pendingRemoteChanges() : []
    }
    onOpened: refresh()

    Connections {
        target: typeof app !== "undefined" ? app : null
        function onPendingRemoteCountChanged() { if (pendingDialog.visible) pendingDialog.refresh() }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 8

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            opacity: 0.75
            font.pixelSize: 11
            text: qsTr("These changes are sent again after each successful sync of their list. Worklogs older than 14 days are no longer retried automatically.")
        }

        ListView {
            id: pendingList
            objectName: "pendingChangesList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 4
            model: pendingDialog.entries

            Label {
                anchors.centerIn: parent
                visible: pendingList.count === 0
                text: qsTr("Nothing is waiting.")
                opacity: 0.6
            }

            delegate: RowLayout {
                required property var modelData
                width: pendingList.width
                spacing: 8
                Label {
                    text: modelData.key
                    font.bold: true
                    Layout.preferredWidth: 130
                    elide: Text.ElideRight
                }
                Label {
                    Layout.fillWidth: true
                    elide: Text.ElideRight
                    text: modelData.text
                        + (modelData.attempts > 0 ? "  · " + qsTr("%1 attempts").arg(modelData.attempts) : "")
                        + (modelData.stale ? "  · " + qsTr("not retried") : "")
                }
                Label {
                    text: modelData.listName + (modelData.created !== "" ? " · " + modelData.created : "")
                    opacity: 0.7
                    font.pixelSize: 11
                }
                ToolButton {
                    text: "✕"
                    ToolTip.visible: hovered
                    ToolTip.text: modelData.type === "worklog" ? qsTr("Do not post this worklog") : qsTr("Do not send this change")
                    onClicked: {
                        app.discardPendingRemoteChange(modelData.type, modelData.id)
                        pendingDialog.refresh()
                    }
                }
            }
        }

        Button {
            text: qsTr("Send now")
            enabled: pendingList.count > 0 && !app.issueTracker.syncing
            onClicked: app.sendPendingRemoteChanges()
        }
    }
}
