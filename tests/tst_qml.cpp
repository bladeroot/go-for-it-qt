#include "TestSupport.h"
#include "core/ActivityLog.h"
#include "core/AmbientSoundService.h"
#include "core/AnalyticsService.h"
#include "core/AppController.h"
#include "core/CredentialStore.h"
#include "core/DesktopIntegration.h"
#include "core/IssueTrackerService.h"
#include "core/NotificationService.h"
#include "core/Schedule.h"
#include "core/ShortcutManager.h"
#include "core/SystemHookService.h"
#include "todotxt/TaskFilterProxyModel.h"
#include "todotxt/TaskManager.h"
#include "todotxt/TaskStoreModel.h"
#include "todotxt/TxtTask.h"

#include <QAction>
#include <QDBusConnection>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QScopeGuard>
#include <QScreen>
#include <QStyleHints>
#include <QGuiApplication>
#include <QObject>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSqlQuery>
#include <QString>
#include <QStringList>
#include <QStringLiteral>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimeZone>
#include <QUrl>
#include <QWindow>
#include <QtTest>

using namespace gofi;

class TestQml : public QObject {
    Q_OBJECT

private:
    TestSandbox m_testSandbox;

private slots:
    void initTestCase() {
        QVERIFY(m_testSandbox.init());
        QSettings probe(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("go-for-it"));
        QVERIFY(probe.fileName().startsWith(m_testSandbox.path()));
    }

    void cleanupTestCase() {
        if (m_testSandbox.isValid()) {
            m_testSandbox.remove();
        }
    }

    void cleanup() {
        DatabaseManager::instance().close();
        SystemHookService::setSystemIntegrationEnabled(false);
    }

    // KB-57: the FileDialog handlers in DashboardView.qml (CSV and PDF export) and
    // TaskDetailsDialog.qml (open Markdown file) turn the selected file URL into a path with
    // `selectedFile.toString()` and strip "file://". QML's url-to-string keeps reserved
    // characters percent-encoded ('#' -> %23, '%' -> %25, '?' -> %3F; spaces and Cyrillic are
    // decoded), so for a file like "Report #3.csv" or "100% done.md" the CSV/PDF export
    // silently writes "Report %233.csv" next to it and the Markdown file cannot be opened.
    // The test runs the real conversion code taken from the built QML files.
    void testFileDialogPathConversionKeepsReservedCharacters() {
        const QString qmlRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/");
        struct Site { QString file; QString endMarker; };
        const QList<Site> sites = {
            {QStringLiteral("dialogs/TaskDetailsDialog.qml"), QStringLiteral("const content")},
            {QStringLiteral("components/DashboardView.qml"), QStringLiteral("if (app.analytics")}
        };
        const QString target = m_testSandbox.filePath(QStringLiteral("kb57 Report #3 100%.md"));
        {
            QFile f(target);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("# KB57\n");
        }

        QQmlEngine engine;
        QStringList wrong;
        for (const Site& site : sites) {
            QFile qf(qmlRoot + site.file);
            QVERIFY2(qf.open(QIODevice::ReadOnly), qPrintable(qf.fileName()));
            const QString src = QString::fromUtf8(qf.readAll());
            const int start = src.indexOf(QStringLiteral("let path = selectedFile.toString()"));
            QVERIFY2(start >= 0, qPrintable(site.file));
            const int end = src.indexOf(site.endMarker, start);
            QVERIFY2(end > start, qPrintable(site.file));
            const QString snippet = src.mid(start, end - start);

            QQmlComponent comp(&engine);
            comp.setData(QStringLiteral("import QtQml\nQtObject { property url selectedFile\n"
                                        "function convert() { %1\n return path } }").arg(snippet).toUtf8(),
                         QUrl(QStringLiteral("file:///kb57.qml")));
            std::unique_ptr<QObject> obj(comp.create());
            QVERIFY2(obj, qPrintable(comp.errorString()));
            obj->setProperty("selectedFile", QUrl::fromLocalFile(target));
            QVariant result;
            QVERIFY(QMetaObject::invokeMethod(obj.get(), "convert", Q_RETURN_ARG(QVariant, result)));
            if (result.toString() != target) wrong << site.file + QStringLiteral(" -> ") + result.toString();
        }
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QStringLiteral(" | "))));
    }


    // KB-58: DashboardView declares `stats`/`heatmap` as bindings on app.currentListId, but
    // Component.onCompleted calls reloadData(), which *assigns* both properties and so removes
    // the bindings. The view lives permanently in TaskListPage's StackLayout, and it reloads
    // only on period-tab changes and timerStopped, so after switching to another list the
    // header says "in <new list>" (bound to app.currentFilterTitle) while all numbers, the
    // breakdowns and the heatmap still belong to the previous list - until the next timer
    // stop or tab click. The test loads the real built DashboardView.qml with a real
    // AppController as `app`.
    void testDashboardFollowsCurrentListChange() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb58.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listA = controller.listManager()->addList(QStringLiteral("KB58 List A"));
        const QString listB = controller.listManager()->addList(QStringLiteral("KB58 List B"));
        QVERIFY(!listA.isEmpty() && !listB.isEmpty());
        const QDateTime now = QDateTime(QDate::currentDate(), QTime(12, 0, 0), QTimeZone::systemTimeZone()).toUTC();
        QVERIFY(DatabaseManager::instance().insertActivityLog(listA, QStringLiteral("KB58 List A"), -1, QString(),
                QStringLiteral("KB58 a"), now.addSecs(-700), 600, now.addSecs(-100), false, false) > 0);
        QVERIFY(DatabaseManager::instance().insertActivityLog(listB, QStringLiteral("KB58 List B"), -1, QString(),
                QStringLiteral("KB58 b"), now.addSecs(-3700), 3000, now.addSecs(-700), false, false) > 0);
        controller.selectListById(listA);
        QCOMPARE(controller.currentListId(), listA);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString qmlFile = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/components/DashboardView.qml");
        QVERIFY(QFile::exists(qmlFile));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlFile));
        std::unique_ptr<QObject> view(comp.create());
        QVERIFY2(view, qPrintable(comp.errorString()));

        const auto totalOf = [&view]() {
            return view->property("stats").toMap().value(QStringLiteral("totalSeconds")).toDouble();
        };
        QCOMPARE(totalOf(), 600.0);

        controller.selectListById(listB);
        QCOMPARE(controller.currentListId(), listB);
        QCoreApplication::processEvents();
        QCOMPARE(totalOf(), 3000.0);
        view.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-66: in a multi-list view ("All Lists", a provider group, a custom multi-list filter)
    // AppController keeps m_currentListId of the last single list. DashboardView passes
    // app.currentListId to getProductivityStats / getActivityHeatmap / exportBilling*, so the
    // dashboard header says "in All Lists" (app.currentFilterTitle) while totals, breakdowns,
    // heatmap and the exported CSV/PDF cover only the previously selected list.
    // (loadActivityLogs already treats "__ALL__" as "no list filter".)
    void testDashboardInAllListsViewCoversAllLists() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb66.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listA = controller.listManager()->addList(QStringLiteral("KB66 List A"));
        const QString listB = controller.listManager()->addList(QStringLiteral("KB66 List B"));
        QVERIFY(!listA.isEmpty() && !listB.isEmpty());
        const QDateTime now = QDateTime(QDate::currentDate(), QTime(12, 0, 0), QTimeZone::systemTimeZone()).toUTC();
        QVERIFY(DatabaseManager::instance().insertActivityLog(listA, QStringLiteral("KB66 List A"), -1, QString(),
                QStringLiteral("KB66 a"), now.addSecs(-700), 600, now.addSecs(-100), false, false) > 0);
        QVERIFY(DatabaseManager::instance().insertActivityLog(listB, QStringLiteral("KB66 List B"), -1, QString(),
                QStringLiteral("KB66 b"), now.addSecs(-3700), 3000, now.addSecs(-700), false, false) > 0);
        controller.selectListById(listA);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString qmlFile = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/components/DashboardView.qml");
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlFile));
        std::unique_ptr<QObject> view(comp.create());
        QVERIFY2(view, qPrintable(comp.errorString()));
        QCOMPARE(view->property("stats").toMap().value(QStringLiteral("totalSeconds")).toDouble(), 600.0);

        controller.showAllLists();
        QCoreApplication::processEvents();
        QCOMPARE(controller.currentFilterTitle(), tr("All Lists"));
        const double total = view->property("stats").toMap().value(QStringLiteral("totalSeconds")).toDouble();
        QCOMPARE(total, 3600.0);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.issueTracker()->isSyncing(), 5000);
        view.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-71: TaskDetailsDialog remembers the task by its *proxy row* (`taskRow`) when it opens
    // and, on OK / "Post Comment" / priority change, calls app.updateTaskDetails /
    // addTaskComment / changeTaskPriority with that row. If the list changes while the dialog
    // is open - an auto-sync refresh brings in a new issue, a task is added on top, removed,
    // completed, or the filter changes - the row now points to another task. The edited
    // description is then saved to the wrong task and, for tracker lists, pushed to the wrong
    // issue (updateIssueDescription / postIssueComment use the jira key of whatever task is now
    // at that row). The test loads the real built TaskDetailsDialog.qml with a real AppController.
    void testTaskDetailsDialogSavesToTheTaskItWasOpenedFor() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb71.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const bool oldOnTop = controller.settings()->newTasksOnTop();
        controller.settings()->setNewTasksOnTop(false);
        const QString listId = controller.listManager()->addList(QStringLiteral("KB71 list"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) QVERIFY(controller.removeTask(false, 0));
        controller.addNewTask(QStringLiteral("KB71 first"));
        controller.addNewTask(QStringLiteral("KB71 second"));
        QCOMPARE(controller.todoProxyModel()->rowCount(), 2);
        int rowSecond = -1;
        for (int r = 0; r < 2; ++r) {
            if (controller.todoProxyModel()->data(controller.todoProxyModel()->index(r, 0), TaskStoreModel::DescriptionRole)
                    .toString().contains(QStringLiteral("KB71 second"))) rowSecond = r;
        }
        QVERIFY(rowSecond >= 0);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString qmlFile = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/dialogs/TaskDetailsDialog.qml");
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlFile));
        std::unique_ptr<QObject> dialog(comp.create());
        QVERIFY2(dialog, qPrintable(comp.errorString()));

        // User opens the details of "KB71 second" and types a description.
        QVERIFY(QMetaObject::invokeMethod(dialog.get(), "openForTask",
            Q_ARG(QVariant, false), Q_ARG(QVariant, rowSecond), Q_ARG(QVariant, QStringLiteral("KB71 second")),
            Q_ARG(QVariant, QStringLiteral("todo")), Q_ARG(QVariant, QStringLiteral("KB71 description for second")),
            Q_ARG(QVariant, QVariantList()), Q_ARG(QVariant, QString()), Q_ARG(QVariant, QString()),
            Q_ARG(QVariant, QString())));

        // Meanwhile the list changes: a new task lands on top (as with "new tasks on top", or
        // a new issue arriving with an auto-sync), shifting every row down by one.
        controller.settings()->setNewTasksOnTop(true);
        controller.addNewTask(QStringLiteral("KB71 inserted"));
        QCOMPARE(controller.todoProxyModel()->rowCount(), 3);

        QVERIFY(QMetaObject::invokeMethod(dialog.get(), "accept"));
        QCoreApplication::processEvents();

        QString secondDetails;
        QString firstDetails;
        const auto collect = [&](TaskFilterProxyModel* proxy) {
            for (int r = 0; r < proxy->rowCount(); ++r) {
                const QModelIndex i = proxy->index(r, 0);
                const QString d = proxy->data(i, TaskStoreModel::DescriptionRole).toString();
                const QString det = proxy->data(i, TaskStoreModel::DetailsRole).toString();
                if (d.contains(QStringLiteral("KB71 second"))) secondDetails = det;
                if (d.contains(QStringLiteral("KB71 first")) || d.contains(QStringLiteral("KB71 inserted"))) firstDetails += det;
            }
        };
        collect(controller.todoProxyModel());
        collect(controller.doneProxyModel());
        controller.settings()->setNewTasksOnTop(oldOnTop);
        dialog.reset();
        QVERIFY2(secondDetails == QStringLiteral("KB71 description for second") && firstDetails.isEmpty(),
                 qPrintable(QStringLiteral("second='%1' first='%2'").arg(secondDetails, firstDetails)));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-72: Main.qml binds every global Shortcut as
    //   `sequence: app.shortcuts.shortcutFor("<id>")`
    // A QML binding to an invokable call is evaluated once and only re-evaluated when a
    // notifying property it reads changes; `app.shortcuts` is CONSTANT and nothing in qml/
    // listens to ShortcutManager::shortcutsChanged. Changing (or resetting) a shortcut in
    // Settings > Shortcuts therefore updates the settings list and shortcuts.ini, but the
    // window keeps reacting to the old key combination until the app is restarted - and a key
    // freed by conflict resolution keeps triggering its old action. The test loads the real
    // built Main.qml with a real AppController and inspects its Shortcut objects.
    void testChangedShortcutAppliesWithoutRestart() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb72.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        ShortcutManager* sm = controller.shortcuts();
        const QString oldFilter = sm->shortcutFor(QStringLiteral("filter"));
        QVERIFY(!oldFilter.isEmpty());
        const QString newSeq = QStringLiteral("Ctrl+Alt+F9");

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        // The build-tree module dirs carry qmldir files that `prefer` the compiled qrc copy, which
        // only exists inside go-for-it-qt. Copy the built QML sources without them and load Main.qml.
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb72_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> window(comp.create());
        QVERIFY2(window, qPrintable(comp.errorString()));

        const auto sequences = [&window]() {
            QStringList seqs;
            for (QObject* o : window->findChildren<QObject*>()) {
                if (QByteArray(o->metaObject()->className()).contains("Shortcut")) {
                    const QVariant v = o->property("sequence");
                    seqs << QKeySequence(v.toString()).toString(QKeySequence::PortableText);
                }
            }
            return seqs;
        };
        const QStringList before = sequences();
        QVERIFY2(before.contains(QKeySequence(oldFilter).toString(QKeySequence::PortableText)), qPrintable(before.join(QStringLiteral(", "))));

        sm->setShortcut(QStringLiteral("filter"), newSeq);
        QCoreApplication::processEvents();
        const QStringList after = sequences();

        sm->setShortcut(QStringLiteral("filter"), oldFilter);   // restore the sandbox shortcuts.ini
        window.reset();
        QVERIFY2(after.contains(newSeq), qPrintable(after.join(QStringLiteral(", "))));
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // Mini player: MiniPlayerWindow is declared as a child of the main ApplicationWindow, so Qt
    // makes the main window its transient parent and hides it whenever the main window is hidden
    // (closing to the tray). The test loads the real built Main.qml, shows the mini player, hides
    // the main window and expects the mini player to stay visible.
    void testMiniPlayerSurvivesHidingMainWindow() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("mini_player.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("mini_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);

        QWindow* mini = nullptr;
        for (QWindow* w : root->findChildren<QWindow*>()) {
            if (w->flags().testFlag(Qt::WindowStaysOnTopHint)) mini = w;
        }
        QVERIFY2(mini, "mini player window not found");
        QVERIFY2(mini->transientParent() == nullptr, "mini player must not be transient for the main window");

        mainWindow->show();
        mini->show();
        QCoreApplication::processEvents();
        QVERIFY(mini->isVisible());
        mainWindow->hide();
        QCoreApplication::processEvents();
        QVERIFY2(mini->isVisible(), "hiding the main window (tray) must keep the mini player open");

        mini->hide();
        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // Mini player: the drag area moved the window by adding the pointer delta to window.x/y while
    // the window itself moved under the pointer. That jitters on X11 and does nothing on Wayland,
    // where clients cannot position their own windows. Dragging has to start a compositor-driven
    // move (Window.startSystemMove) and only fall back to manual positioning when unsupported.
    void testMiniPlayerDragUsesSystemMove() {
        QFile f(QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/components/MiniPlayerWindow.qml"));
        QVERIFY2(f.open(QIODevice::ReadOnly), qPrintable(f.fileName()));
        const QString src = QString::fromUtf8(f.readAll());
        QVERIFY2(src.contains(QStringLiteral("startSystemMove()")), "drag must use Window.startSystemMove()");
    }


    // Mini player: it has to offer previous/next task buttons so the active task can be switched
    // without restoring the main window. The test loads the real built Main.qml, finds the two
    // buttons by object name and clicks them.
    void testMiniPlayerSwitchesTasks() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("mini_switch.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.addNewTask(QStringLiteral("mini task A"));
        controller.addNewTask(QStringLiteral("mini task B"));
        controller.addNewTask(QStringLiteral("mini task C"));
        controller.setActiveTodoRow(0);
        QCOMPARE(controller.activeTodoRow(), 0);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("mini_switch_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));

        QObject* next = root->findChild<QObject*>(QStringLiteral("miniNextTask"));
        QObject* prev = root->findChild<QObject*>(QStringLiteral("miniPrevTask"));
        QVERIFY2(next && prev, "mini player previous/next task buttons not found");

        QVERIFY(QMetaObject::invokeMethod(next, "clicked"));
        QCOMPARE(controller.activeTodoRow(), 1);
        QVERIFY(QMetaObject::invokeMethod(next, "clicked"));
        QCOMPARE(controller.activeTodoRow(), 2);
        QVERIFY(QMetaObject::invokeMethod(prev, "clicked"));
        QCOMPARE(controller.activeTodoRow(), 1);

        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // Main window: double-clicking a task row or pressing Enter/Return must open the task details
    // dialog (description & comments) both in the task list view and in the timer view, rather than
    // entering inline title editing or requiring the small row icon button.
    // The details dialog has a "Related" tab listing the task's related issues.
    void testTaskDetailsDialogListsRelatedTasks() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_links.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("Links"));
        TxtTask task = TxtTask::fromSimpleTxt(QStringLiteral("LNK-1 Main"), false, false);
        task.setRemoteKey(QStringLiteral("LNK-1"));
        const qint64 id = DatabaseManager::instance().insertTask(listId, task, 0);
        QVERIFY(id > 0);
        QVERIFY(DatabaseManager::instance().tasks().setRemoteIssueLinks(listId, QStringLiteral("LNK-1"), {
            QVariantMap{{"kind", "link"}, {"relation", "is blocked by"}, {"key", "OPS-7"}, {"summary", "Firewall"}, {"status", "To Do"}},
            QVariantMap{{"kind", "subtask"}, {"relation", ""}, {"key", "LNK-2"}, {"summary", "Part"}, {"status", "Done"}}}));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString qmlFile = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml/dialogs/TaskDetailsDialog.qml");
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlFile));
        std::unique_ptr<QObject> dialog(comp.create());
        QVERIFY2(dialog, qPrintable(comp.errorString()));
        dialog->setProperty("taskId", QVariant::fromValue(id));
        QCOMPARE(dialog->property("taskLinks").toList().size(), 2);
        QObject* tab = dialog->findChild<QObject*>(QStringLiteral("linksTabButton"));
        QVERIFY(tab);
        QVERIFY2(tab->property("text").toString().contains(QStringLiteral("2")), qPrintable(tab->property("text").toString()));
        QObject* view = dialog->findChild<QObject*>(QStringLiteral("taskLinksView"));
        QVERIFY(view);
        QCOMPARE(view->property("count").toInt(), 2);
        dialog.reset();
        DatabaseManager::instance().close();
    }

    // The main window has the tabs To-Do | Timer | Waiting | On Hold | Done | Reports. Waiting and On Hold
    // list the open tasks of their statuses (and the To-Do list no longer does), and opening a task there
    // shows that task, not the one at the same row of the To-Do list.
    void testWaitingAndOnHoldTabsListTheirTasks() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_views.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("Views"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) QVERIFY(controller.removeTask(AppController::TodoView, 0));
        controller.addNewTask(QStringLiteral("doing"));
        controller.addNewTask(QStringLiteral("asked"));
        controller.addNewTask(QStringLiteral("stuck"));
        const auto setStatus = [&](const QString& text, const QString& status) {
            auto* p = controller.todoProxyModel();
            for (int r = 0; r < p->rowCount(); ++r) {
                if (p->data(p->index(r, 0), TaskStoreModel::DescriptionRole).toString() == text) {
                    QVERIFY(controller.updateTaskDetails(AppController::TodoView, r, text + QStringLiteral(" details")));
                    QVERIFY(controller.changeTaskStatus(AppController::TodoView, r, status));
                    return;
                }
            }
            QFAIL(qPrintable(text));
        };
        setStatus(QStringLiteral("asked"), QStringLiteral("waiting"));
        setStatus(QStringLiteral("stuck"), QStringLiteral("blocked"));
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_views_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        QObject* todoView = root->findChild<QObject*>(QStringLiteral("todoTasksView"));
        QObject* waitingView = root->findChild<QObject*>(QStringLiteral("waitingTasksView"));
        QObject* onHoldView = root->findChild<QObject*>(QStringLiteral("onHoldTasksView"));
        QVERIFY2(todoView && waitingView && onHoldView, "task list views not found");
        QCOMPARE(todoView->property("count").toInt(), 1);
        QCOMPARE(waitingView->property("count").toInt(), 1);
        QCOMPARE(onHoldView->property("count").toInt(), 1);

        // Six text tabs do not fit a narrow window: the tab bar shows icons there, text in a wide one.
        QObject* switcher = root->findChild<QObject*>(QStringLiteral("viewSwitcher"));
        QVERIFY(switcher);
        const bool iconsSetting = controller.settings()->switcherUseIcons();
        controller.settings()->setSwitcherUseIcons(false);
        mainWindow->setWidth(1400);
        QTRY_COMPARE(switcher->property("icons").toBool(), false);
        mainWindow->setWidth(360);
        QTRY_COMPARE(switcher->property("icons").toBool(), true);
        mainWindow->setWidth(1400);
        QTRY_COMPARE(switcher->property("icons").toBool(), false);
        controller.settings()->setSwitcherUseIcons(iconsSetting);

        root->setProperty("currentActivityTab", 3);
        QCoreApplication::processEvents();
        QObject* onHoldList = root->findChild<QObject*>(QStringLiteral("onHoldListView"));
        QObject* onHoldDialog = root->findChild<QObject*>(QStringLiteral("onHoldTaskDetailsDialog"));
        QVERIFY(onHoldList && onHoldDialog);
        QVariant opened;
        QVERIFY(QMetaObject::invokeMethod(onHoldList, "openDetailsForRow", Q_RETURN_ARG(QVariant, opened), Q_ARG(QVariant, 0)));
        QVERIFY(opened.toBool());
        QCoreApplication::processEvents();
        QCOMPARE(onHoldDialog->property("visible").toBool(), true);
        QCOMPARE(onHoldDialog->property("taskDetails").toString(), QStringLiteral("stuck details"));
        QVERIFY(QMetaObject::invokeMethod(onHoldDialog, "close"));
        QCoreApplication::processEvents();

        // Back to work from the Waiting tab: the task moves to the To-Do list.
        QVERIFY(controller.changeTaskStatus(AppController::WaitingView, 0, QStringLiteral("in_progress")));
        QCoreApplication::processEvents();
        QCOMPARE(waitingView->property("count").toInt(), 0);
        QCOMPARE(todoView->property("count").toInt(), 2);
    }

    // The header shows how many changes wait for the tracker; its dialog lists them and follows drops.
    // A second start of the GUI asks the running one to show its window (AppController::showWindowRequested):
    // the window comes back from the tray (hidden) and from the minimized state.
    void testShowWindowRequestRestoresHiddenAndMinimizedWindow() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_show_window.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.selectListById(controller.listManager()->addList(QStringLiteral("Local")));
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_show_window_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        mainWindow->hide();  // closed to the tray
        QTRY_COMPARE(mainWindow->isVisible(), false);
        emit controller.showWindowRequested();
        QTRY_COMPARE(mainWindow->isVisible(), true);

        mainWindow->showMinimized();
        QTRY_COMPARE(mainWindow->visibility(), QWindow::Minimized);
        emit controller.showWindowRequested();
        QTRY_VERIFY(mainWindow->visibility() != QWindow::Minimized);
        QVERIFY(mainWindow->isVisible());
    }

    void testPendingChangesButtonAndDialog() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_pending.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVariantMap cfg = controller.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://jira.example.invalid");
        cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
        cfg[QStringLiteral("syncStatusToRemote")] = true;  // status changes are queued only then
        const QString listId = controller.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());
        controller.selectListById(controller.listManager()->addList(QStringLiteral("Local")));  // no sync starts
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_pending_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        QObject* button = root->findChild<QObject*>(QStringLiteral("pendingChangesButton"));
        QObject* dialog = root->findChild<QObject*>(QStringLiteral("pendingChangesDialog"));
        QVERIFY(button && dialog);
        QCOMPARE(button->property("visible").toBool(), false);

        const TodoListEntry entry = controller.listManager()->entry(controller.listManager()->indexOfId(listId));
        controller.issueTracker()->queueComment(entry, QStringLiteral("PEND-1"), QStringLiteral("First note"));
        controller.issueTracker()->queueStatusChange(entry, QStringLiteral("PEND-2"), false, QStringLiteral("waiting"));
        QCoreApplication::processEvents();
        QCOMPARE(button->property("visible").toBool(), true);
        QCOMPARE(button->property("text").toString(), QStringLiteral("⇡ 2"));

        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_COMPARE(dialog->property("visible").toBool(), true);
        QObject* list = root->findChild<QObject*>(QStringLiteral("pendingChangesList"));
        QVERIFY(list);
        QTRY_COMPARE(list->property("count").toInt(), 2);

        const QVariantMap first = controller.pendingRemoteChanges().first().toMap();
        QVERIFY(controller.discardPendingRemoteChange(first.value("type").toString(), first.value("id").toLongLong()));
        QTRY_COMPARE(list->property("count").toInt(), 1);
        QCOMPARE(button->property("text").toString(), QStringLiteral("⇡ 1"));
    }

    // "Reset to defaults" in the list's status mapping maps every status as for a new list; when the tracker's
    // statuses cannot be loaded (here: no server URL), by name. The rows show the new value.
    // The "Remote Trackers Only" menu item and the overview's "All Trackers" button show the tracker lists.
    void testAllTrackersControlsShowTrackerLists() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_trackers.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QStringList trackerIds;
        for (const QString& provider : {QStringLiteral("Jira"), QStringLiteral("GitHub")}) {
            QVariantMap cfg = controller.listManager()->getListConfig(QString());
            cfg[QStringLiteral("name")] = provider;
            cfg[QStringLiteral("provider")] = provider;
            cfg[QStringLiteral("serverUrl")] = QStringLiteral("https://tracker.example.invalid");
            cfg[QStringLiteral("apiToken")] = QStringLiteral("token");
            trackerIds.append(controller.listManager()->saveListConfig(cfg));
            QVERIFY(!trackerIds.last().isEmpty());
        }
        trackerIds.sort();
        controller.selectListById(controller.listManager()->addList(QStringLiteral("Local")));  // no sync starts

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_trackers_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        qobject_cast<QWindow*>(root.get())->show();
        QCoreApplication::processEvents();

        const auto shownIds = [&controller]() {
            QStringList ids = controller.activeListIds();
            ids.sort();
            return ids;
        };
        QObject* menuItem = root->findChild<QObject*>(QStringLiteral("remoteTrackersMenuItem"));
        QObject* button = root->findChild<QObject*>(QStringLiteral("allTrackersButton"));
        QVERIFY(menuItem && button);

        QVERIFY(!controller.isMultiListView());
        QVERIFY(QMetaObject::invokeMethod(menuItem, "triggered"));
        QVERIFY(controller.isMultiListView());
        QCOMPARE(shownIds(), trackerIds);

        controller.selectListById(controller.listManager()->entry(0).id);
        QVERIFY(!controller.isMultiListView());
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QVERIFY(controller.isMultiListView());
        QCOMPARE(shownIds(), trackerIds);
    }

    void testStatusMappingCanBeResetToDefaults() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_reset_mapping.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVariantMap cfg = controller.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("serverUrl")] = QString();
        cfg[QStringLiteral("statusMapping")] = QVariantMap{
            {QStringLiteral("Under review"), QStringLiteral("done")},
            {QStringLiteral("Waiting for Info"), QStringLiteral("todo")},
            {QStringLiteral("_statuses_fetched"), 1}};
        const QString listId = controller.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());
        QCOMPARE(controller.listManager()->getListConfig(listId).value("statusMapping").toMap().value("Under review").toString(), QStringLiteral("done"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_reset_mapping_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QFile host(qmlRoot + QStringLiteral("/ResetHost.qml"));
        QVERIFY(host.open(QIODevice::WriteOnly));
        host.write("import QtQuick\nimport QtQuick.Controls\nimport \"dialogs\"\n"
                   "ApplicationWindow { width: 700; height: 700; visible: true\n"
                   "  TxtListEditDialog { objectName: \"listEditDialog\" } }\n");
        host.close();
        QQmlComponent comp(&engine, QUrl::fromLocalFile(host.fileName()));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QObject* dialog = root->findChild<QObject*>(QStringLiteral("listEditDialog"));
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openForEdit", Q_ARG(QVariant, listId)));
        QTRY_COMPARE(dialog->property("opened").toBool(), true);
        QObject* tabBar = root->findChild<QObject*>(QStringLiteral("listEditTabBar"));
        QVERIFY(tabBar);
        tabBar->setProperty("currentIndex", 1);  // Statuses: the rows are created when shown
        QCoreApplication::processEvents();
        const auto statusCombos = [&]() {
            QStringList values;
            QSet<QObject*> all;
            for (QObject* o : dialog->findChildren<QObject*>()) all.insert(o);
            if (auto* window = qobject_cast<QQuickWindow*>(root.get())) {  // popup content lives in the overlay
                QList<QQuickItem*> stack{window->contentItem()};
                while (!stack.isEmpty()) {
                    QQuickItem* item = stack.takeLast();
                    all.insert(item);
                    stack += item->childItems();
                }
            }
            for (QObject* o : std::as_const(all)) {
                if (QString::fromLatin1(o->metaObject()->className()).contains(QStringLiteral("ComboBox"))) {
                    const QString v = o->property("currentValue").toString();
                    if (v == QLatin1String("done") || v == QLatin1String("todo") || v == QLatin1String("review") || v == QLatin1String("waiting")) {
                        values << v;
                    }
                }
            }
            values.sort();
            return values;
        };
        QTRY_COMPARE(statusCombos(), (QStringList{QStringLiteral("done"), QStringLiteral("todo")}));
        // Bookkeeping keys of the mapping are not listed as statuses.
        QObject* statusList = root->findChild<QObject*>(QStringLiteral("statusMappingList"));
        QVERIFY(statusList);
        QCOMPARE(statusList->property("count").toInt(), 2);

        QObject* resetButton = root->findChild<QObject*>(QStringLiteral("resetStatusMappingButton"));
        QVERIFY(resetButton);
        QVERIFY(QMetaObject::invokeMethod(resetButton, "clicked"));
        QCoreApplication::processEvents();
        QVariant exported;
        QVERIFY(QMetaObject::invokeMethod(dialog, "exportStatusMappingObject", Q_RETURN_ARG(QVariant, exported)));
        const QVariantMap mapping = exported.toMap();
        QCOMPARE(mapping.value("Under review").toString(), QStringLiteral("review"));
        QCOMPARE(mapping.value("Waiting for Info").toString(), QStringLiteral("waiting"));
        QVERIFY(mapping.contains(QStringLiteral("_statuses_fetched")));  // bookkeeping keys stay
        QTRY_COMPARE(statusCombos(), (QStringList{QStringLiteral("review"), QStringLiteral("waiting")}));
    }

    // The list dialog shows and saves the list's setting for sending title / priority edits.
    void testListDialogEditsTitleAndPrioritySetting() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_fields_setting.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QVariantMap cfg = controller.listManager()->getListConfig(QString());
        cfg[QStringLiteral("name")] = QStringLiteral("Work");
        cfg[QStringLiteral("provider")] = QStringLiteral("Jira");
        cfg[QStringLiteral("syncFieldsToRemote")] = false;
        const QString listId = controller.listManager()->saveListConfig(cfg);
        QVERIFY(!listId.isEmpty());

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_fields_setting_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QFile host(qmlRoot + QStringLiteral("/FieldsHost.qml"));
        QVERIFY(host.open(QIODevice::WriteOnly));
        host.write("import QtQuick\nimport QtQuick.Controls\nimport \"dialogs\"\n"
                   "ApplicationWindow { width: 700; height: 700; visible: true\n"
                   "  TxtListEditDialog { objectName: \"listEditDialog\" } }\n");
        host.close();
        QQmlComponent comp(&engine, QUrl::fromLocalFile(host.fileName()));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QObject* dialog = root->findChild<QObject*>(QStringLiteral("listEditDialog"));
        QVERIFY(dialog);
        QObject* check = root->findChild<QObject*>(QStringLiteral("syncFieldsToRemoteCheck"));
        QVERIFY(check);
        const auto built = [&] {
            QVariant config;
            [&] { QVERIFY(QMetaObject::invokeMethod(dialog, "buildConfig", Q_RETURN_ARG(QVariant, config))); }();
            return config.toMap().value(QStringLiteral("syncFieldsToRemote"));
        };

        QVERIFY(QMetaObject::invokeMethod(dialog, "openForEdit", Q_ARG(QVariant, listId)));
        QTRY_COMPARE(dialog->property("opened").toBool(), true);
        QCOMPARE(check->property("visible").toBool(), true);  // a tracker list
        QCOMPARE(check->property("checked").toBool(), false);
        QCOMPARE(built(), QVariant(false));
        check->setProperty("checked", true);
        QCOMPARE(built(), QVariant(true));

        check->setProperty("checked", false);
        QVERIFY(QMetaObject::invokeMethod(dialog, "openForNew"));
        QCOMPARE(check->property("checked").toBool(), true);  // on for a new list, whatever was shown before
    }

    // Rows show the tracker issue type, and the due-filter row offers the types of the shown tasks.
    void testIssueTypeBadgeAndFilter() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_issue_types.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("Types"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) QVERIFY(controller.removeTask(AppController::TodoView, 0));
        DatabaseManager& db = DatabaseManager::instance();
        for (const auto& [key, type] : {std::pair{QStringLiteral("T-1"), QStringLiteral("Bug")}, std::pair{QStringLiteral("T-2"), QStringLiteral("Story")}}) {
            TxtTask t = TxtTask::fromSimpleTxt(key + QStringLiteral(" task"), false, false);
            t.setRemoteKey(key);
            QVERIFY(db.insertTask(listId, t, 0) > 0);
            QVERIFY(db.tasks().setRemoteIssueType(listId, key, type));
        }
        controller.selectListById(listId);
        controller.setShowingOverview(false);
        QCOMPARE(controller.todoProxyModel()->rowCount(), 2);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_issue_types_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        // Delegates are found through the item tree, not the QObject tree.
        const auto itemsNamed = [&](const QString& name) {
            QList<QQuickItem*> found;
            QList<QQuickItem*> stack{qobject_cast<QQuickWindow*>(root.get())->contentItem()};
            while (!stack.isEmpty()) {
                QQuickItem* item = stack.takeLast();
                if (item->objectName() == name) found << item;
                stack += item->childItems();
            }
            return found;
        };
        QStringList badges;
        for (QQuickItem* o : itemsNamed(QStringLiteral("issueTypeBadge"))) {
            if (o->isVisible()) badges << o->property("text").toString();
        }
        badges.sort();
        QCOMPARE(badges, (QStringList{QStringLiteral("Bug"), QStringLiteral("Story")}));

        // The To-Do view's combo (the first one; every view has its own).
        QObject* todoView = root->findChild<QObject*>(QStringLiteral("todoTasksView"));
        QVERIFY(todoView);
        QObject* combo = nullptr;
        for (QObject* o : root->findChildren<QObject*>(QStringLiteral("issueTypeFilterCombo"))) {
            for (QObject* p = o->parent(); p; p = p->parent()) {
                if (p->findChild<QObject*>(QStringLiteral("todoTasksView")) == todoView) { combo = o; break; }
            }
            if (combo) break;
        }
        QVERIFY(combo);
        QTRY_COMPARE(combo->property("visible").toBool(), true);
        QCOMPARE(combo->property("types").toStringList(), (QStringList{QStringLiteral("Bug"), QStringLiteral("Story")}));
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 2)));
        QCOMPARE(controller.todoProxyModel()->rowCount(), 1);
        QCOMPARE(controller.todoProxyModel()->data(controller.todoProxyModel()->index(0, 0), TaskStoreModel::RemoteKeyRole).toString(), QStringLiteral("T-2"));
        QCOMPARE(combo->property("currentIndex").toInt(), 2);
        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 0)));
        QCOMPARE(controller.todoProxyModel()->rowCount(), 2);
    }

    // The due-filter row's sort selector orders the views through app.settings, the direction button appears
    // only while sorted, and the drag handles hide while sorted (there is no manual order to change).
    void testSortSelectorOrdersTasksAndHidesDragHandles() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("qml_sort.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.settings()->setTaskSortKey(QString());
        controller.settings()->setTaskSortDescending(false);
        const QString listId = controller.listManager()->addList(QStringLiteral("Sort"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) QVERIFY(controller.removeTask(AppController::TodoView, 0));
        controller.addNewTask(QStringLiteral("(B) bravo"));
        controller.addNewTask(QStringLiteral("(A) alpha"));
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("qml_sort_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        const auto itemsNamed = [&](const QString& name) {
            QList<QQuickItem*> found;
            QList<QQuickItem*> stack{qobject_cast<QQuickWindow*>(root.get())->contentItem()};
            while (!stack.isEmpty()) {
                QQuickItem* item = stack.takeLast();
                if (item->objectName() == name) found << item;
                stack += item->childItems();
            }
            return found;
        };
        const auto visibleHandles = [&]() {
            int n = 0;
            for (QQuickItem* h : itemsNamed(QStringLiteral("taskDragHandle"))) n += h->isVisible() ? 1 : 0;
            return n;
        };
        const auto firstTitle = [&]() {
            return controller.todoProxyModel()->data(controller.todoProxyModel()->index(0, 0), TaskStoreModel::DescriptionRole).toString();
        };
        QTRY_VERIFY(visibleHandles() >= 2);
        QCOMPARE(firstTitle(), QStringLiteral("bravo"));

        QList<QQuickItem*> combos = itemsNamed(QStringLiteral("taskSortCombo"));
        QList<QQuickItem*> buttons = itemsNamed(QStringLiteral("taskSortDirectionButton"));
        QVERIFY(!combos.isEmpty() && !buttons.isEmpty());
        QQuickItem* combo = combos.first();
        const QStringList keys = combo->property("keys").toStringList();
        QCOMPARE(combo->property("currentIndex").toInt(), 0);
        for (QQuickItem* b : buttons) QCOMPARE(b->property("visible").toBool(), false);

        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, int(keys.indexOf(QStringLiteral("priority"))))));
        QCOMPARE(controller.settings()->taskSortKey(), QStringLiteral("priority"));
        QCOMPARE(firstTitle(), QStringLiteral("alpha"));
        QTRY_COMPARE(visibleHandles(), 0);
        QTRY_VERIFY(std::any_of(buttons.cbegin(), buttons.cend(), [](QQuickItem* b) { return b->isVisible(); }));
        for (QQuickItem* c : itemsNamed(QStringLiteral("taskSortCombo"))) {
            QCOMPARE(c->property("currentIndex").toInt(), int(keys.indexOf(QStringLiteral("priority"))));  // every view shows it
        }

        QQuickItem* button = *std::find_if(buttons.cbegin(), buttons.cend(), [](QQuickItem* b) { return b->isVisible(); });
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QVERIFY(controller.settings()->taskSortDescending());
        QCOMPARE(firstTitle(), QStringLiteral("bravo"));

        QVERIFY(QMetaObject::invokeMethod(combo, "activated", Q_ARG(int, 0)));
        QCOMPARE(controller.settings()->taskSortKey(), QString());
        QTRY_VERIFY(visibleHandles() >= 2);
    }

    void testMainWindowOpensTaskDetailsOnDoubleClickAndEnter() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("open_details.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("Details Test List"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) {
            QVERIFY(controller.removeTask(false, 0));
        }
        controller.addNewTask(QStringLiteral("First task for details"));
        controller.addNewTask(QStringLiteral("Second task for details"));
        QVERIFY(controller.updateTaskDetails(false, 0, QStringLiteral("Detailed markdown body 1")));
        QVERIFY(controller.addTaskComment(false, 0, QStringLiteral("First task comment")));
        QVERIFY(controller.updateTaskDetails(false, 1, QStringLiteral("Detailed markdown body 2")));
        controller.setActiveTodoRow(0);
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("open_details_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        QObject* todoDialog = root->findChild<QObject*>(QStringLiteral("todoTaskDetailsDialog"));
        QObject* timerDialog = root->findChild<QObject*>(QStringLiteral("timerTaskDetailsDialog"));
        QObject* todoList = root->findChild<QObject*>(QStringLiteral("todoTasksView"));
        QVERIFY2(todoDialog && timerDialog && todoList, "task details dialogs or todo list view not found");

        // 1. Pressing Return on the focused task list opens details for the active task (row 0).
        QVERIFY(QMetaObject::invokeMethod(todoList, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(todoDialog->property("visible").toBool(), true);
        QCOMPARE(todoDialog->property("taskDetails").toString(), QStringLiteral("Detailed markdown body 1"));
        QCOMPARE(todoDialog->property("taskComments").toList().size(), 1);
        QVERIFY(QMetaObject::invokeMethod(todoDialog, "close"));
        QCoreApplication::processEvents();
        QCOMPARE(todoDialog->property("visible").toBool(), false);

        // 2. Double-clicking a task delegate opens its details (and does NOT enable inline title editing).
        QObject* todoListViewObj = root->findChild<QObject*>(QStringLiteral("todoListView"));
        QVERIFY(todoListViewObj);
        QVariant delegateVar;
        QVERIFY(QMetaObject::invokeMethod(todoListViewObj, "delegateAt",
                                          Q_RETURN_ARG(QVariant, delegateVar),
                                          Q_ARG(QVariant, 1)));
        QObject* secondDelegate = delegateVar.value<QObject*>();
        QVERIFY2(secondDelegate, "second task delegate not found");
        QVERIFY(QMetaObject::invokeMethod(secondDelegate, "doubleClicked"));
        QCoreApplication::processEvents();
        QCOMPARE(secondDelegate->property("editing").toBool(), false);
        QCOMPARE(todoDialog->property("visible").toBool(), true);
        QCOMPARE(todoDialog->property("taskDetails").toString(), QStringLiteral("Detailed markdown body 2"));
        QVERIFY(QMetaObject::invokeMethod(todoDialog, "close"));
        QCoreApplication::processEvents();

        // Viewing details does not change the active task (KB-152): it is still row 0.
        QCOMPARE(controller.activeTodoRow(), 0);

        // 3. In Timer view, pressing Return (or double-clicking the active task) opens its details dialog.
        root->setProperty("currentActivityTab", 1);
        QObject* timerViewObj = root->findChild<QObject*>(QStringLiteral("timerViewRoot"));
        QVERIFY2(timerViewObj, "timerViewRoot not found");
        QVERIFY(QMetaObject::invokeMethod(timerViewObj, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(timerDialog->property("visible").toBool(), true);
        QCOMPARE(timerDialog->property("taskDetails").toString(), QStringLiteral("Detailed markdown body 1"));
        QVERIFY(QMetaObject::invokeMethod(timerDialog, "close"));

        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // Mini player & Ambient Sound:
    // 1. TimerView's ambient sound ComboBox previously bound textRole: "label" while availableModes()
    //    only provided "name", leaving all dropdown items blank.
    // 2. MiniPlayerWindow previously set Qt::Tool, causing window managers to hide it when switching
    //    windows, and lacked a toggle for Always on Top.
    // 3. MiniPlayerWindow lacked a control to switch the ambient sound ("melody").
    // 4. The Play/Pause button on MiniPlayerWindow jumped when toggling running state.
    void testMiniPlayerAlwaysOnTopAmbientSoundAndStablePlayPause() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("mini_ambient.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.addNewTask(QStringLiteral("Focus task for mini player"));
        controller.setActiveTodoRow(0);
        controller.setShowingOverview(false);

        // Verify availableModes() exposes both "name" and "label" with non-empty text.
        const QVariantList modes = controller.ambient()->availableModes();
        QCOMPARE(modes.size(), 5);
        for (const QVariant& m : modes) {
            const QVariantMap map = m.toMap();
            QVERIFY(!map.value(QStringLiteral("id")).toString().isEmpty());
            QVERIFY(!map.value(QStringLiteral("name")).toString().isEmpty());
            QCOMPARE(map.value(QStringLiteral("label")).toString(), map.value(QStringLiteral("name")).toString());
        }

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString srcRoot = QCoreApplication::applicationDirPath() + QStringLiteral("/GoForIt/qml");
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("mini_ambient_qml"));
        QDir(qmlRoot).removeRecursively();
        QDirIterator it(srcRoot, {QStringLiteral("*.qml")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString f = it.next();
            const QString dst = qmlRoot + f.mid(srcRoot.size());
            QDir().mkpath(QFileInfo(dst).absolutePath());
            QVERIFY(QFile::copy(f, dst));
        }
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);

        QWindow* mini = root->findChild<QWindow*>(QStringLiteral("miniPlayerWindow"));
        QVERIFY2(mini, "mini player window not found");

        // 1. Mini player must NOT have Qt::Tool (so it doesn't hide when switching windows),
        //    and must allow toggling Always on Top while staying visible.
        QVERIFY2(!mini->flags().testFlag(Qt::Tool), "mini player must not use Qt::Tool");
        QVERIFY(mini->flags().testFlag(Qt::WindowStaysOnTopHint));
        mini->show();
        QCoreApplication::processEvents();
        QVERIFY(mini->isVisible());

        QObject* pinBtn = root->findChild<QObject*>(QStringLiteral("miniAlwaysOnTopToggle"));
        QVERIFY2(pinBtn, "miniAlwaysOnTopToggle button not found");
        QVERIFY(QMetaObject::invokeMethod(pinBtn, "clicked"));
        QCoreApplication::processEvents();
        QCOMPARE(mini->property("alwaysOnTop").toBool(), false);
        QVERIFY(!mini->flags().testFlag(Qt::WindowStaysOnTopHint));
        QVERIFY(mini->isVisible());

        QVERIFY(QMetaObject::invokeMethod(pinBtn, "clicked"));
        QCoreApplication::processEvents();
        QCOMPARE(mini->property("alwaysOnTop").toBool(), true);
        QVERIFY(mini->flags().testFlag(Qt::WindowStaysOnTopHint));
        QVERIFY(mini->isVisible());

        // 2. TimerView's ambient ComboBox must show non-empty displayText, and clicking
        //    miniAmbientToggle in the mini player must cycle through all ambient modes.
        QObject* ambientCombo = root->findChild<QObject*>(QStringLiteral("timerAmbientCombo"));
        QObject* miniAmbientBtn = root->findChild<QObject*>(QStringLiteral("miniAmbientToggle"));
        QVERIFY2(ambientCombo && miniAmbientBtn, "ambient controls not found");
        QVERIFY2(!ambientCombo->property("displayText").toString().trimmed().isEmpty(),
                 "TimerView ambient ComboBox displayText must not be blank");

        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("none"));
        QVERIFY(QMetaObject::invokeMethod(miniAmbientBtn, "clicked"));
        QCoreApplication::processEvents();
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("white_noise"));
        QCOMPARE(ambientCombo->property("currentIndex").toInt(), 1);
        QVERIFY(!ambientCombo->property("displayText").toString().trimmed().isEmpty());

        QVERIFY(QMetaObject::invokeMethod(miniAmbientBtn, "clicked"));
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("rain"));
        QVERIFY(QMetaObject::invokeMethod(miniAmbientBtn, "clicked"));
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("ocean"));
        QVERIFY(QMetaObject::invokeMethod(miniAmbientBtn, "clicked"));
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("clock"));
        QVERIFY(QMetaObject::invokeMethod(miniAmbientBtn, "clicked"));
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("none"));

        // 3. Play/Pause button on the mini player must not jump (x, y, width, height stay constant)
        //    when toggling the timer between stopped and running.
        QObject* playPauseBtn = root->findChild<QObject*>(QStringLiteral("miniPlayPauseButton"));
        QVERIFY2(playPauseBtn, "miniPlayPauseButton not found");
        QCoreApplication::processEvents();
        const double xBefore = playPauseBtn->property("x").toDouble();
        const double yBefore = playPauseBtn->property("y").toDouble();
        const double wBefore = playPauseBtn->property("width").toDouble();
        const double hBefore = playPauseBtn->property("height").toDouble();

        QVERIFY(QMetaObject::invokeMethod(playPauseBtn, "clicked"));
        QCoreApplication::processEvents();
        QCOMPARE(controller.timer()->isRunning(), true);
        QCOMPARE(playPauseBtn->property("x").toDouble(), xBefore);
        QCOMPARE(playPauseBtn->property("y").toDouble(), yBefore);
        QCOMPARE(playPauseBtn->property("width").toDouble(), wBefore);
        QCOMPARE(playPauseBtn->property("height").toDouble(), hBefore);

        QVERIFY(QMetaObject::invokeMethod(playPauseBtn, "clicked"));
        QCoreApplication::processEvents();
        QCOMPARE(controller.timer()->isRunning(), false);
        QCOMPARE(playPauseBtn->property("x").toDouble(), xBefore);
        QCOMPARE(playPauseBtn->property("y").toDouble(), yBefore);
        QCOMPARE(playPauseBtn->property("width").toDouble(), wBefore);
        QCOMPARE(playPauseBtn->property("height").toDouble(), hBefore);

        // 4. Tray menu includes a checkable action to toggle the mini player window.
        QAction* trayMiniAct = controller.desktopIntegration()->toggleMiniPlayerAction();
        QVERIFY2(trayMiniAct, "tray toggleMiniPlayerAction not found");
        QCOMPARE(trayMiniAct->isChecked(), true);
        trayMiniAct->trigger();
        QCoreApplication::processEvents();
        QCOMPARE(mini->isVisible(), false);
        QCOMPARE(trayMiniAct->isChecked(), false);
        trayMiniAct->trigger();
        QCoreApplication::processEvents();
        QCOMPARE(mini->isVisible(), true);
        QCOMPARE(trayMiniAct->isChecked(), true);

        mini->hide();
        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-91: d92a8a6 added Keys.onReturnPressed handlers to TaskListPage, TaskRowDelegate and
    // TimerView that open the task details dialog. TextInput emits accepted() on Return and then
    // ignores the key event, so it propagates up the parent chain: pressing Return in the
    // "Add new task" field, the inline title editor, the filter field or an editable timer
    // SpinBox both performs the field's action and opens the details dialog.
    void testReturnInEditorsDoesNotOpenTaskDetails() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb91.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("KB91 List"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) {
            QVERIFY(controller.removeTask(false, 0));
        }
        controller.addNewTask(QStringLiteral("KB91 existing task"));
        QVERIFY(controller.updateTaskDetails(false, 0, QStringLiteral("KB91 details")));
        controller.setActiveTodoRow(0);
        controller.setShowingOverview(false);
        QVERIFY(controller.timer()->hasActiveTask());

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb91_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        QObject* todoDialog = root->findChild<QObject*>(QStringLiteral("todoTaskDetailsDialog"));
        QObject* timerDialog = root->findChild<QObject*>(QStringLiteral("timerTaskDetailsDialog"));
        QObject* todoListView = root->findChild<QObject*>(QStringLiteral("todoListView"));
        QObject* timerView = root->findChild<QObject*>(QStringLiteral("timerViewRoot"));
        QVERIFY(todoDialog && timerDialog && todoListView && timerView);

        const auto findByClass = [](QObject* parent, const char* className) {
            QList<QObject*> found;
            for (QObject* c : parent->findChildren<QObject*>()) {
                if (QByteArray(c->metaObject()->className()).contains(className)) found << c;
            }
            return found;
        };
        QStringList opened;
        const auto checkAndClose = [&](const QString& what) {
            QCoreApplication::processEvents();
            for (QObject* dlg : {todoDialog, timerDialog}) {
                if (dlg->property("visible").toBool()) {
                    opened << what + QStringLiteral(" -> ") + dlg->objectName();
                    QMetaObject::invokeMethod(dlg, "close");
                    QCoreApplication::processEvents();
                }
            }
        };

        // 1. "Add new task" field: Return adds the task and must do nothing else.
        QVERIFY(QMetaObject::invokeMethod(todoListView, "focusInput"));
        QCoreApplication::processEvents();
        for (char ch : QByteArray("KB91 new task")) {
            QTest::keyClick(mainWindow, ch);
        }
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(controller.todoProxyModel()->rowCount(), 2);
        checkAndClose(QStringLiteral("new task field"));

        // 2. Inline title editor (the row's edit button): Return saves the title only.
        QVariant delegateVar;
        QVERIFY(QMetaObject::invokeMethod(todoListView, "delegateAt",
                                          Q_RETURN_ARG(QVariant, delegateVar), Q_ARG(QVariant, 0)));
        QObject* firstDelegate = delegateVar.value<QObject*>();
        QVERIFY(firstDelegate);
        firstDelegate->setProperty("editing", true);
        QCoreApplication::processEvents();
        QObject* rowEditor = nullptr;
        for (QObject* c : findByClass(firstDelegate, "TextField")) {
            if (c->property("visible").toBool() && c->property("placeholderText").isValid()) {
                rowEditor = c;
                break;
            }
        }
        QVERIFY2(rowEditor, "inline title editor not found");
        rowEditor->setProperty("text", QStringLiteral("KB91 renamed task"));
        QVERIFY(QMetaObject::invokeMethod(rowEditor, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(firstDelegate->property("editing").toBool(), false);
        checkAndClose(QStringLiteral("inline title editor"));

        // 3. Filter field (the query still matches the tasks, so the list is not empty). The UI
        // language may be translated, so the field is found by its text, which is bound to the
        // proxy's filterQuery.
        root->setProperty("showFilterBar", true);
        QVERIFY(controller.todoProxyModel()->setProperty("filterQuery", QStringLiteral("KB91")));
        QCoreApplication::processEvents();
        QObject* filterField = nullptr;
        for (QObject* c : findByClass(todoListView, "TextField")) {
            if (c->property("text").toString() == QStringLiteral("KB91")) {
                filterField = c;
                break;
            }
        }
        QVERIFY2(filterField, "filter field not found");
        QVERIFY(QMetaObject::invokeMethod(filterField, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(controller.todoProxyModel()->rowCount() > 0);
        checkAndClose(QStringLiteral("filter field"));
        QVERIFY(controller.todoProxyModel()->setProperty("filterQuery", QString()));
        root->setProperty("showFilterBar", false);

        // 4. Editable minutes SpinBox in the timer view.
        root->setProperty("currentActivityTab", 1);
        QCoreApplication::processEvents();
        const QList<QObject*> spins = findByClass(timerView, "SpinBox");
        QVERIFY(spins.size() >= 2);
        QVERIFY(spins.at(1)->property("editable").toBool());
        QObject* spinInput = spins.at(1)->property("contentItem").value<QObject*>();
        QVERIFY(spinInput);
        QVERIFY(QMetaObject::invokeMethod(spinInput, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        checkAndClose(QStringLiteral("timer minutes spin box"));

        QVERIFY2(opened.isEmpty(), qPrintable(opened.join(QStringLiteral(" | "))));

        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-92: the To-Do list highlights the active task (app.activeTodoRow), but Return in the
    // list opens the details of tasksView.currentIndex, which only follows mouse clicks. After
    // switching the active task with Alt+Down/Up, the tray or the mini player, Return opens the
    // details of a task that is not highlighted.
    void testReturnInTodoListOpensHighlightedActiveTask() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb92.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("KB92 List"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) {
            QVERIFY(controller.removeTask(false, 0));
        }
        controller.addNewTask(QStringLiteral("KB92 first task"));
        controller.addNewTask(QStringLiteral("KB92 second task"));
        QVERIFY(controller.updateTaskDetails(false, 0, QStringLiteral("KB92 details 1")));
        QVERIFY(controller.updateTaskDetails(false, 1, QStringLiteral("KB92 details 2")));
        controller.setActiveTodoRow(0);
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb92_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        QCoreApplication::processEvents();

        QObject* todoDialog = root->findChild<QObject*>(QStringLiteral("todoTaskDetailsDialog"));
        QObject* todoList = root->findChild<QObject*>(QStringLiteral("todoTasksView"));
        QVERIFY(todoDialog && todoList);

        // Same path as Alt+Down, the tray "next task" action and the mini player's next button.
        controller.switchToNextTask();
        QCOMPARE(controller.activeTodoRow(), 1);
        QCoreApplication::processEvents();

        QVERIFY(QMetaObject::invokeMethod(todoList, "forceActiveFocus"));
        QCoreApplication::processEvents();
        QTest::keyClick(mainWindow, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(todoDialog->property("visible").toBool(), true);
        QCOMPARE(todoDialog->property("taskDetails").toString(), QStringLiteral("KB92 details 2"));
        QVERIFY(QMetaObject::invokeMethod(todoDialog, "close"));

        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-93: Main.qml declares `Shortcut { sequence: "Ctrl+M" }` twice in the same window
    // (64b8b82 and a0ff6ae). Qt treats the sequence as ambiguous and emits
    // activatedAmbiguously() instead of activated(), so the documented Ctrl+M shortcut never
    // shows or hides the mini player.
    void testCtrlMTogglesMiniPlayer() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb93.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb93_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mainWindow = qobject_cast<QWindow*>(root.get());
        QVERIFY(mainWindow);
        mainWindow->show();
        mainWindow->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(mainWindow));

        QWindow* mini = qobject_cast<QWindow*>(root->findChild<QObject*>(QStringLiteral("miniPlayerWindow")));
        QVERIFY(mini);
        QCOMPARE(mini->isVisible(), false);

        QTest::keyClick(mainWindow, Qt::Key_M, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QCOMPARE(mini->isVisible(), true);

        mainWindow->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(mainWindow));
        QTest::keyClick(mainWindow, Qt::Key_M, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QCOMPARE(mini->isVisible(), false);

        mini->hide();
        mainWindow->hide();
        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-96: Under Wayland (KWin / KDE Plasma), regular xdg_toplevel windows cannot set
    // WindowStaysOnTopHint via standard xdg-shell protocols, and declaring MiniPlayerWindow
    // inside ApplicationWindow sets its QWindow/QObject parent to the main window. As a result,
    // the mini player is treated as a transient child: when switching to other application
    // windows the mini player drops behind them or disappears.
    // configureMiniPlayerWindow detaches the window as a true independent top-level window
    // (setParent(nullptr), setTransientParent(nullptr)), sets Qt::WindowStaysOnTopHint, and
    // invokes KWin scripting (keepAbove, onAllDesktops) when running under KWin/Wayland.
    void testMiniPlayerDetachAndAlwaysOnTopConfiguration() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb96.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);

        QWindow dummyParent;
        QWindow miniWindow(&dummyParent);
        miniWindow.setTransientParent(&dummyParent);
        QCOMPARE(miniWindow.parent(), &dummyParent);
        QCOMPARE(miniWindow.transientParent(), &dummyParent);

        controller.configureMiniPlayerWindow(&miniWindow, true);
        QVERIFY(miniWindow.parent() == nullptr);
        QVERIFY(miniWindow.transientParent() == nullptr);
        QVERIFY(miniWindow.flags().testFlag(Qt::WindowStaysOnTopHint));

        controller.configureMiniPlayerWindow(&miniWindow, false);
        QVERIFY(miniWindow.parent() == nullptr);
        QVERIFY(miniWindow.transientParent() == nullptr);
        QVERIFY(!miniWindow.flags().testFlag(Qt::WindowStaysOnTopHint));

        // Loading real Main.qml should configure miniPlayerWindow automatically on creation
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb96_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mini = qobject_cast<QWindow*>(root->findChild<QObject*>(QStringLiteral("miniPlayerWindow")));
        QVERIFY(mini);
        QVERIFY(mini->parent() == nullptr);
        QVERIFY(mini->transientParent() == nullptr);
        QVERIFY(mini->flags().testFlag(Qt::WindowStaysOnTopHint));

        // KB-96 strengthening: simulate compositor transient hierarchy and verify Main.qml
        // and MiniPlayerWindow.qml reconfigure the window on toggle and visibility changes
        QWindow* rootWin = qobject_cast<QWindow*>(root.get());
        QVERIFY(rootWin);
        mini->setTransientParent(rootWin);
        QCOMPARE(mini->transientParent(), rootWin);

        QVERIFY(QMetaObject::invokeMethod(root.get(), "toggleMiniPlayer"));
        QVERIFY(mini->transientParent() == nullptr);

        QVERIFY(QMetaObject::invokeMethod(mini, "toggleAlwaysOnTop"));
        QVERIFY(!mini->flags().testFlag(Qt::WindowStaysOnTopHint));

        QVERIFY(QMetaObject::invokeMethod(mini, "toggleAlwaysOnTop"));
        QVERIFY(mini->flags().testFlag(Qt::WindowStaysOnTopHint));

        root.reset();
        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }


    // KB-97: the KWin pin script runs over every window of the KDE session. It must change only the
    // mini player window of this process, never other applications' windows (substring captions such
    // as "VLC Mini-Player") or this app's own main window when it is resized below 150 px.
    // KB-131: the KB-124 caption heuristic (any own window whose caption contains "Mini"/"Міні" and
    // not "Inbox"/"Today") also pinned the main window of a list named e.g. "Mini sprint" and task
    // details dialogs titled after such a task, and the unpin pass cleared a pin the user set on them.
    void testKWinPinScriptTouchesOnlyOwnMiniPlayerWindow() {
        const QString miniTitle = QStringLiteral("Go for It — Mini Player");
        const qint64 ownPid = QCoreApplication::applicationPid();
        const qint64 foreignPid = ownPid + 1;

        struct FakeWindow {
            QString caption;
            QString resourceClass;
            qint64 pid;
            int height;
            bool keepAbove;
            bool onAllDesktops;
            bool skipTaskbar;
            bool skipPager;
        };
        const QList<FakeWindow> initial = {
            {miniTitle, QStringLiteral("go-for-it-qt"), ownPid, 90, false, false, false, false},
            {QStringLiteral("Go for It — Mini Player — Go for It Qt"), QStringLiteral("go-for-it-qt"), ownPid, 90, false, false, false, false},
            {miniTitle, QStringLiteral("go-for-it-qt"), 0, 90, false, false, false, false},
            {QStringLiteral("VLC Mini-Player"), QStringLiteral("vlc"), foreignPid, 300, false, false, false, false},
            // a foreign window the user pinned on their own: our unpin must not clear it
            {QStringLiteral("Spotify Mini Player"), QStringLiteral("spotify"), foreignPid, 200, true, true, false, false},
            {QStringLiteral("Mini Player review — Mozilla Firefox"), QStringLiteral("firefox"), foreignPid, 900, false, false, false, false},
            {QStringLiteral("Міні-плеєр — Chromium"), QStringLiteral("chromium"), foreignPid, 900, false, false, false, false},
            {QStringLiteral("Inbox — Go for It Qt"), QStringLiteral("go-for-it-qt"), ownPid, 120, false, false, false, false},
            // KB-131: own main window showing a list whose name contains "Mini", and an own task
            // details dialog titled after a task: neither is the mini player.
            {QStringLiteral("Mini sprint — Go for It Qt"), QStringLiteral("go-for-it-qt"), ownPid, 700, false, false, false, false},
            {QStringLiteral("Minimize memory usage"), QStringLiteral("go-for-it-qt"), ownPid, 500, false, false, false, false},
            {QStringLiteral("Міні-проєкт — Go for It Qt"), QStringLiteral("go-for-it-qt"), 0, 700, false, false, false, false},
            {QStringLiteral("Fix Go for It — Mini Player focus"), QStringLiteral("go-for-it-qt"), ownPid, 500, false, false, false, false},
        };

        QJSEngine engine;
        QJSValue wins = engine.newArray(initial.size());
        for (int i = 0; i < initial.size(); ++i) {
            const FakeWindow& f = initial.at(i);
            QJSValue w = engine.newObject();
            w.setProperty(QStringLiteral("caption"), f.caption);
            w.setProperty(QStringLiteral("resourceClass"), f.resourceClass);
            w.setProperty(QStringLiteral("pid"), static_cast<double>(f.pid));
            w.setProperty(QStringLiteral("height"), f.height);
            w.setProperty(QStringLiteral("keepAbove"), f.keepAbove);
            w.setProperty(QStringLiteral("onAllDesktops"), f.onAllDesktops);
            w.setProperty(QStringLiteral("skipTaskbar"), f.skipTaskbar);
            w.setProperty(QStringLiteral("skipPager"), f.skipPager);
            wins.setProperty(static_cast<quint32>(i), w);
        }
        engine.globalObject().setProperty(QStringLiteral("__gofiWindows"), wins);
        QJSValue setup = engine.evaluate(QStringLiteral(
            "var workspace = { windowList: function() { return __gofiWindows; } };"));
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));

        auto runScript = [&](bool alwaysOnTop) -> bool {
            const QJSValue result = engine.evaluate(DesktopIntegration::kwinPinScript(miniTitle, alwaysOnTop));
            if (result.isError()) {
                qWarning() << "KWin pin script failed:" << result.toString();
                return false;
            }
            return true;
        };
        auto prop = [&](int i, const char* name) {
            return wins.property(static_cast<quint32>(i)).property(QString::fromLatin1(name)).toBool();
        };
        auto verifyUntouched = [&](int i) -> bool {
            const FakeWindow& f = initial.at(i);
            const bool same = prop(i, "keepAbove") == f.keepAbove && prop(i, "onAllDesktops") == f.onAllDesktops
                && prop(i, "skipTaskbar") == f.skipTaskbar && prop(i, "skipPager") == f.skipPager;
            if (!same) {
                qWarning() << "window changed by the pin script:" << f.caption;
            }
            return same;
        };

        QVERIFY(runScript(true));
        for (int i = 0; i < 3; ++i) {
            QVERIFY2(prop(i, "keepAbove"), qPrintable(initial.at(i).caption));
            QVERIFY2(prop(i, "onAllDesktops"), qPrintable(initial.at(i).caption));
        }
        for (int i = 3; i < initial.size(); ++i) {
            QVERIFY2(verifyUntouched(i), qPrintable(initial.at(i).caption));
        }

        QVERIFY(runScript(false));
        for (int i = 0; i < 3; ++i) {
            QVERIFY2(!prop(i, "keepAbove"), qPrintable(initial.at(i).caption));
            QVERIFY2(!prop(i, "onAllDesktops"), qPrintable(initial.at(i).caption));
        }
        for (int i = 3; i < initial.size(); ++i) {
            QVERIFY2(verifyUntouched(i), qPrintable(initial.at(i).caption));
        }
    }


    // KB-142: the mini player position was never saved, so it reopened wherever the window system
    // put it. On Wayland a client cannot read or set its global position, so a KWin script places the
    // window and reports finished moves back over D-Bus.
    void testMiniPlayerTrackerScriptPlacesAndReportsOnlyOwnWindow() {
        const QString miniTitle = QStringLiteral("Go for It — Mini Player");
        const qint64 ownPid = QCoreApplication::applicationPid();
        QJSEngine engine;
        QJSValue setup = engine.evaluate(QStringLiteral(
            "var __calls = [];\n"
            "var __added = [];\n"
            "function callDBus() { __calls.push(Array.prototype.slice.call(arguments)); }\n"
            // Like KWin 6: reading frameGeometry yields a read-only copy, only assignment moves.
            "function makeWindow(caption, pid, resourceClass, x, y) {\n"
            "    var rect = { x: x, y: y, width: 440, height: 58 };\n"
            "    var w = { caption: caption, pid: pid, resourceClass: resourceClass, __finished: [] };\n"
            "    Object.defineProperty(w, \"frameGeometry\", {\n"
            "        get: function() { return Object.freeze({ x: rect.x, y: rect.y, width: rect.width, height: rect.height }); },\n"
            "        set: function(r) { rect = { x: r.x, y: r.y, width: r.width, height: r.height }; } });\n"
            "    w.interactiveMoveResizeFinished = { connect: function(f) { w.__finished.push(f); } };\n"
            "    return w;\n"
            "}\n"
            "var __windows = [\n"
            "    makeWindow(\"Go for It — Mini Player\", %1, \"go-for-it-qt\", 580, 421),\n"
            "    makeWindow(\"VLC Mini Player\", %2, \"vlc\", 10, 10),\n"
            "    makeWindow(\"Inbox — Go for It Qt\", %1, \"go-for-it-qt\", 30, 30)\n"
            "];\n"
            "var workspace = { windowList: function() { return __windows; },\n"
            "                  windowAdded: { connect: function(f) { __added.push(f); } } };\n")
            .arg(ownPid).arg(ownPid + 1));
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));

        const QString service = QStringLiteral(":1.42");
        QJSValue result = engine.evaluate(DesktopIntegration::kwinWindowTrackerScript(QStringLiteral("mini_player"), miniTitle, QPoint(700, 500), service));
        QVERIFY2(!result.isError(), qPrintable(result.toString()));
        auto geo = [&](const QString& expr) { return engine.evaluate(expr).toString(); };
        QCOMPARE(geo(QStringLiteral("JSON.stringify(__windows[0].frameGeometry)")),
                 QStringLiteral("{\"x\":700,\"y\":500,\"width\":440,\"height\":58}"));
        QCOMPARE(geo(QStringLiteral("JSON.stringify(__windows[1].frameGeometry)")),
                 QStringLiteral("{\"x\":10,\"y\":10,\"width\":440,\"height\":58}"));
        QCOMPARE(geo(QStringLiteral("JSON.stringify(__windows[2].frameGeometry)")),
                 QStringLiteral("{\"x\":30,\"y\":30,\"width\":440,\"height\":58}"));
        QCOMPARE(engine.evaluate(QStringLiteral("__windows[1].__finished.length + __windows[2].__finished.length")).toInt(), 0);

        // The user drags the mini player: the finished move is reported with whole coordinates.
        QJSValue moved = engine.evaluate(QStringLiteral(
            "__windows[0].frameGeometry = { x: 120.4, y: 80.6, width: 440, height: 58 };\n"
            "__windows[0].__finished.forEach(function(f) { f(); });\n"
            "JSON.stringify(__calls)"));
        QCOMPARE(moved.toString(),
                 QStringLiteral("[[\":1.42\",\"%1\",\"%2\",\"reportPosition\",\"mini_player\",120,81]]")
                     .arg(QString::fromLatin1(WindowPositionReceiver::ObjectPath), QString::fromLatin1(WindowPositionReceiver::Interface)));

        // A mini player mapped after the script started is placed too; a foreign one is not.
        QJSValue added = engine.evaluate(QStringLiteral(
            "var late = makeWindow(\"Go for It — Mini Player\", %1, \"go-for-it-qt\", 1, 2);\n"
            "var foreign = makeWindow(\"Go for It — Mini Player\", %2, \"other\", 3, 4);\n"
            "__added.forEach(function(f) { f(late); f(foreign); });\n"
            "JSON.stringify([late.frameGeometry.x, late.frameGeometry.y, foreign.frameGeometry.x, foreign.frameGeometry.y])")
            .arg(ownPid).arg(ownPid + 1));
        QCOMPARE(added.toString(), QStringLiteral("[700,500,3,4]"));

        // Without a saved position the window stays where KWin placed it, but moves are still reported.
        QJSEngine fresh;
        QJSValue setup2 = fresh.evaluate(QStringLiteral(
            "var __calls = [];\n"
            "function callDBus() { __calls.push(Array.prototype.slice.call(arguments)); }\n"
            "var w = { caption: \"Go for It — Mini Player\", pid: %1, __finished: [],\n"
            "          frameGeometry: { x: 580, y: 421, width: 440, height: 58 } };\n"
            "w.interactiveMoveResizeFinished = { connect: function(f) { w.__finished.push(f); } };\n"
            "var workspace = { windowList: function() { return [w]; }, windowAdded: { connect: function() {} } };\n").arg(ownPid));
        QVERIFY2(!setup2.isError(), qPrintable(setup2.toString()));
        QVERIFY(!fresh.evaluate(DesktopIntegration::kwinWindowTrackerScript(QStringLiteral("mini_player"), miniTitle, std::nullopt, service)).isError());
        QCOMPARE(fresh.evaluate(QStringLiteral("w.frameGeometry.x + \",\" + w.frameGeometry.y")).toString(), QStringLiteral("580,421"));
        QCOMPARE(fresh.evaluate(QStringLiteral("w.__finished.length")).toInt(), 1);
    }

    // Lists are switched from the toolbar: a button showing the current list opens a menu with the
    // views, every list (click: open it alone; checkbox: show it together with the others) and
    // "Manage lists…" for the overview page.
    void testToolbarListSwitcherChangesListsWithoutOverview() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("list_switcher.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString first = controller.listManager()->addList(QStringLiteral("Switcher One"));
        const QString second = controller.listManager()->addList(QStringLiteral("Switcher Two"));
        const QString third = controller.listManager()->addList(QStringLiteral("Switcher Three"));
        QVERIFY(!first.isEmpty() && !second.isEmpty() && !third.isEmpty());
        // Whatever lists a fresh database starts with also take part.
        QStringList allIds;
        for (int i = 0; i < controller.listManager()->rowCount(); ++i) {
            allIds << controller.listManager()->entry(i).id;
        }
        controller.selectListById(first);
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("list_switcher_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));

        QObject* button = root->findChild<QObject*>(QStringLiteral("listSwitcherButton"));
        QVERIFY(button);
        QVERIFY(button->property("visible").toBool());
        QCOMPARE(button->property("text").toString(), QStringLiteral("Switcher One ▾"));

        QObject* menu = root->findChild<QObject*>(QStringLiteral("listSwitcherMenu"));
        QVERIFY(menu);
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_VERIFY(menu->property("opened").toBool());

        auto menuItem = [&](const QString& name) -> QQuickItem* {
            const int count = menu->property("count").toInt();
            for (int i = 0; i < count; ++i) {
                QQuickItem* item = nullptr;
                QMetaObject::invokeMethod(menu, "itemAt", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, i));
                if (item && item->objectName() == name) return item;
            }
            return nullptr;
        };
        auto checkFor = [&](const QString& listId) -> QObject* {
            QQuickItem* item = menuItem(QStringLiteral("listSwitcherItem_") + listId);
            return item ? item->findChild<QObject*>(QStringLiteral("listSwitcherCheck_") + listId) : nullptr;
        };
        auto activeSet = [&]() {
            const QStringList ids = controller.activeListIds();
            return QSet<QString>(ids.begin(), ids.end());
        };
        auto checked = [&](const QString& listId) {
            QObject* check = checkFor(listId);
            return check && check->property("checked").toBool();
        };
        QVERIFY(menuItem(QStringLiteral("listSwitcherItem_") + second));
        QVERIFY(checkFor(first));
        QVERIFY(checked(first));
        QVERIFY(!checked(second));

        // Clicking a list name opens that list alone.
        QVERIFY(QMetaObject::invokeMethod(menuItem(QStringLiteral("listSwitcherItem_") + second), "triggered"));
        QCOMPARE(controller.currentListId(), second);
        QVERIFY(!controller.isMultiListView());
        QVERIFY(!controller.showingOverview());
        QCOMPARE(button->property("text").toString(), QStringLiteral("Switcher Two ▾"));
        QVERIFY(checked(second));
        QVERIFY(!checked(first));

        // Checkboxes add lists to the view and remove them again. A real click on a checkbox keeps
        // the menu open (only the list name closes it).
        QQuickWindow* window = qobject_cast<QQuickWindow*>(root.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QVERIFY(QMetaObject::invokeMethod(button, "clicked"));
        QTRY_VERIFY(menu->property("opened").toBool());
        auto clickCentre = [&](QObject* target) {
            QQuickItem* item = qobject_cast<QQuickItem*>(target);
            QVERIFY(item);
            QTRY_VERIFY(item->isVisible() && item->width() > 0);
            const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
            QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centre.toPoint());
        };
        clickCentre(checkFor(third));
        QTRY_VERIFY(controller.isMultiListView());
        QCOMPARE(controller.activeListIds(), (QStringList{second, third}));
        QTest::qWait(300);
        QVERIFY(menu->property("opened").toBool());
        QVERIFY(controller.isMultiListView());
        QCOMPARE(controller.activeListIds(), (QStringList{second, third}));
        QVERIFY(checked(second));
        QVERIFY(checked(third));
        QVERIFY(QMetaObject::invokeMethod(checkFor(first), "clicked"));
        QCOMPARE(activeSet(), (QSet<QString>{first, second, third}));
        QVERIFY(checked(first));
        QVERIFY(QMetaObject::invokeMethod(checkFor(second), "clicked"));
        QCOMPARE(activeSet(), (QSet<QString>{first, third}));
        QVERIFY(!checked(second));
        QVERIFY(QMetaObject::invokeMethod(checkFor(third), "clicked"));
        QVERIFY(!controller.isMultiListView());
        QCOMPARE(controller.currentListId(), first);
        // The last shown list cannot be unchecked.
        QVERIFY(QMetaObject::invokeMethod(checkFor(first), "clicked"));
        QVERIFY(!controller.isMultiListView());
        QCOMPARE(controller.currentListId(), first);
        QVERIFY(checked(first));

        // "All Lists" checks every list; unchecking one shows the others.
        controller.showAllLists();
        for (const QString& id : allIds) {
            QVERIFY2(checked(id), qPrintable(id));
        }
        QVERIFY(QMetaObject::invokeMethod(checkFor(second), "clicked"));
        QStringList expected = allIds;
        expected.removeAll(second);
        QCOMPARE(controller.activeListIds(), expected.size() == 1 ? QStringList{} : expected);

        // A real click on a list name opens it alone and closes the menu.
        QTRY_VERIFY(menu->property("opened").toBool());
        QQuickItem* thirdItem = menuItem(QStringLiteral("listSwitcherItem_") + third);
        QVERIFY(thirdItem);
        const QPointF nameAt = thirdItem->mapToScene(QPointF(thirdItem->width() - 20, thirdItem->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, nameAt.toPoint());
        QTRY_VERIFY(!menu->property("opened").toBool());
        QVERIFY(!controller.isMultiListView());
        QCOMPARE(controller.currentListId(), third);

        QObject* manage = menuItem(QStringLiteral("listSwitcherManage"));
        QVERIFY(manage);
        QVERIFY(QMetaObject::invokeMethod(manage, "triggered"));
        QVERIFY(controller.showingOverview());
        QVERIFY(!button->property("visible").toBool());
    }

    // KB-144: the mini player's pin button said "Always on Top Mini-Player (Ctrl+M)", but it only
    // toggles keeping the window on top, and Ctrl+M shows/hides the mini player instead.
    void testMiniPlayerPinButtonHintDescribesTheToggle() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb144.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb144_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QObject* mini = root->findChild<QObject*>(QStringLiteral("miniPlayerWindow"));
        QObject* pin = root->findChild<QObject*>(QStringLiteral("miniAlwaysOnTopToggle"));
        QVERIFY(mini && pin);

        QVERIFY(mini->property("alwaysOnTop").toBool());
        QCOMPARE(pin->property("hint").toString(), QCoreApplication::translate("MiniPlayerWindow", "Stop keeping the mini player on top"));
        QVERIFY(QMetaObject::invokeMethod(pin, "clicked"));
        QVERIFY(!mini->property("alwaysOnTop").toBool());
        QCOMPARE(pin->property("hint").toString(), QCoreApplication::translate("MiniPlayerWindow", "Keep the mini player on top of other windows"));
        QVERIFY(QMetaObject::invokeMethod(pin, "clicked"));
        QVERIFY(mini->property("alwaysOnTop").toBool());
    }

    // KB-147: the timer view's ambient sound combo took its names from a one-shot availableModes()
    // call, so after switching the UI language it kept showing the old language.
    void testAmbientComboFollowsLanguageChange() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb147_qml.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString previousLanguage = controller.settings()->language();
        auto restore = qScopeGuard([&] {
            controller.settings()->setLanguage(previousLanguage);
            controller.ambient()->setAmbientMode(QStringLiteral("none"));
        });
        controller.settings()->setLanguage(QStringLiteral("en"));
        controller.ambient()->setAmbientMode(QStringLiteral("rain"));

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb147_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QObject* combo = root->findChild<QObject*>(QStringLiteral("timerAmbientCombo"));
        QVERIFY(combo);
        QTRY_COMPARE(combo->property("currentText").toString(), QStringLiteral("Gentle Rain (Rainfall)"));

        controller.settings()->setLanguage(QStringLiteral("de"));
        const QString german = QCoreApplication::translate("AmbientSoundService", "Gentle Rain (Rainfall)");
        QVERIFY(german != QStringLiteral("Gentle Rain (Rainfall)"));
        QTRY_COMPARE(combo->property("currentText").toString(), german);
        QCOMPARE(controller.ambient()->ambientMode(), QStringLiteral("rain"));
        QCOMPARE(controller.ambient()->ambientModeName(), german);
    }

    // KB-152: double-clicking a task to read its details also made it the active task, because the
    // first click of the double-click activated it, which stopped the timer running on another task.
    // While the timer runs, a click now activates the task only after the double-click interval.
    void testDoubleClickDetailsKeepsRunningTimer() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb152.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QString listId = controller.listManager()->addList(QStringLiteral("KB152"));
        controller.selectListById(listId);
        while (controller.todoProxyModel()->rowCount() > 0) QVERIFY(controller.removeTask(false, 0));
        controller.addNewTask(QStringLiteral("kb152 timed task"));
        controller.addNewTask(QStringLiteral("kb152 other task"));
        QVERIFY(controller.updateTaskDetails(false, 1, QStringLiteral("KB152 other details")));
        controller.setActiveTodoRow(0);
        controller.setShowingOverview(false);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb152_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QQuickWindow* window = qobject_cast<QQuickWindow*>(root.get());
        QVERIFY(window);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QObject* listView = root->findChild<QObject*>(QStringLiteral("todoListView"));
        QObject* dialog = root->findChild<QObject*>(QStringLiteral("todoTaskDetailsDialog"));
        QVERIFY(listView && dialog);
        auto rowCentre = [&](int proxyRow) {
            QVariant v;
            [&] { QVERIFY(QMetaObject::invokeMethod(listView, "delegateAt", Q_RETURN_ARG(QVariant, v), Q_ARG(QVariant, proxyRow))); }();
            QQuickItem* item = qobject_cast<QQuickItem*>(v.value<QObject*>());
            return item ? item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint() : QPoint();
        };
        const int timedRow = controller.activeTodoRow();
        const QPoint other = rowCentre(controller.todoProxyModel()->mapFromSourceRow(1 - timedRow));
        QVERIFY(!other.isNull());

        controller.timer()->start();
        QVERIFY(controller.timer()->isRunning());
        QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, other);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("taskDetails").toString(), QStringLiteral("KB152 other details"));
        QTest::qWait(QGuiApplication::styleHints()->mouseDoubleClickInterval() + 200);
        QVERIFY2(controller.timer()->isRunning(), "a double-click to view details stopped the timer");
        QCOMPARE(controller.activeTodoRow(), timedRow);
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));

        // A single click still switches the active task (and stops the timer), after the interval.
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, other);
        QTRY_COMPARE(controller.activeTodoRow(), 1 - timedRow);
        QVERIFY(!controller.timer()->isRunning());
        controller.timer()->stop();
    }

    // KB-142 on platforms where Qt knows window positions (X11; here offscreen): Main.qml's mini
    // player reopens where it was and saves where the user moves it.
    void testMiniPlayerWindowRestoresAndSavesItsPosition() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb142_qml.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        const QRect area = QGuiApplication::primaryScreen()->availableGeometry();
        const QPoint saved = area.topLeft() + QPoint(50, 60);
        controller.settings()->setMiniPlayerPosition(saved);

        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb142_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QWindow* mini = qobject_cast<QWindow*>(root->findChild<QObject*>(QStringLiteral("miniPlayerWindow")));
        QVERIFY(mini);

        QVERIFY(QMetaObject::invokeMethod(root.get(), "toggleMiniPlayer"));
        QVERIFY(mini->isVisible());
        QTRY_COMPARE(mini->position(), saved);

        const QPoint moved = area.topLeft() + QPoint(120, 90);
        mini->setPosition(moved);
        QTRY_COMPARE(controller.settings()->miniPlayerPosition(), std::optional<QPoint>(moved));

        // Hidden and shown again (as the tray toggle does): it comes back at the moved position.
        QVERIFY(QMetaObject::invokeMethod(root.get(), "toggleMiniPlayer"));
        QVERIFY(!mini->isVisible());
        mini->setPosition(area.topLeft());
        QCOMPARE(controller.settings()->miniPlayerPosition(), std::optional<QPoint>(moved));
        QVERIFY(QMetaObject::invokeMethod(root.get(), "toggleMiniPlayer"));
        QTRY_COMPARE(mini->position(), moved);
    }

    // KB-148: the main window's position was not restored on Wayland either: Qt reports 0,0 there,
    // so it was saved as 0,0 and setting x/y is ignored. A tracker script with the "main" role
    // places and reports the main window, by its current title, and leaves the mini player alone.
    void testMainWindowTrackerScriptPlacesOnlyTheMainWindow() {
        const qint64 ownPid = QCoreApplication::applicationPid();
        QJSEngine engine;
        QJSValue setup = engine.evaluate(QStringLiteral(
            "var __calls = [];\n"
            "function callDBus() { __calls.push(Array.prototype.slice.call(arguments)); }\n"
            "function makeWindow(caption, x, y) {\n"
            "    var rect = { x: x, y: y, width: 440, height: 600 };\n"
            "    var w = { caption: caption, pid: %1, resourceClass: \"go-for-it-qt\", __finished: [] };\n"
            "    Object.defineProperty(w, \"frameGeometry\", {\n"
            "        get: function() { return Object.freeze({ x: rect.x, y: rect.y, width: rect.width, height: rect.height }); },\n"
            "        set: function(r) { rect = { x: r.x, y: r.y, width: r.width, height: r.height }; } });\n"
            "    w.interactiveMoveResizeFinished = { connect: function(f) { w.__finished.push(f); } };\n"
            "    return w;\n"
            "}\n"
            "var main = makeWindow(\"Inbox — Go for It Qt\", 580, 146);\n"
            "var mini = makeWindow(\"Go for It — Mini Player\", 580, 421);\n"
            "var workspace = { windowList: function() { return [main, mini]; }, windowAdded: { connect: function() {} } };\n")
            .arg(ownPid));
        QVERIFY2(!setup.isError(), qPrintable(setup.toString()));
        QJSValue result = engine.evaluate(DesktopIntegration::kwinWindowTrackerScript(
            QStringLiteral("main"), QStringLiteral("Inbox — Go for It Qt"), QPoint(40, 60), QStringLiteral(":1.7")));
        QVERIFY2(!result.isError(), qPrintable(result.toString()));
        QCOMPARE(engine.evaluate(QStringLiteral("main.frameGeometry.x + \",\" + main.frameGeometry.y")).toString(), QStringLiteral("40,60"));
        QCOMPARE(engine.evaluate(QStringLiteral("mini.frameGeometry.x + \",\" + mini.frameGeometry.y")).toString(), QStringLiteral("580,421"));
        QCOMPARE(engine.evaluate(QStringLiteral("mini.__finished.length")).toInt(), 0);
        QJSValue moved = engine.evaluate(QStringLiteral(
            "main.frameGeometry = { x: 900, y: 80, width: 440, height: 600 };\n"
            "main.__finished.forEach(function(f) { f(); });\n"
            "JSON.stringify(__calls[0].slice(3))"));
        QCOMPARE(moved.toString(), QStringLiteral("[\"reportPosition\",\"main\",900,80]"));
    }

    // KB-148: on Wayland Qt reports the main window at 0,0, so saving that position made the next
    // start try to put it in the top-left corner. Only platforms that know positions save them.
    void testMainWindowGeometrySavesPositionOnlyWherePlatformKnowsIt() {
        QVERIFY(AppController::platformReportsWindowPosition(QStringLiteral("xcb")));
        QVERIFY(AppController::platformReportsWindowPosition(QStringLiteral("offscreen")));
        QVERIFY(!AppController::platformReportsWindowPosition(QStringLiteral("wayland")));
        QVERIFY(!AppController::platformReportsWindowPosition(QStringLiteral("wayland-egl")));

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb148_geometry.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        controller.settings()->setWindowPosition(QPoint(-1, -1));
        QWindow win;
        win.setGeometry(QRect(QPoint(70, 80), QSize(500, 600)));
        controller.persistMainWindowGeometry(&win);
        QCOMPARE(controller.settings()->windowSize(), QSize(500, 600));
        QCOMPARE(controller.settings()->windowPosition(), QPoint(70, 80));
    }

    // KB-150: on Wayland desktops other than KDE Plasma the pin button did nothing (the compositor
    // ignores Qt::WindowStaysOnTopHint); it is hidden there.
    void testWindowPinningSupportedOnlyWhereItWorks() {
        QVERIFY(AppController::windowPinningSupportedOn(QStringLiteral("xcb"), false));
        QVERIFY(AppController::windowPinningSupportedOn(QStringLiteral("wayland"), true));
        QVERIFY(!AppController::windowPinningSupportedOn(QStringLiteral("wayland"), false));
        QVERIFY(!AppController::windowPinningSupportedOn(QStringLiteral("wayland-egl"), false));

        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb150.db"));
        QFile::remove(dbPath);
        AppController controller(QString(), dbPath);
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &controller);
        engine.rootContext()->setContextProperty(QStringLiteral("showAboutOnStart"), false);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb150_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/Main.qml")));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY2(root, qPrintable(comp.errorString()));
        QObject* pin = root->findChild<QObject*>(QStringLiteral("miniAlwaysOnTopToggle"));
        QVERIFY(pin);
        // offscreen reports positions like X11, so pinning counts as supported and the button stays.
        QVERIFY(controller.windowPinningSupported());
        QVERIFY(QMetaObject::invokeMethod(root.get(), "toggleMiniPlayer"));
        QTRY_VERIFY(pin->property("visible").toBool());
    }

    void testRestorableWindowPositionNeedsAVisibleScreen() {
        const QSize size(440, 58);
        const QList<QRect> screens = {QRect(0, 0, 1920, 1080), QRect(1920, 0, 2560, 1440)};
        QCOMPARE(DesktopIntegration::restorableWindowPosition(std::nullopt, size, screens), std::nullopt);
        QCOMPARE(DesktopIntegration::restorableWindowPosition(QPoint(700, 500), size, screens), QPoint(700, 500));
        QCOMPARE(DesktopIntegration::restorableWindowPosition(QPoint(3000, 1200), size, screens), QPoint(3000, 1200));
        // Saved on a monitor that is gone now: let the window system place it.
        QCOMPARE(DesktopIntegration::restorableWindowPosition(QPoint(5000, 200), size, screens), std::nullopt);
        QCOMPARE(DesktopIntegration::restorableWindowPosition(QPoint(-2000, 100), size, screens), std::nullopt);
        // Mostly off the screen edge (centre outside): not restored either.
        QCOMPARE(DesktopIntegration::restorableWindowPosition(QPoint(1700, 1060), size, {QRect(0, 0, 1920, 1080)}), std::nullopt);
    }

    void testWindowPositionReportOverDBusIsSaved() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString appName = QStringLiteral("kb142_app");
        const QString kwinName = QStringLiteral("kb142_kwin");
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb142_report.db"));
        QFile::remove(dbPath);
        {
            AppController controller(QString(), dbPath);
            QDBusConnection appConn = QDBusConnection::connectToBus(bus.address, appName);
            QDBusConnection kwinConn = QDBusConnection::connectToBus(bus.address, kwinName);
            QVERIFY(appConn.isConnected());
            QVERIFY(kwinConn.isConnected());
            WindowPositionReceiver receiver;
            QObject::connect(&receiver, &WindowPositionReceiver::positionReported,
                             controller.desktopIntegration(), &DesktopIntegration::windowPositionReported);
            QVERIFY(appConn.registerObject(QString::fromLatin1(WindowPositionReceiver::ObjectPath), &receiver,
                                           QDBusConnection::ExportScriptableSlots));

            // What KWin's callDBus sends: the role and two integers to the app's unique bus name.
            auto report = [&](const QString& role, int x, int y) {
                QDBusMessage call = QDBusMessage::createMethodCall(appConn.baseService(),
                    QString::fromLatin1(WindowPositionReceiver::ObjectPath),
                    QString::fromLatin1(WindowPositionReceiver::Interface), QStringLiteral("reportPosition"));
                call << role << x << y;
                return kwinConn.call(call, QDBus::BlockWithGui, 3000);
            };
            QDBusMessage reply = report(QStringLiteral("mini_player"), 1234, 56);
            QVERIFY2(reply.type() == QDBusMessage::ReplyMessage, qPrintable(reply.errorMessage()));
            QCOMPARE(controller.settings()->miniPlayerPosition(), std::optional<QPoint>(QPoint(1234, 56)));
            QCOMPARE(controller.settings()->mainWindowPosition(), std::nullopt);

            // KB-148: the main window's position goes to its own key; unknown roles are ignored.
            reply = report(QStringLiteral("main"), 300, 120);
            QVERIFY2(reply.type() == QDBusMessage::ReplyMessage, qPrintable(reply.errorMessage()));
            QCOMPARE(controller.settings()->mainWindowPosition(), std::optional<QPoint>(QPoint(300, 120)));
            QCOMPARE(controller.settings()->miniPlayerPosition(), std::optional<QPoint>(QPoint(1234, 56)));
            reply = report(QStringLiteral("bogus"), 1, 2);
            QVERIFY2(reply.type() == QDBusMessage::ReplyMessage, qPrintable(reply.errorMessage()));
            QCOMPARE(controller.settings()->mainWindowPosition(), std::optional<QPoint>(QPoint(300, 120)));
            QCOMPARE(controller.settings()->miniPlayerPosition(), std::optional<QPoint>(QPoint(1234, 56)));
            appConn.unregisterObject(QString::fromLatin1(WindowPositionReceiver::ObjectPath));
        }
        QDBusConnection::disconnectFromBus(appName);
        QDBusConnection::disconnectFromBus(kwinName);
    }

    // KB-149: KWin 6.8's loadScript returns the number of loaded scripts as the id, so after any
    // unload a new script gets the id (and /Scripting/Script<id> path) of a script that is still
    // running. Calling run() on that path re-ran the old script and the new one never ran: with a
    // window tracker loaded, pin scripts were silently dropped. Scripting.start() runs every loaded
    // script that has not started yet, whatever its id.
    void testKWinScriptsRunDespiteRepeatedIds() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("kb149_fake_kwin");
        const QString clientName = QStringLiteral("kb149_client");
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.kde.KWin");
            FakeKWinScripting kwin(fakeConn);
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerObject(QStringLiteral("/Scripting"), &kwin, QDBusConnection::ExportScriptableSlots));

            // Two trackers (ids 0 and 1), then the first is unloaded: one script, id 1, still runs.
            const QString trackerA = QStringLiteral("// tracker A\\n");
            const QString trackerB = QStringLiteral("// tracker B\\n");
            DesktopIntegration::startKWinScript(trackerA, clientConn, service, QStringLiteral("kb149_a"));
            QTRY_COMPARE_WITH_TIMEOUT(kwin.executed.size(), 1, 3000);
            DesktopIntegration::startKWinScript(trackerB, clientConn, service, QStringLiteral("kb149_b"));
            QTRY_COMPARE_WITH_TIMEOUT(kwin.executed.size(), 2, 3000);
            DesktopIntegration::unloadKWinScript(clientConn, service, QStringLiteral("kb149_a"));
            QTRY_COMPARE_WITH_TIMEOUT(kwin.unloads, 1, 3000);

            // The next script gets id 1 again; it must still be evaluated.
            const QString pin = DesktopIntegration::kwinPinScript(QStringLiteral("Go for It — Mini Player"), true);
            DesktopIntegration::runKWinScript(pin, clientConn, service);
            QTRY_VERIFY_WITH_TIMEOUT(kwin.executed.contains(pin), 3000);
            QCOMPARE(kwin.executed.count(trackerB), 1);
            QCOMPARE(kwin.unreadable, 0);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
    }

    void testKWinTrackerScriptStaysLoadedUntilUnloaded() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("kb142_fake_kwin");
        const QString clientName = QStringLiteral("kb142_client");
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.kde.KWin");
            FakeKWinScripting kwin(fakeConn);
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerObject(QStringLiteral("/Scripting"), &kwin, QDBusConnection::ExportScriptableSlots));

            const QString script = DesktopIntegration::kwinWindowTrackerScript(QStringLiteral("mini_player"),
                QStringLiteral("Go for It — Mini Player"), QPoint(10, 20), clientConn.baseService());
            DesktopIntegration::startKWinScript(script, clientConn, service, QStringLiteral("gofi_miniplayer_test"));
            QTRY_COMPARE_WITH_TIMEOUT(kwin.executed, QStringList{script}, 3000);
            QTest::qWait(200);
            QCOMPARE(kwin.unloads, 0);
            QCOMPARE(kwin.unreadable, 0);

            DesktopIntegration::unloadKWinScript(clientConn, service, QStringLiteral("gofi_miniplayer_test"));
            QTRY_COMPARE_WITH_TIMEOUT(kwin.unloads, 1, 3000);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
    }

    // KB-140: every configureMiniPlayerWindow call scheduled KWin pin retries (80..1000 ms) with the
    // state captured at call time and nothing cancelled them. Unpinning shortly after the mini player
    // is shown let the earlier call's "pin" retries run after the "unpin" script, so the window was
    // kept above again while the button showed it unpinned.
    void testKWinPinRetriesOfOlderStateAreCancelled() {
        QWindow win;
        win.setTitle(QStringLiteral("Go for It — Mini Player"));
        const QString pinScript = DesktopIntegration::kwinPinScript(win.title(), true);
        const QString unpinScript = DesktopIntegration::kwinPinScript(win.title(), false);
        QStringList executed;
        const auto record = [&executed](const QString& script) { executed.append(script); };

        DesktopIntegration::schedulePinScript(&win, true, record);
        QTest::qWait(150);
        DesktopIntegration::schedulePinScript(&win, false, record);
        const qsizetype unpinStart = executed.size();
        QCOMPARE(executed.value(unpinStart - 1), unpinScript);
        QTest::qWait(1300);

        // Immediate pin + its 80 ms retry, then the unpin call with all four of its retries.
        QCOMPARE(executed.count(unpinScript), 5);
        for (qsizetype i = unpinStart; i < executed.size(); ++i) {
            QVERIFY2(executed.at(i) != pinScript,
                     qPrintable(QStringLiteral("stale pin retry ran after unpin at position %1").arg(i)));
        }
        QCOMPARE(executed.last(), unpinScript);

        // Retries die with the window.
        executed.clear();
        {
            auto shortLived = std::make_unique<QWindow>();
            DesktopIntegration::schedulePinScript(shortLived.get(), true, record);
        }
        QTest::qWait(1100);
        QCOMPARE(executed.size(), 1);
    }

    // KB-102: since KB-100 (177089d) executeKWinPinScript keeps the temporary script file only in
    // the loadScript reply handler, so the file is deleted right after `run` is sent. KWin's
    // Script::run() reads the file asynchronously and answers only after evaluating it, so it finds
    // no file and never runs the pin script. The plugin name (`gofi_pin_<pid>_<msecs>`) is also
    // reused by calls in the same millisecond (one mini player show calls it twice): KWin answers
    // -1, the code runs /Scripting/Script-1 and then unloads the *first* script by that name.
    void testKWinScriptFileStaysReadableUntilRunAndNamesAreUnique() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("kb102_fake_kwin");
        const QString clientName = QStringLiteral("kb102_client");
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.kde.KWin");
            FakeKWinScripting kwin(fakeConn);
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerObject(QStringLiteral("/Scripting"), &kwin, QDBusConnection::ExportScriptableSlots));

            const QString title = QStringLiteral("Go for It — Mini Player");
            const QString pinScript = DesktopIntegration::kwinPinScript(title, true);
            const QString unpinScript = DesktopIntegration::kwinPinScript(title, false);

            // 1. One script: KWin must be able to read and evaluate it.
            DesktopIntegration::runKWinScript(pinScript, clientConn, service);
            QTRY_VERIFY_WITH_TIMEOUT(kwin.unloads >= 1, 3000);
            QCOMPARE(kwin.unreadable, 0);
            QCOMPARE(kwin.executed, QStringList{pinScript});

            // 2. Two scripts started in the same event-loop pass (as the mini player does on show):
            //    both must be evaluated.
            kwin.executed.clear();
            DesktopIntegration::runKWinScript(pinScript, clientConn, service);
            DesktopIntegration::runKWinScript(unpinScript, clientConn, service);
            QTRY_VERIFY_WITH_TIMEOUT(kwin.unloads >= 3, 3000);
            QTest::qWait(100);
            QCOMPARE(kwin.unreadable, 0);
            QCOMPARE(kwin.executed.size(), 2);
            QVERIFY(kwin.executed.contains(pinScript));
            QVERIFY(kwin.executed.contains(unpinScript));

            fakeConn.unregisterObject(QStringLiteral("/Scripting"));
            fakeConn.unregisterService(service);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
    }


    // KB-117: TaskDetailsDialog.qml and TuiApp reported comment as posted and displayed it even
    // when database save failed (AppController::addTaskCommentById / addTaskComment returned false).
    void testPostCommentDoesNotDisplayCommentWhenDbSaveFails() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("kb117_comment.db"));
        QFile::remove(dbPath);
        AppController ctrl(QString(), dbPath);
        const QString list = ctrl.listManager()->addList(QStringLiteral("KB117"));
        ctrl.selectListById(list);

        // The TUI path is covered by testTuiCommentReportsDbFailureForExistingTask (KB-120): a new list gets
        // default tasks, so a TUI ":comment" here would legitimately succeed.

        // QML verification: TaskDetailsDialog must not append comment or clear text area on failure
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("app"), &ctrl);
        const QString qmlRoot = m_testSandbox.filePath(QStringLiteral("kb117_qml"));
        QVERIFY(copyBuiltQmlTree(qmlRoot));
        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlRoot + QStringLiteral("/dialogs/TaskDetailsDialog.qml")));
        std::unique_ptr<QObject> dialog(comp.create());
        QVERIFY2(dialog, qPrintable(comp.errorString()));

        // Target non-existent task ID so DB save fails
        dialog->setProperty("taskId", 999999);
        dialog->setProperty("taskRow", -1);
        QObject* area = nullptr;
        QObject* postBtn = nullptr;
        for (QObject* c : dialog->findChildren<QObject*>()) {
            if (c->property("placeholderText").isValid() && c->property("wrapMode").isValid()) {
                area = c;
            }
            if (c->inherits("QQuickAbstractButton")) {
                const QString txt = c->property("text").toString();
                if (txt.contains(QStringLiteral("💬")) || txt.contains(QStringLiteral("Post Comment")) || txt.contains(QStringLiteral("Додати коментар"))) {
                    postBtn = c;
                }
            }
        }
        QVERIFY(area);
        QVERIFY(postBtn);
        area->setProperty("text", QStringLiteral("Failing Comment"));

        QVERIFY(QMetaObject::invokeMethod(postBtn, "clicked"));

        const QVariantList comments = dialog->property("taskComments").toList();
        QCOMPARE(comments.size(), 0);
        QCOMPARE(area->property("text").toString(), QStringLiteral("Failing Comment"));

        DatabaseManager::instance().close();
        QFile::remove(dbPath);
    }

};

QTEST_MAIN(TestQml)
#include "tst_qml.moc"
