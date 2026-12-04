import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../dialogs"

Item {
    id: listRoot

    required property var proxyModel
    // AppController.TaskView: 0 To-Do, 1 Done, 2 Waiting, 3 On Hold
    property int taskView: 0
    readonly property bool isDoneList: taskView === 1
    property bool showFilter: false
    property bool showAddEntry: true

    function focusInput() {
        newTaskField.forceActiveFocus()
    }

    function delegateAt(proxyRow) {
        tasksView.forceLayout()
        return tasksView.itemAtIndex(proxyRow)
    }

    // Makes the clicked task the active one. While the timer runs, switching stops it, so the
    // switch waits out the double-click interval: a double-click only opens the details.
    function activateRowAfterClick(sourceRow) {
        if (app.timer.running && sourceRow !== app.activeTodoRow) {
            pendingActivation.sourceRow = sourceRow
            pendingActivation.restart()
        } else {
            pendingActivation.stop()
            app.activeTodoRow = sourceRow
        }
    }

    Timer {
        id: pendingActivation
        objectName: "pendingTaskActivation"
        property int sourceRow: -1
        interval: Qt.styleHints.mouseDoubleClickInterval
        onTriggered: app.activeTodoRow = sourceRow
    }

    function openDetailsForRow(proxyRow) {
        if (proxyRow < 0 || !listRoot.proxyModel || proxyRow >= tasksView.count) {
            return false
        }
        app.markTaskViewed(listRoot.taskView, proxyRow)
        const info = app.getTaskDetailsAt(listRoot.taskView, proxyRow)
        if (!info || info.id === undefined) {
            return false
        }
        taskDetailsDialog.openForTask(
            listRoot.taskView,
            proxyRow,
            info.remoteKey !== "" ? info.remoteKey : info.description,
            info.status,
            info.details,
            info.comments,
            info.webUrl,
            info.priorityString,
            info.dueDateString
        )
        return true
    }

    function openSelectedTaskDetails() {
        let row = -1
        if (!listRoot.isDoneList && listRoot.proxyModel && app.activeTodoRow >= 0) {
            row = listRoot.proxyModel.mapFromSourceRow(app.activeTodoRow)
        }
        if (row < 0) {
            row = tasksView.currentIndex
        }
        if (row < 0 && tasksView.count > 0) {
            row = 0
        }
        return listRoot.openDetailsForRow(row)
    }

    Connections {
        target: app
        function onActiveTodoRowChanged() {
            if (!listRoot.isDoneList && listRoot.proxyModel && app.activeTodoRow >= 0) {
                const proxyRow = listRoot.proxyModel.mapFromSourceRow(app.activeTodoRow)
                if (proxyRow >= 0 && proxyRow < tasksView.count) {
                    tasksView.currentIndex = proxyRow
                }
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Sync status / error bar for remote lists
        Rectangle {
            id: syncStatusBanner
            Layout.fillWidth: true
            visible: app.isCurrentListRemote
                     && (app.issueTracker.syncing || app.issueTracker.lastStatusMessage !== "")
            implicitHeight: statusRow.implicitHeight + 10
            color: app.issueTracker.lastStatusMessage.indexOf("error") >= 0
                ? "#33c0392b"
                : "#223daee9"

            RowLayout {
                id: statusRow
                anchors.fill: parent
                anchors.leftMargin: 8
                anchors.rightMargin: 8
                spacing: 8

                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    font.pixelSize: 11
                    text: app.issueTracker.syncing
                        ? qsTr("Syncing remote issues (%1)...").arg(app.currentFilterTitle)
                        : app.issueTracker.lastStatusMessage
                }

                Button {
                    text: qsTr("↻ Sync")
                    enabled: !app.issueTracker.syncing
                    implicitHeight: 22
                    font.pixelSize: 11
                    onClicked: app.syncCurrentList()
                }
            }
        }

        // Sub-status filter bar: the statuses of this view
        TabBar {
            id: statusSubBar
            Layout.fillWidth: true
            currentIndex: 0
            readonly property var statuses: listRoot.taskView === 1 ? ["", "done", "canceled"]
                : (listRoot.taskView === 2 ? ["", "review", "waiting"]
                : (listRoot.taskView === 3 ? ["", "blocked", "paused"] : ["", "todo", "in_progress"]))
            onCurrentIndexChanged: {
                if (listRoot.proxyModel) listRoot.proxyModel.statusFilter = statuses[currentIndex] || ""
            }

            Repeater {
                model: listRoot.taskView === 1 ? [qsTr("All"), qsTr("Done"), qsTr("Canceled / Rejected")]
                    : (listRoot.taskView === 2 ? [qsTr("All"), qsTr("In Review"), qsTr("Waiting for Reply")]
                    : (listRoot.taskView === 3 ? [qsTr("All"), qsTr("Blocked"), qsTr("Paused")]
                    : [qsTr("All"), qsTr("To-Do"), qsTr("In Progress")]))

                TabButton {
                    required property string modelData
                    text: modelData
                    font.pixelSize: 12
                }
            }
        }

        // Smart Due Filters (All / Overdue / Today / This Week)
        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: 8
            Layout.rightMargin: 8
            Layout.topMargin: 2
            Layout.bottomMargin: 2
            visible: !listRoot.isDoneList
            spacing: 6

            Label {
                text: qsTr("Due:")
                font.pixelSize: 11
                font.bold: true
                opacity: 0.7
            }

            ButtonGroup { id: dueGroup }

            Button {
                text: qsTr("All")
                checkable: true
                checked: listRoot.proxyModel ? (listRoot.proxyModel.dueFilter === "" || listRoot.proxyModel.dueFilter === "all") : true
                ButtonGroup.group: dueGroup
                font.pixelSize: 11
                implicitHeight: 22
                padding: 4
                onClicked: if (listRoot.proxyModel) listRoot.proxyModel.dueFilter = ""
            }

            Button {
                text: "⏰ " + qsTr("Overdue")
                checkable: true
                checked: listRoot.proxyModel ? listRoot.proxyModel.dueFilter === "overdue" : false
                ButtonGroup.group: dueGroup
                font.pixelSize: 11
                implicitHeight: 22
                padding: 4
                contentItem: Text {
                    text: parent.text
                    font.pixelSize: 11
                    font.bold: parent.checked
                    color: parent.checked ? "#e74c3c" : palette.windowText
                }
                onClicked: if (listRoot.proxyModel) listRoot.proxyModel.dueFilter = "overdue"
            }

            Button {
                text: "📅 " + qsTr("Today")
                checkable: true
                checked: listRoot.proxyModel ? listRoot.proxyModel.dueFilter === "today" : false
                ButtonGroup.group: dueGroup
                font.pixelSize: 11
                implicitHeight: 22
                padding: 4
                contentItem: Text {
                    text: parent.text
                    font.pixelSize: 11
                    font.bold: parent.checked
                    color: parent.checked ? "#e67e22" : palette.windowText
                }
                onClicked: if (listRoot.proxyModel) listRoot.proxyModel.dueFilter = "today"
            }

            Button {
                text: "🗓 " + qsTr("This Week")
                checkable: true
                checked: listRoot.proxyModel ? listRoot.proxyModel.dueFilter === "week" : false
                ButtonGroup.group: dueGroup
                font.pixelSize: 11
                implicitHeight: 22
                padding: 4
                contentItem: Text {
                    text: parent.text
                    font.pixelSize: 11
                    font.bold: parent.checked
                    color: parent.checked ? "#2980b9" : palette.windowText
                }
                onClicked: if (listRoot.proxyModel) listRoot.proxyModel.dueFilter = "week"
            }

            Item { Layout.fillWidth: true }

            // Order of the tasks (all views share it; app.settings keeps it for the GUI and the TUI).
            ComboBox {
                id: sortCombo
                objectName: "taskSortCombo"
                readonly property var keys: ["", "tracker", "key", "status", "priority", "due", "title", "type"]
                implicitWidth: 150
                font.pixelSize: 11
                model: [qsTr("Manual order"), qsTr("By tracker"), qsTr("By number"), qsTr("By status"),
                        qsTr("By priority"), qsTr("By due date"), qsTr("By title"), qsTr("By type")]
                currentIndex: Math.max(0, keys.indexOf(app.settings.taskSortKey))
                onActivated: function(idx) { app.settings.taskSortKey = keys[idx] }
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Sort tasks")
            }

            Button {
                objectName: "taskSortDirectionButton"
                visible: app.settings.taskSortKey !== ""
                text: app.settings.taskSortDescending ? "↓" : "↑"
                font.pixelSize: 11
                implicitHeight: 22
                implicitWidth: 26
                padding: 2
                onClicked: app.settings.taskSortDescending = !app.settings.taskSortDescending
                ToolTip.visible: hovered
                ToolTip.text: app.settings.taskSortDescending ? qsTr("Descending") : qsTr("Ascending")
            }

            // Tracker issue type (Bug, Story, a Redmine tracker, Merge request...), when the tasks have any.
            ComboBox {
                id: issueTypeCombo
                objectName: "issueTypeFilterCombo"
                property var types: []
                function refreshTypes() {
                    types = (typeof app !== "undefined" && app && app.availableIssueTypes) ? app.availableIssueTypes() : []
                }
                visible: types.length > 0
                implicitWidth: 150
                font.pixelSize: 11
                model: [qsTr("All types")].concat(types)
                currentIndex: {
                    const f = listRoot.proxyModel ? listRoot.proxyModel.issueTypeFilter : ""
                    if (f === "") return 0
                    const i = types.findIndex(t => t.toLowerCase() === f)
                    return i >= 0 ? i + 1 : 0
                }
                onActivated: function(idx) {
                    if (listRoot.proxyModel) listRoot.proxyModel.issueTypeFilter = idx > 0 ? types[idx - 1] : ""
                }
                Component.onCompleted: refreshTypes()
                Connections {
                    target: typeof app !== "undefined" ? app : null
                    function onCurrentListChanged() { issueTypeCombo.refreshTypes() }
                    function onTotalTodoCountChanged() { issueTypeCombo.refreshTypes() }
                }
            }
        }

        ToolBar {
            Layout.fillWidth: true
            visible: listRoot.showFilter
            RowLayout {
                anchors.fill: parent
                anchors.margins: 4
                TextField {
                    id: filterField
                    Layout.fillWidth: true
                    placeholderText: qsTr("Filter by word, +project, @context, priority:a-c, type:bug...")
                    text: listRoot.proxyModel ? listRoot.proxyModel.filterQuery : ""
                    onTextChanged: {
                        if (listRoot.proxyModel) {
                            listRoot.proxyModel.filterQuery = text
                        }
                    }
                    Keys.onReturnPressed: function(event) { event.accepted = true }
                    Keys.onEnterPressed: function(event) { event.accepted = true }
                }
                ToolButton {
                    text: "✕"
                    visible: filterField.text.length > 0
                    onClicked: filterField.text = ""
                }
            }
        }

        ListView {
            id: tasksView
            objectName: ["todoTasksView", "doneTasksView", "waitingTasksView", "onHoldTasksView"][listRoot.taskView]
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            focus: true
            keyNavigationEnabled: true
            model: listRoot.proxyModel
            spacing: 2

            onActiveFocusChanged: {
                if (activeFocus && !listRoot.isDoneList && listRoot.proxyModel && app.activeTodoRow >= 0) {
                    const proxyRow = listRoot.proxyModel.mapFromSourceRow(app.activeTodoRow)
                    if (proxyRow >= 0 && proxyRow < tasksView.count) {
                        tasksView.currentIndex = proxyRow
                    }
                }
            }

            Keys.onReturnPressed: function(event) {
                if (listRoot.openSelectedTaskDetails()) {
                    event.accepted = true
                }
            }
            Keys.onEnterPressed: function(event) {
                if (listRoot.openSelectedTaskDetails()) {
                    event.accepted = true
                }
            }

            delegate: TaskRowDelegate {
                width: tasksView.width
                totalCount: tasksView.count
                taskView: listRoot.taskView
                reorderEnabled: listRoot.proxyModel ? listRoot.proxyModel.sortKey === "" : true
                isSelectedActive: (!listRoot.isDoneList
                    && listRoot.proxyModel.mapToSourceRow(index) === app.activeTodoRow)
                    || (listRoot.isDoneList && tasksView.currentIndex === index)
                onRowClicked: {
                    tasksView.currentIndex = index
                    tasksView.forceActiveFocus()
                    if (!listRoot.isDoneList) {
                        listRoot.activateRowAfterClick(listRoot.proxyModel.mapToSourceRow(index))
                    }
                    app.markTaskViewed(listRoot.taskView, index)
                }
                onMoveRequested: function(fromRow, toRow) {
                    app.moveTaskRow(listRoot.taskView, fromRow, toRow)
                }
                onFilterTagClicked: function(tagFilter) {
                    filterField.text = tagFilter
                    if (listRoot.proxyModel) {
                        listRoot.proxyModel.filterQuery = tagFilter
                    }
                }
                onDetailsRequested: {
                    // Second click of a double-click: keep the active task (and a running timer).
                    pendingActivation.stop()
                    app.markTaskViewed(listRoot.taskView, index)
                    const webUrl = app.getTaskBrowserUrl(listId, remoteKey, description).toString()
                    taskDetailsDialog.openForTask(
                        listRoot.taskView,
                        index,
                        remoteKey !== "" ? remoteKey : description,
                        taskStatus,
                        details,
                        comments,
                        webUrl,
                        priorityString,
                        dueDateString
                    )
                }
            }

            Label {
                anchors.centerIn: parent
                visible: tasksView.count === 0
                text: listRoot.isDoneList
                    ? qsTr("No completed or canceled tasks in this view.")
                    : (listRoot.taskView === 2 ? qsTr("No tasks waiting for review or a reply.")
                    : (listRoot.taskView === 3 ? qsTr("No blocked or paused tasks.")
                    : qsTr("No tasks in this status view.")))
                opacity: 0.6
            }
        }

        Pane {
            Layout.fillWidth: true
            visible: listRoot.showAddEntry
            padding: 8

            RowLayout {
                anchors.fill: parent
                spacing: 6

                TextField {
                    id: newTaskField
                    Layout.fillWidth: true
                    placeholderText: qsTr("Add new task (e.g. (A) Write code +Project @context duration:25m)...")
                    onAccepted: {
                        if (text.trim() !== "") {
                            app.addNewTask(text)
                            text = ""
                        }
                    }
                    Keys.onReturnPressed: function(event) {
                        accepted()
                        event.accepted = true
                    }
                    Keys.onEnterPressed: function(event) {
                        accepted()
                        event.accepted = true
                    }
                }

                Button {
                    text: "+"
                    enabled: newTaskField.text.trim() !== ""
                    onClicked: {
                        app.addNewTask(newTaskField.text)
                        newTaskField.text = ""
                    }
                }
            }
        }
    }

    TaskDetailsDialog {
        id: taskDetailsDialog
        objectName: ["todoTaskDetailsDialog", "doneTaskDetailsDialog", "waitingTaskDetailsDialog", "onHoldTaskDetailsDialog"][listRoot.taskView]
    }
}
