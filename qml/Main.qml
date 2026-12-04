import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "pages"
import "dialogs"
import "components"

ApplicationWindow {
    id: rootWindow
    width: app.settings.windowWidth
    height: app.settings.windowHeight
    minimumWidth: 320
    minimumHeight: 420
    visible: !app.settings.startInTray
    title: app.showingOverview ? qsTr("Go for It Qt — Lists") : (app.currentFilterTitle + " — Go for It Qt")

    property int currentActivityTab: 0 // 0: To-Do, 1: Timer, 2: Waiting, 3: On Hold, 4: Done, 5: Reports
    property bool showFilterBar: false
    property bool forceQuit: false

    palette.window: app.settings.useDarkTheme ? "#232629" : "#eff0f1"
    palette.windowText: app.settings.useDarkTheme ? "#eff0f1" : "#232629"
    palette.base: app.settings.useDarkTheme ? "#1b1e20" : "#ffffff"
    palette.alternateBase: app.settings.useDarkTheme ? "#2a2e32" : "#f7f7f7"
    palette.text: app.settings.useDarkTheme ? "#eff0f1" : "#232629"
    palette.button: app.settings.useDarkTheme ? "#31363b" : "#fcfcfc"
    palette.buttonText: app.settings.useDarkTheme ? "#eff0f1" : "#232629"
    palette.highlight: "#3daee9"
    palette.highlightedText: "#ffffff"

    function persistGeometry() {
        app.persistMainWindowGeometry(rootWindow)
    }

    // Wayland + KWin: restore the position and keep saving it (see AppController::mainWindowShown).
    onVisibleChanged: {
        if (visible) app.mainWindowShown(rootWindow)
        else app.mainWindowHidden()
    }

    function toggleMiniPlayer() {
        if (miniPlayerWindow.visible) {
            miniPlayerWindow.hide()
        } else {
            miniPlayerWindow.show()
            miniPlayerWindow.raise()
            miniPlayerWindow.requestActivate()
            if (typeof app !== "undefined" && app && app.configureMiniPlayerWindow) {
                app.configureMiniPlayerWindow(miniPlayerWindow, miniPlayerWindow.alwaysOnTop)
            }
        }
    }

    function allListIds() {
        let ids = []
        for (let i = 0; i < app.listManager.count; ++i) {
            ids.push(app.listManager.entryAt(i).id)
        }
        return ids
    }

    // Ids of the lists the task view currently shows (the "All Lists" view has no explicit ids).
    function shownListIds() {
        if (app.isMultiListView) {
            return app.activeListIds.length === 0 ? allListIds() : app.activeListIds
        }
        return app.currentListId !== "" ? [app.currentListId] : []
    }

    function toggleListInView(listId) {
        let ids = shownListIds().slice()
        const pos = ids.indexOf(listId)
        if (pos === -1) {
            ids.push(listId)
        } else if (ids.length > 1) {
            ids.splice(pos, 1)
        } else {
            return // keep at least one list
        }
        const all = allListIds()
        ids = all.filter(function(id) { return ids.indexOf(id) !== -1 })
        if (ids.length === all.length && all.length > 1) {
            app.showAllLists()
        } else {
            app.setMultiListFilter(ids)
        }
    }

    function showRemoteTrackerLists() {
        let trackerIds = []
        for (let i = 0; i < app.listManager.count; ++i) {
            const entry = app.listManager.entryAt(i)
            if (entry.provider !== "SQLite" && entry.provider !== "Todo.txt") {
                trackerIds.push(entry.id)
            }
        }
        if (trackerIds.length > 0) {
            app.setMultiListFilter(trackerIds)
        }
    }

    onWidthChanged: if (visible) app.settings.windowWidth = width
    onHeightChanged: if (visible) app.settings.windowHeight = height

    Component.onCompleted: {
        if (rootWindow.visible) app.mainWindowShown(rootWindow)
        if (app.settings.windowX >= 0 && app.settings.windowY >= 0) {
            rootWindow.x = app.settings.windowX
            rootWindow.y = app.settings.windowY
        }
        if (app.settings.startInTray) {
            rootWindow.hide()
        } else if (app.settings.startMinimized) {
            rootWindow.showMinimized()
        }
        if (typeof showAboutOnStart !== "undefined" && showAboutOnStart) {
            aboutDialog.open()
        }
    }

    Component.onDestruction: {
        rootWindow.persistGeometry()
    }

    onClosing: function(close) {
        rootWindow.persistGeometry()
        // A running timer or an open mini player must survive closing the main window.
        if (!rootWindow.forceQuit && (app.timer.running || miniPlayerWindow.visible)) {
            close.accepted = false
            rootWindow.hide()
        }
    }

    Connections {
        target: app
        function onShowWindowRequested() {
            rootWindow.show()
            rootWindow.raise()
            rootWindow.requestActivate()
        }
        function onToggleMiniPlayerRequested() {
            rootWindow.toggleMiniPlayer()
        }
        function onQuitRequested() {
            rootWindow.persistGeometry()
            rootWindow.forceQuit = true
            app.timer.stop()
            Qt.quit()
        }
    }

    // Dynamic Configurable Shortcuts
    Shortcut {
        sequence: "Ctrl+M"
        onActivated: rootWindow.toggleMiniPlayer()
    }
    Shortcut {
        id: filterShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["filter"] !== undefined) ? app.shortcuts.shortcutMap["filter"] : app.shortcuts.shortcutFor("filter")
        onActivated: rootWindow.showFilterBar = !rootWindow.showFilterBar
    }
    Shortcut {
        id: sortShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["sort"] !== undefined) ? app.shortcuts.shortcutMap["sort"] : app.shortcuts.shortcutFor("sort")
        onActivated: app.sortAllTasks()
    }
    Shortcut {
        id: addNewShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["add-new"] !== undefined) ? app.shortcuts.shortcutMap["add-new"] : app.shortcuts.shortcutFor("add-new")
        onActivated: {
            if (app.showingOverview) {
                selectionPage.openNewListDialog()
            } else {
                rootWindow.currentActivityTab = 0
                taskListPage.focusNewTaskInput()
            }
        }
    }
    Shortcut {
        id: toggleTimerShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["toggle-timer"] !== undefined) ? app.shortcuts.shortcutMap["toggle-timer"] : app.shortcuts.shortcutFor("toggle-timer")
        onActivated: app.timer.toggleRunning()
    }
    Shortcut {
        id: skipShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["skip"] !== undefined) ? app.shortcuts.shortcutMap["skip"] : app.shortcuts.shortcutFor("skip")
        onActivated: app.timer.skipIteration()
    }
    Shortcut {
        id: markTaskDoneShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["mark-task-done"] !== undefined) ? app.shortcuts.shortcutMap["mark-task-done"] : app.shortcuts.shortcutFor("mark-task-done")
        onActivated: app.markActiveTaskDone()
    }
    Shortcut {
        id: nextTaskShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["next-task"] !== undefined) ? app.shortcuts.shortcutMap["next-task"] : app.shortcuts.shortcutFor("next-task")
        onActivated: app.switchToNextTask()
    }
    Shortcut {
        id: prevTaskShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["prev-task"] !== undefined) ? app.shortcuts.shortcutMap["prev-task"] : app.shortcuts.shortcutFor("prev-task")
        onActivated: app.switchToPreviousTask()
    }
    Shortcut {
        id: moveRowUpShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["move-row-up"] !== undefined) ? app.shortcuts.shortcutMap["move-row-up"] : app.shortcuts.shortcutFor("move-row-up")
        onActivated: {
            if (!app.showingOverview && rootWindow.currentActivityTab === 0) {
                app.moveActiveTaskByOffset(-1)
            }
        }
    }
    Shortcut {
        id: moveRowDownShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["move-row-down"] !== undefined) ? app.shortcuts.shortcutMap["move-row-down"] : app.shortcuts.shortcutFor("move-row-down")
        onActivated: {
            if (!app.showingOverview && rootWindow.currentActivityTab === 0) {
                app.moveActiveTaskByOffset(1)
            }
        }
    }
    Shortcut {
        id: cyclePageShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["cycle-page"] !== undefined) ? app.shortcuts.shortcutMap["cycle-page"] : app.shortcuts.shortcutFor("cycle-page")
        onActivated: {
            if (app.showingOverview) {
                app.showingOverview = false
            } else if (rootWindow.currentActivityTab < 4) {
                rootWindow.currentActivityTab += 1
            }
        }
    }
    Shortcut {
        id: cyclePageReverseShortcut
        sequence: (app.shortcuts.shortcutMap && app.shortcuts.shortcutMap["cycle-page-reverse"] !== undefined) ? app.shortcuts.shortcutMap["cycle-page-reverse"] : app.shortcuts.shortcutFor("cycle-page-reverse")
        onActivated: {
            if (!app.showingOverview) {
                if (rootWindow.currentActivityTab > 0) {
                    rootWindow.currentActivityTab -= 1
                } else {
                    app.showingOverview = true
                }
            }
        }
    }
    Shortcut {
        sequence: "Ctrl+Q"
        onActivated: {
            rootWindow.persistGeometry()
            rootWindow.forceQuit = true
            app.timer.stop()
            Qt.quit()
        }
    }

    Connections {
        target: app.shortcuts
        function onShortcutsChanged() {
            filterShortcut.sequence = app.shortcuts.shortcutFor("filter")
            sortShortcut.sequence = app.shortcuts.shortcutFor("sort")
            addNewShortcut.sequence = app.shortcuts.shortcutFor("add-new")
            toggleTimerShortcut.sequence = app.shortcuts.shortcutFor("toggle-timer")
            skipShortcut.sequence = app.shortcuts.shortcutFor("skip")
            markTaskDoneShortcut.sequence = app.shortcuts.shortcutFor("mark-task-done")
            nextTaskShortcut.sequence = app.shortcuts.shortcutFor("next-task")
            prevTaskShortcut.sequence = app.shortcuts.shortcutFor("prev-task")
            moveRowUpShortcut.sequence = app.shortcuts.shortcutFor("move-row-up")
            moveRowDownShortcut.sequence = app.shortcuts.shortcutFor("move-row-down")
            cyclePageShortcut.sequence = app.shortcuts.shortcutFor("cycle-page")
            cyclePageReverseShortcut.sequence = app.shortcuts.shortcutFor("cycle-page-reverse")
        }
    }

    header: ToolBar {
        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 6
            anchors.rightMargin: 6
            spacing: 8

            ToolButton {
                id: overviewSwitchBtn
                visible: app.showingOverview
                text: "→"
                font.pixelSize: app.settings.useSmallToolbarIcons ? 13 : 16
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Go back to the to-do list")
                enabled: app.currentListId !== ""
                onClicked: app.showingOverview = false
            }

            // Current list / view; opens the list switcher so changing lists needs no trip
            // through the overview page.
            ToolButton {
                id: listSwitcherButton
                objectName: "listSwitcherButton"
                visible: !app.showingOverview
                Layout.maximumWidth: 200
                font.pixelSize: app.settings.useSmallToolbarIcons ? 12 : 14
                text: app.currentFilterTitle + " ▾"
                contentItem: Label {
                    text: listSwitcherButton.text
                    font: listSwitcherButton.font
                    elide: Text.ElideMiddle
                    verticalAlignment: Text.AlignVCenter
                }
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Switch list")
                onClicked: listSwitcherMenu.open()

                Menu {
                    id: listSwitcherMenu
                    objectName: "listSwitcherMenu"
                    y: parent.height

                    MenuItem {
                        text: "🌐 " + qsTr("All Lists (Unified)")
                        onTriggered: app.showAllLists()
                    }
                    MenuItem {
                        text: "💻 " + qsTr("Local Lists Only")
                        onTriggered: app.showProviderLists("SQLite")
                    }
                    MenuItem {
                        text: "☁️ " + qsTr("Remote Trackers Only")
                        onTriggered: rootWindow.showRemoteTrackerLists()
                    }
                    MenuSeparator {}
                    // Clicking a list opens it alone; its checkbox adds it to / removes it from the
                    // lists shown together, and keeps the menu open for further choices.
                    Repeater {
                        model: app.listManager
                        MenuItem {
                            id: listSwitcherItem
                            required property string listId
                            required property string name
                            required property string provider
                            objectName: "listSwitcherItem_" + listId
                            readonly property bool current: !app.isMultiListView && app.currentListId === listId
                            readonly property bool shown: rootWindow.shownListIds().indexOf(listId) !== -1
                            text: name + " (" + provider + ")"
                            font.bold: current
                            contentItem: RowLayout {
                                spacing: 6
                                CheckBox {
                                    id: listSwitcherCheck
                                    objectName: "listSwitcherCheck_" + listSwitcherItem.listId
                                    padding: 0
                                    checked: listSwitcherItem.shown
                                    ToolTip.visible: hovered
                                    ToolTip.text: qsTr("Select to view together with other lists")
                                    onClicked: {
                                        rootWindow.toggleListInView(listSwitcherItem.listId)
                                        checked = Qt.binding(function() { return listSwitcherItem.shown })
                                    }
                                }
                                Label {
                                    Layout.fillWidth: true
                                    text: listSwitcherItem.text
                                    font: listSwitcherItem.font
                                    elide: Text.ElideRight
                                    verticalAlignment: Text.AlignVCenter
                                }
                            }
                            onTriggered: app.selectListById(listId)
                        }
                    }
                    MenuSeparator {}
                    MenuItem {
                        objectName: "listSwitcherManage"
                        text: "⚙ " + qsTr("Manage lists…")
                        onTriggered: app.showingOverview = true
                    }
                }
            }

            Item { id: switcherLeftSpacer; Layout.fillWidth: true }

            Label {
                visible: app.showingOverview
                text: qsTr("Lists")
                font.bold: true
                font.pixelSize: 16
            }

            TabBar {
                id: viewSwitcher
                objectName: "viewSwitcher"
                visible: !app.showingOverview
                currentIndex: rootWindow.currentActivityTab
                onCurrentIndexChanged: rootWindow.currentActivityTab = currentIndex

                // Icons when chosen in the settings, or when the text labels do not fit the toolbar (six tabs
                // in a narrow window). The tab bar and the spacers around it share the free width whichever
                // labels are shown, so the comparison does not flip back and forth.
                readonly property bool icons: app.settings.switcherUseIcons
                    || textLabelsWidth > switcherLeftSpacer.width + viewSwitcher.width + switcherSpacer.width
                readonly property real textLabelsWidth: {
                    let total = 0
                    for (let i = 0; i < 6; ++i) {
                        total += switcherFontMetrics.advanceWidth(tabLabel(i, false))
                            + firstSwitcherTab.leftPadding + firstSwitcherTab.rightPadding + 16
                    }
                    return total
                }
                function withCount(base, count) {
                    return count > 0 ? base + " (" + count + ")" : base
                }
                function tabLabel(index, iconMode) {
                    switch (index) {
                    case 0: {
                        const base = iconMode ? "📋" : qsTr("To-Do")
                        if (app.totalTodoCount > 0 && app.unviewedTodoCount > 0) {
                            return base + " (" + app.unviewedTodoCount + "/" + app.totalTodoCount + ")"
                        }
                        return withCount(base, app.totalTodoCount)
                    }
                    case 1: return iconMode ? "⏱" : qsTr("Timer")
                    case 2: return withCount(iconMode ? "⏳" : qsTr("Waiting"), app.waitingProxyModel.count)
                    case 3: return withCount(iconMode ? "⏸" : qsTr("On Hold"), app.onHoldProxyModel.count)
                    case 4: return iconMode ? "✓" : qsTr("Done")
                    default: return iconMode ? "📊" : qsTr("Reports")
                    }
                }

                FontMetrics {
                    id: switcherFontMetrics
                    font: firstSwitcherTab.font
                }

                TabButton {
                    id: firstSwitcherTab
                    text: viewSwitcher.tabLabel(0, viewSwitcher.icons)
                    ToolTip.visible: hovered
                    ToolTip.text: app.unviewedTodoCount > 0
                        ? (qsTr("To-Do") + " (" + app.unviewedTodoCount + " " + qsTr("unread") + " / " + app.totalTodoCount + " " + qsTr("total") + ")")
                        : (app.totalTodoCount > 0 ? (qsTr("To-Do") + " (" + app.totalTodoCount + ")") : qsTr("To-Do"))
                    width: implicitWidth + 16
                }
                TabButton {
                    text: viewSwitcher.tabLabel(1, viewSwitcher.icons)
                    ToolTip.visible: hovered && viewSwitcher.icons
                    ToolTip.text: qsTr("Timer")
                    width: implicitWidth + 16
                }
                TabButton {
                    text: viewSwitcher.tabLabel(2, viewSwitcher.icons)
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Waiting for review or a reply")
                    width: implicitWidth + 16
                }
                TabButton {
                    text: viewSwitcher.tabLabel(3, viewSwitcher.icons)
                    ToolTip.visible: hovered
                    ToolTip.text: qsTr("Blocked or paused tasks")
                    width: implicitWidth + 16
                }
                TabButton {
                    text: viewSwitcher.tabLabel(4, viewSwitcher.icons)
                    ToolTip.visible: hovered && viewSwitcher.icons
                    ToolTip.text: qsTr("Done")
                    width: implicitWidth + 16
                }
                TabButton {
                    text: viewSwitcher.tabLabel(5, viewSwitcher.icons)
                    ToolTip.visible: hovered && viewSwitcher.icons
                    ToolTip.text: qsTr("Productivity Dashboard & Reports")
                    width: implicitWidth + 16
                }
            }

            Item { id: switcherSpacer; Layout.fillWidth: true }

            ToolButton {
                visible: !app.showingOverview && app.isCurrentListRemote
                enabled: !app.issueTracker.syncing
                text: app.issueTracker.syncing ? "⏳" : "↻"
                font.pixelSize: app.settings.useSmallToolbarIcons ? 13 : 16
                ToolTip.visible: hovered
                ToolTip.text: app.issueTracker.lastStatusMessage !== ""
                    ? (qsTr("Sync issues (%1)").arg(app.issueTracker.lastStatusMessage))
                    : qsTr("Sync remote issues")
                onClicked: app.syncCurrentList()
            }

            ToolButton {
                objectName: "pendingChangesButton"
                visible: app.pendingRemoteCount > 0
                text: "⇡ " + app.pendingRemoteCount
                font.pixelSize: app.settings.useSmallToolbarIcons ? 12 : 14
                ToolTip.visible: hovered
                ToolTip.text: qsTr("%1 changes are waiting for the tracker").arg(app.pendingRemoteCount)
                onClicked: pendingChangesDialog.open()
            }

            ToolButton {
                visible: !app.showingOverview
                text: "🗗"
                font.pixelSize: app.settings.useSmallToolbarIcons ? 13 : 16
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Always on Top Mini-Player (Ctrl+M)")
                onClicked: rootWindow.toggleMiniPlayer()
            }

            ToolButton {
                text: "☰"
                font.pixelSize: app.settings.useSmallToolbarIcons ? 13 : 16
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Menu")
                onClicked: mainMenu.open()

                Menu {
                    id: mainMenu
                    y: parent.height

                    MenuItem {
                        contentItem: RowLayout {
                            spacing: 4
                            Button {
                                Layout.fillWidth: true
                                text: "🔍 " + (rootWindow.showFilterBar ? qsTr("Hide Filter") : qsTr("Filter"))
                                enabled: !app.showingOverview && rootWindow.currentActivityTab !== 1
                                onClicked: {
                                    rootWindow.showFilterBar = !rootWindow.showFilterBar
                                    mainMenu.close()
                                }
                            }
                            Button {
                                Layout.fillWidth: true
                                text: app.settings.muteSounds ? "🔇 " + qsTr("Unmute") : "🔊 " + qsTr("Mute")
                                onClicked: app.settings.muteSounds = !app.settings.muteSounds
                            }
                        }
                    }

                    MenuSeparator {
                        visible: !app.showingOverview && rootWindow.currentActivityTab !== 1
                    }
                    MenuItem {
                        visible: !app.showingOverview && rootWindow.currentActivityTab !== 1
                        text: qsTr("Sort Tasks")
                        onTriggered: app.sortAllTasks()
                    }
                    MenuItem {
                        visible: !app.showingOverview && rootWindow.currentActivityTab !== 1
                        text: qsTr("Clear Done List")
                        onTriggered: app.clearDoneTasks()
                    }
                    MenuItem {
                        text: "🗗 " + qsTr("Always on Top Mini-Player") + " (Ctrl+M)"
                        onTriggered: rootWindow.toggleMiniPlayer()
                    }
                    MenuSeparator {}
                    MenuItem {
                        text: qsTr("📊 Productivity Dashboard & Reports")
                        onTriggered: {
                            app.showingOverview = false
                            rootWindow.currentActivityTab = 5
                        }
                    }
                    MenuItem {
                        text: qsTr("Settings")
                        onTriggered: settingsDialog.open()
                    }
                    MenuItem {
                        text: qsTr("Contribute / Donate")
                        onTriggered: contributeDialog.open()
                    }
                    MenuItem {
                        text: qsTr("About")
                        onTriggered: aboutDialog.open()
                    }
                }
            }
        }
    }

    StackLayout {
        anchors.fill: parent
        currentIndex: app.showingOverview ? 0 : 1

        SelectionPage {
            id: selectionPage
        }

        TaskListPage {
            id: taskListPage
            currentTab: rootWindow.currentActivityTab
            filterVisible: rootWindow.showFilterBar
            onCurrentTabRequested: function(tabIndex) {
                rootWindow.currentActivityTab = tabIndex
            }
        }
    }

    SettingsDialog {
        id: settingsDialog
    }

    ContributeDialog {
        id: contributeDialog
    }

    AboutDialog {
        id: aboutDialog
    }

    PendingChangesDialog {
        id: pendingChangesDialog
    }

    MiniPlayerWindow {
        id: miniPlayerWindow
        onVisibleChanged: {
            if (typeof app !== "undefined" && app && app.setMiniPlayerVisible) {
                app.setMiniPlayerVisible(miniPlayerWindow.visible)
            }
        }
    }
}
