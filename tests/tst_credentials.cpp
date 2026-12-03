#include "TestSupport.h"
#include <QDBusConnectionInterface>
#include <QScopeGuard>

#include "core/AppController.h"
#include "core/CredentialStore.h"
#include "core/DatabaseManager.h"
#include "core/ListManagerModel.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTcpServer>
#include <QtTest>
#include <memory>

using namespace gofi;

namespace {

// A FakeSecretService on a private bus, wired into CredentialStore for the lifetime of the object.
struct FakeKeyring {
    FakeKeyring(const PrivateDBus& bus, const QString& prefix, const QString& credsPath)
        : fakeName(prefix + QStringLiteral("_fake")), clientName(prefix + QStringLiteral("_client")) {
        fakeConn = std::make_unique<QDBusConnection>(QDBusConnection::connectToBus(bus.address, fakeName));
        clientConn = std::make_unique<QDBusConnection>(QDBusConnection::connectToBus(bus.address, clientName));
        ok = fakeConn->isConnected() && clientConn->isConnected()
            && fakeConn->registerService(service)
            && fakeConn->registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fake, QDBusConnection::SubPath);
        auto& store = gofi::CredentialStore::instance();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(credsPath);
        store.setDBusConnection(*clientConn, service);
    }
    ~FakeKeyring() {
        auto& store = gofi::CredentialStore::instance();
        store.resetDBusConnection();
        store.setFallbackFilePath(QString());
        fakeConn->unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
        fakeConn->unregisterService(service);
        fakeConn.reset();
        clientConn.reset();
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
    }
    const QString service = QStringLiteral("org.freedesktop.secrets");
    QString fakeName;
    QString clientName;
    std::unique_ptr<QDBusConnection> fakeConn;
    std::unique_ptr<QDBusConnection> clientConn;
    FakeSecretService fake;
    bool ok = false;
};

QByteArray fileContents(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

gofi::TodoListEntry trackerEntry(const QString& id, const QString& token) {
    gofi::TodoListEntry entry;
    entry.id = id;
    entry.name = QStringLiteral("Tracker %1").arg(id);
    entry.provider = QStringLiteral("GitHub");
    entry.serverUrl = QStringLiteral("https://example.invalid");
    entry.apiToken = token;
    return entry;
}

} // namespace

class TestCredentials : public QObject {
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

    void testCredentialStoreFallbackFileOperationsAndPermissions() {
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("test_creds.json"));
        QFile::remove(credsPath);

        auto& store = gofi::CredentialStore::instance();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(credsPath);

        // Store tokens
        QVERIFY(store.storeToken(QStringLiteral("list_gh"), QStringLiteral("ghp_test123456789")));
        QVERIFY(store.storeToken(QStringLiteral("list_jira"), QStringLiteral("jira_secret_token")));

        // Verify file exists
        QVERIFY(QFile::exists(credsPath));

        // Verify strict 0600 file permissions (read/write owner only, no group or other access)
        const QFile::Permissions perms = QFile::permissions(credsPath);
        QVERIFY(perms & QFileDevice::ReadOwner);
        QVERIFY(perms & QFileDevice::WriteOwner);
        QVERIFY(!(perms & QFileDevice::ReadGroup));
        QVERIFY(!(perms & QFileDevice::WriteGroup));
        QVERIFY(!(perms & QFileDevice::ReadOther));
        QVERIFY(!(perms & QFileDevice::WriteOther));

        // Load tokens
        QCOMPARE(store.loadToken(QStringLiteral("list_gh")), QStringLiteral("ghp_test123456789"));
        QCOMPARE(store.loadToken(QStringLiteral("list_jira")), QStringLiteral("jira_secret_token"));

        // Verify JSON document structure
        {
            QFile f(credsPath);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
            f.close();
            QVERIFY(doc.isObject());
            QCOMPARE(doc.object().value(QStringLiteral("version")).toInt(), 1);
            const QJsonObject tokens = doc.object().value(QStringLiteral("tokens")).toObject();
            QCOMPARE(tokens.value(QStringLiteral("list_gh")).toString(), QStringLiteral("ghp_test123456789"));
            QCOMPARE(tokens.value(QStringLiteral("list_jira")).toString(), QStringLiteral("jira_secret_token"));
        }

        // Update token
        QVERIFY(store.storeToken(QStringLiteral("list_gh"), QStringLiteral("ghp_updated987654321")));
        QCOMPARE(store.loadToken(QStringLiteral("list_gh")), QStringLiteral("ghp_updated987654321"));

        // Delete token
        QVERIFY(store.deleteToken(QStringLiteral("list_jira")));
        QVERIFY(store.loadToken(QStringLiteral("list_jira")).isEmpty());
        QCOMPARE(store.loadToken(QStringLiteral("list_gh")), QStringLiteral("ghp_updated987654321"));

        QVERIFY(store.deleteToken(QStringLiteral("list_gh")));
        QVERIFY(store.loadToken(QStringLiteral("list_gh")).isEmpty());

        store.setFallbackFilePath(QString());
        QFile::remove(credsPath);
    }

    void testDatabasePlaintextTokenMigrationAndStorageSafety() {
        const QString dbPath = m_testSandbox.filePath(QStringLiteral("legacy_token_migration.db"));
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("credentials.json"));
        const QString backupPath = m_testSandbox.filePath(QStringLiteral("token_safety_backup.db"));
        QFile::remove(dbPath);
        QFile::remove(credsPath);
        QFile::remove(backupPath);

        // Step 1: Pre-populate database with an unmigrated row having plaintext api_token
        {
            QSqlDatabase rawDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("legacy_pop"));
            rawDb.setDatabaseName(dbPath);
            QVERIFY(rawDb.open());
            QSqlQuery q(rawDb);
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE lists (id TEXT PRIMARY KEY, name TEXT NOT NULL, provider TEXT NOT NULL, sort_order INTEGER NOT NULL DEFAULT 0, activity_log_path TEXT NOT NULL DEFAULT '', add_creation_dates INTEGER NOT NULL DEFAULT 1, reminder_time INTEGER NOT NULL DEFAULT -1, custom_schedule TEXT NOT NULL DEFAULT '', jira_url TEXT NOT NULL DEFAULT '', jira_user TEXT NOT NULL DEFAULT '', jira_jql TEXT NOT NULL DEFAULT '', api_token TEXT NOT NULL DEFAULT '', auto_worklog INTEGER NOT NULL DEFAULT 1, status_mapping TEXT NOT NULL DEFAULT '', priority_mapping TEXT NOT NULL DEFAULT '', sync_status_to_remote INTEGER NOT NULL DEFAULT 0);")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO lists (id, name, provider, api_token) VALUES ('legacy_list_1', 'Jira Work', 'Jira', 'super-secret-pat-12345');")));
            rawDb.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("legacy_pop"));

        // Step 2: Initialize AppController / DatabaseManager on this database.
        // It should automatically migrate the plaintext token into CredentialStore and clear it from SQLite.
        {
            AppController ctrl(QString(), dbPath);
            QCOMPARE(ctrl.listManager()->rowCount(), 1);
            QCOMPARE(ctrl.listManager()->getListConfig(QStringLiteral("legacy_list_1")).value(QStringLiteral("apiToken")).toString(), QStringLiteral("super-secret-pat-12345"));

            // Verify raw SQLite row now has EMPTY api_token!
            {
                const QSqlDatabase conn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));
                QSqlQuery checkQ(conn);
                QVERIFY(checkQ.exec(QStringLiteral("SELECT api_token FROM lists WHERE id = 'legacy_list_1'")));
                QVERIFY(checkQ.next());
                QCOMPARE(checkQ.value(0).toString(), QString());
            }

            // Save an updated configuration with a new token
            QVariantMap cfg = ctrl.listManager()->getListConfig(QStringLiteral("legacy_list_1"));
            cfg[QStringLiteral("apiToken")] = QStringLiteral("rotated-secret-67890");
            ctrl.listManager()->saveListConfig(cfg);

            // Verify it is updated in model
            QCOMPARE(ctrl.listManager()->getListConfig(QStringLiteral("legacy_list_1")).value(QStringLiteral("apiToken")).toString(), QStringLiteral("rotated-secret-67890"));

            // Verify raw SQLite row STILL has EMPTY api_token!
            {
                const QSqlDatabase conn = QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn"));
                QSqlQuery checkQ(conn);
                QVERIFY(checkQ.exec(QStringLiteral("SELECT api_token FROM lists WHERE id = 'legacy_list_1'")));
                QVERIFY(checkQ.next());
                QCOMPARE(checkQ.value(0).toString(), QString());
            }

            // Step 3: Export backup and verify the exported database has NO plain-text credentials
            QVERIFY(DatabaseManager::instance().exportDatabaseBackup(backupPath));
        }
        DatabaseManager::instance().close();

        // Check exported backup database directly
        {
            QSqlDatabase backupDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("check_backup"));
            backupDb.setDatabaseName(backupPath);
            QVERIFY(backupDb.open());
            QSqlQuery backupQ(backupDb);
            QVERIFY(backupQ.exec(QStringLiteral("SELECT api_token FROM lists WHERE id = 'legacy_list_1'")));
            QVERIFY(backupQ.next());
            QCOMPARE(backupQ.value(0).toString(), QString());
            backupDb.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("check_backup"));

        // Check credentials fallback file exists and has 0600 permissions
        QVERIFY(QFile::exists(credsPath));
        const QFile::Permissions perms = QFile::permissions(credsPath);
        QVERIFY(perms & QFileDevice::ReadOwner);
        QVERIFY(perms & QFileDevice::WriteOwner);
        QVERIFY(!(perms & QFileDevice::ReadOther));

        QFile::remove(dbPath);
        QFile::remove(credsPath);
        QFile::remove(backupPath);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
    }

    // KB-154: isKeyringAvailable() only asked whether the Secret Service was already running. A
    // D-Bus-activatable one (kwalletd / gnome-keyring started on demand) that had not started yet
    // counted as missing, so tokens went to the fallback file. It is now started when activatable.
    void testActivatableSecretServiceCountsAsAvailable() {
        const QString tool = QStandardPaths::findExecutable(QStringLiteral("dbus-test-tool"));
        QVERIFY2(!tool.isEmpty(), "dbus-test-tool is required (Debian package dbus-tests, Arch package dbus)");
        // Session bus activation reads $XDG_DATA_HOME/dbus-1/services, which points into the sandbox.
        const QString serviceName = QStringLiteral("io.github.bladeroot.GoForItQt.TestSecrets");
        const QString servicesDir = QDir(qEnvironmentVariable("XDG_DATA_HOME")).filePath(QStringLiteral("dbus-1/services"));
        QVERIFY(QDir().mkpath(servicesDir));
        QFile serviceFile(QDir(servicesDir).filePath(serviceName + QStringLiteral(".service")));
        QVERIFY(serviceFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
        serviceFile.write(QStringLiteral("[D-BUS Service]\nName=%1\nExec=%2 black-hole --session --name=%1\n")
                              .arg(serviceName, tool).toUtf8());
        serviceFile.close();
        auto cleanup = qScopeGuard([&] { serviceFile.remove(); });

        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString clientName = QStringLiteral("kb154_client");
        {
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(clientConn.isConnected());
            QVERIFY(clientConn.interface()->activatableServiceNames().value().contains(serviceName));
            QVERIFY(!clientConn.interface()->isServiceRegistered(serviceName));

            auto& store = gofi::CredentialStore::instance();
            store.setDBusConnection(clientConn, serviceName);
            auto reset = qScopeGuard([&] { store.resetDBusConnection(); });
            QVERIFY(store.isKeyringAvailable());
            QVERIFY(clientConn.interface()->isServiceRegistered(serviceName));

            // Neither running nor activatable: still unavailable.
            store.setDBusConnection(clientConn, QStringLiteral("io.github.bladeroot.GoForItQt.NoSuchSecrets"));
            QVERIFY(!store.isKeyringAvailable());
        }
        QDBusConnection::disconnectFromBus(clientName);
    }

    void testCredentialStoreKeyringAndMockSecretService() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_fake_secrets");
        const QString clientName = QStringLiteral("cs_client");
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("cs_keyring_fallback.json"));
        QFile::remove(credsPath);

        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());

            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

            auto& store = gofi::CredentialStore::instance();
            store.setInMemoryMode(false);
            store.setFallbackFilePath(credsPath);
            store.setDBusConnection(clientConn, service);

            // 1. Verify Keyring is reported as available
            QVERIFY(store.isKeyringAvailable());

            // 2. Store token into Keyring
            QVERIFY(store.storeToken(QStringLiteral("cs_keyring_list"), QStringLiteral("pat_secret_abc123")));
            QCOMPARE(fakeSecrets.items.size(), 1);

            // 3. Token is retrieved from Keyring
            QCOMPARE(store.loadToken(QStringLiteral("cs_keyring_list")), QStringLiteral("pat_secret_abc123"));

            // 4. Delete token from Keyring
            QVERIFY(store.deleteToken(QStringLiteral("cs_keyring_list")));
            QCOMPARE(fakeSecrets.items.size(), 0);
            QVERIFY(store.loadToken(QStringLiteral("cs_keyring_list")).isEmpty());

            store.resetDBusConnection();
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
        QFile::remove(credsPath);
    }

    void testCredentialStoreDoesNotUseSessionKeyringInTestMode() {
        // Tests must never read or write the user's real keyring (KWallet / GNOME Keyring) on the session bus.
        auto& store = gofi::CredentialStore::instance();
        store.resetDBusConnection();
        QVERIFY2(!store.isKeyringAvailable(),
                 "CredentialStore reports the session-bus Secret Service as available in test mode");
    }

    void testCredentialStoreUnlocksLockedKeyringItems() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_locked_fake");
        const QString clientName = QStringLiteral("cs_locked_client");
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("cs_locked_fallback.json"));
        QFile::remove(credsPath);
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

            auto& store = gofi::CredentialStore::instance();
            store.setInMemoryMode(false);
            store.setFallbackFilePath(credsPath);
            store.setDBusConnection(clientConn, service);

            // A token stored in an earlier session; the collection is locked now (e.g. wallet not opened yet).
            QVERIFY(store.storeToken(QStringLiteral("cs_locked_list"), QStringLiteral("pat_locked_secret")));
            QCOMPARE(fakeSecrets.items.size(), 1);
            fakeSecrets.lockedPaths.insert(fakeSecrets.items.firstKey());

            const QString loaded = store.loadToken(QStringLiteral("cs_locked_list"));
            const int unlockCalls = fakeSecrets.unlockCalls;

            store.resetDBusConnection();
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);

            QCOMPARE(unlockCalls, 1);
            QCOMPARE(loaded, QStringLiteral("pat_locked_secret"));
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
        QFile::remove(credsPath);
    }

    void testRemovingListInDatabaseCopyKeepsOriginalToken() {
        // A copy of the database (`--db` experiment, imported backup, relocated copy) has the same list ids.
        // Removing a list there must not delete the original database's token, neither in the keyring nor in
        // the per-directory credentials.json fallback.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_copy_fake");
        const QString clientName = QStringLiteral("cs_copy_client");
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_copy_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString originalDb = dir.filePath(QStringLiteral("original.db"));
        const QString copyDb = dir.filePath(QStringLiteral("copy.db"));
        const QString listId = QStringLiteral("cs_shared_list");

        auto run = [&](bool withKeyring, const QString& token) -> QString {
            QFile::remove(originalDb);
            QFile::remove(copyDb);
            QFile::remove(dir.filePath(QStringLiteral("credentials.json")));
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            if (withKeyring) {
                fakeConn.registerService(service);
                fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath);
            }
            auto& store = gofi::CredentialStore::instance();
            store.setDBusConnection(clientConn, service);

            auto& db = DatabaseManager::instance();
            QString loaded = QStringLiteral("<not loaded>");
            if (db.initialize(originalDb)) {
                gofi::TodoListEntry entry;
                entry.id = listId;
                entry.name = QStringLiteral("Tracker");
                entry.provider = QStringLiteral("GitHub");
                entry.serverUrl = QStringLiteral("https://example.invalid");
                entry.apiToken = token;
                db.saveList(entry, 0);
                db.close();
                QFile::copy(originalDb, copyDb);

                if (db.initialize(copyDb)) {
                    db.removeList(listId);
                    db.close();
                }
                if (db.initialize(originalDb)) {
                    loaded.clear();
                    for (const auto& e : db.loadLists()) {
                        if (e.id == listId) {
                            loaded = e.apiToken;
                        }
                    }
                    db.close();
                }
            }
            store.resetDBusConnection();
            store.setFallbackFilePath(QString());
            if (withKeyring) {
                fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
                fakeConn.unregisterService(service);
            }
            QDBusConnection::disconnectFromBus(fakeName);
            QDBusConnection::disconnectFromBus(clientName);
            return loaded;
        };

        const QString keyringToken = run(true, QStringLiteral("pat_keyring_original"));
        const QString fileToken = run(false, QStringLiteral("pat_file_original"));
        QCOMPARE(keyringToken, QStringLiteral("pat_keyring_original"));
        QCOMPARE(fileToken, QStringLiteral("pat_file_original"));
    }

    void testCredentialStoreCompletesUnlockPromptForLockedItems() {
        // A locked KWallet / GNOME Keyring collection is unlocked through a prompt: Unlock returns no paths and a
        // prompt object; the item becomes readable only after Prompt() completes. The prompt is not waited for
        // (KB-155): loadToken() returns at once, keyringUnlockFinished(true) follows the answer.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_prompt_fake");
        const QString clientName = QStringLiteral("cs_prompt_client");
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("cs_prompt_fallback.json"));
        QFile::remove(credsPath);
        QString loadedWhileLocked;
        QString loaded;
        int unlockCalls = 0;
        bool finished = false;
        bool unlocked = false;
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

            auto& store = gofi::CredentialStore::instance();
            store.setInMemoryMode(false);
            store.setFallbackFilePath(credsPath);
            store.setDBusConnection(clientConn, service);

            QVERIFY(store.storeToken(QStringLiteral("cs_prompt_list"), QStringLiteral("pat_prompt_secret")));
            QCOMPARE(fakeSecrets.items.size(), 1);
            fakeSecrets.lockedPaths.insert(fakeSecrets.items.firstKey());
            fakeSecrets.unlockNeedsPrompt = true;

            QSignalSpy unlockSpy(&store, &gofi::CredentialStore::keyringUnlockFinished);
            loadedWhileLocked = store.loadToken(QStringLiteral("cs_prompt_list"));
            finished = unlockSpy.wait(5000);
            unlocked = finished && unlockSpy.first().first().toBool();
            loaded = store.loadToken(QStringLiteral("cs_prompt_list"));
            unlockCalls = fakeSecrets.unlockCalls;

            store.resetDBusConnection();
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
        QFile::remove(credsPath);

        QCOMPARE(loadedWhileLocked, QString());
        QVERIFY(finished);
        QVERIFY(unlocked);
        QCOMPARE(unlockCalls, 1);
        QCOMPARE(loaded, QStringLiteral("pat_prompt_secret"));
    }

    void testClearedTokenStaysClearedDespiteUnscopedEntries() {
        // Clearing a list's token (saveList with an empty token) must stick. Unscoped entries -- written before
        // tokens were scoped to a database, or another database's scoped keyring item with the same list id --
        // must not bring it back on the next load.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_clear_fake");
        const QString clientName = QStringLiteral("cs_clear_client");
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_clear_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString listId = QStringLiteral("cs_clear_list");
        const QString service = QStringLiteral("org.freedesktop.secrets");
        auto& db = DatabaseManager::instance();
        auto& store = gofi::CredentialStore::instance();

        auto makeEntry = [&](const QString& token) {
            TodoListEntry entry;
            entry.id = listId;
            entry.name = QStringLiteral("Tracker");
            entry.provider = QStringLiteral("GitHub");
            entry.serverUrl = QStringLiteral("https://example.invalid");
            entry.apiToken = token;
            return entry;
        };
        auto tokenIn = [&](const QString& dbPath) {
            QString t = QStringLiteral("<not loaded>");
            if (db.initialize(dbPath)) {
                for (const auto& e : db.loadLists()) {
                    if (e.id == listId) {
                        t = e.apiToken;
                    }
                }
                db.close();
            }
            return t;
        };

        // 1. Fallback file with an unscoped key (format written by 75db016..217dc9e), no keyring.
        QString fileAfterClear;
        {
            const QString dbPath = dir.filePath(QStringLiteral("file.db"));
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            store.setDBusConnection(clientConn, service);
            if (db.initialize(dbPath)) {
                db.saveList(makeEntry(QString()), 0);
                db.close();
            }
            {
                QFile f(dir.filePath(QStringLiteral("credentials.json")));
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), 1},
                    {QStringLiteral("tokens"), QJsonObject{{listId, QStringLiteral("pat_unscoped_file")}}}}).toJson());
            }
            QCOMPARE(tokenIn(dbPath), QStringLiteral("pat_unscoped_file"));
            if (db.initialize(dbPath)) {
                db.saveList(makeEntry(QString()), 0);  // user clears the token in the list settings
                db.close();
            }
            fileAfterClear = tokenIn(dbPath);
            store.resetDBusConnection();
            store.setFallbackFilePath(QString());
            QDBusConnection::disconnectFromBus(clientName);
        }

        // 2. Keyring: a copy of the database clears the token of the shared list id.
        QString copyAfterClear;
        QString originalAfterClear;
        {
            const QString originalDb = dir.filePath(QStringLiteral("original.db"));
            const QString copyDb = dir.filePath(QStringLiteral("copy.db"));
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));
            store.setDBusConnection(clientConn, service);
            if (db.initialize(originalDb)) {
                db.saveList(makeEntry(QStringLiteral("pat_original_keyring")), 0);
                db.close();
            }
            QFile::copy(originalDb, copyDb);
            if (db.initialize(copyDb)) {
                db.saveList(makeEntry(QString()), 0);  // clear the token in the copy
                db.close();
            }
            copyAfterClear = tokenIn(copyDb);
            originalAfterClear = tokenIn(originalDb);
            store.resetDBusConnection();
            store.setFallbackFilePath(QString());
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);
            QDBusConnection::disconnectFromBus(fakeName);
            QDBusConnection::disconnectFromBus(clientName);
        }

        QCOMPARE(fileAfterClear, QString());
        QCOMPARE(originalAfterClear, QStringLiteral("pat_original_keyring"));
        QCOMPARE(copyAfterClear, QString());
    }

    void testUnscopedFallbackTokenLeavesFileAfterKeyringMigration() {
        // When the keyring becomes available, a token found in credentials.json is moved into the keyring.
        // The plaintext copy must then be gone from the file, also for an unscoped (pre-a67fbc6) key.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_mig_fake");
        const QString clientName = QStringLiteral("cs_mig_client");
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_mig_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("mig.db"));
        const QString credsPath = dir.filePath(QStringLiteral("credentials.json"));
        const QString listId = QStringLiteral("cs_mig_list");
        const QString service = QStringLiteral("org.freedesktop.secrets");
        auto& db = DatabaseManager::instance();
        auto& store = gofi::CredentialStore::instance();

        QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
        QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
        FakeSecretService fakeSecrets;
        QVERIFY(fakeConn.registerService(service));
        QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));
        store.setDBusConnection(clientConn, service);

        QString loaded;
        if (db.initialize(dbPath)) {
            TodoListEntry entry;
            entry.id = listId;
            entry.name = QStringLiteral("Tracker");
            entry.provider = QStringLiteral("GitHub");
            entry.serverUrl = QStringLiteral("https://example.invalid");
            db.saveList(entry, 0);
            {
                QFile f(credsPath);
                if (f.open(QIODevice::WriteOnly)) {
                    f.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), 1},
                        {QStringLiteral("tokens"), QJsonObject{{listId, QStringLiteral("pat_unscoped_plain")}}}}).toJson());
                }
            }
            loaded = store.loadToken(listId);
            db.close();
        }
        const int keyringItems = fakeSecrets.items.size();
        store.resetDBusConnection();
        store.setFallbackFilePath(QString());
        fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
        fakeConn.unregisterService(service);
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);

        QCOMPARE(loaded, QStringLiteral("pat_unscoped_plain"));
        QCOMPARE(keyringItems, 1);
        QFile f(credsPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY2(!f.readAll().contains("pat_unscoped_plain"), "token moved to the keyring is still in plaintext in credentials.json");
    }

    void testCredentialStoreWaitsForUserToAnswerUnlockPrompt() {
        // Typing a wallet password takes a human several seconds. A prompt answered after 8 s must still give
        // the token (after keyringUnlockFinished) instead of an empty one (which also leads to deleting it on
        // the next settings save).
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_slowprompt_fake");
        const QString clientName = QStringLiteral("cs_slowprompt_client");
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("cs_slowprompt_fallback.json"));
        QFile::remove(credsPath);
        QString loaded;
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

            auto& store = gofi::CredentialStore::instance();
            store.setInMemoryMode(false);
            store.setFallbackFilePath(credsPath);
            store.setDBusConnection(clientConn, service);

            QVERIFY(store.storeToken(QStringLiteral("cs_slowprompt_list"), QStringLiteral("pat_slow_secret")));
            fakeSecrets.lockedPaths.insert(fakeSecrets.items.firstKey());
            fakeSecrets.unlockNeedsPrompt = true;
            fakeSecrets.promptDelayMs = 8000;

            QSignalSpy unlockSpy(&store, &gofi::CredentialStore::keyringUnlockFinished);
            QVERIFY(store.loadToken(QStringLiteral("cs_slowprompt_list")).isEmpty());
            QVERIFY(unlockSpy.wait(15000));
            QCOMPARE(unlockSpy.first().first().toBool(), true);
            loaded = store.loadToken(QStringLiteral("cs_slowprompt_list"));

            store.resetDBusConnection();
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
        QFile::remove(credsPath);

        QCOMPARE(loaded, QStringLiteral("pat_slow_secret"));
    }

    void testTokenChangedWhileKeyringLockedWinsAfterUnlock() {
        // The user dismisses the wallet password dialog, sees an empty token and enters a new one (it goes to
        // the fallback file because the locked collection refuses CreateItem). In a later session the wallet is
        // unlocked: the new token must be used, not the stale one still stored in the keyring.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_rotate_fake");
        const QString clientName = QStringLiteral("cs_rotate_client");
        const QString credsPath = m_testSandbox.filePath(QStringLiteral("cs_rotate_fallback.json"));
        const QString listId = QStringLiteral("cs_rotate_list");
        QFile::remove(credsPath);
        QString lockedLoad;
        bool storedWhileLocked = false;
        QString afterUnlock;
        {
            QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
            QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
            QVERIFY(fakeConn.isConnected());
            QVERIFY(clientConn.isConnected());
            const QString service = QStringLiteral("org.freedesktop.secrets");
            FakeSecretService fakeSecrets;
            QVERIFY(fakeConn.registerService(service));
            QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

            auto& store = gofi::CredentialStore::instance();
            store.setInMemoryMode(false);
            store.setFallbackFilePath(credsPath);
            store.setDBusConnection(clientConn, service);

            QVERIFY(store.storeToken(listId, QStringLiteral("pat_old_revoked")));
            QCOMPARE(fakeSecrets.items.size(), 1);

            // Session 1: wallet locked, the user dismisses the dialog and enters a new token.
            fakeSecrets.lockedPaths.insert(fakeSecrets.items.firstKey());
            fakeSecrets.unlockNeedsPrompt = true;
            fakeSecrets.promptDismisses = true;
            fakeSecrets.createNeedsPrompt = true;
            lockedLoad = store.loadToken(listId);
            storedWhileLocked = store.storeToken(listId, QStringLiteral("pat_new_current"));

            // Session 2: the wallet is open.
            store.resetPromptState();
            fakeSecrets.lockedPaths.clear();
            fakeSecrets.unlockNeedsPrompt = false;
            fakeSecrets.promptDismisses = false;
            fakeSecrets.createNeedsPrompt = false;
            afterUnlock = store.loadToken(listId);

            store.resetDBusConnection();
            fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
            fakeConn.unregisterService(service);
        }
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
        gofi::CredentialStore::instance().setFallbackFilePath(QString());
        QFile::remove(credsPath);

        QCOMPARE(lockedLoad, QString());
        QVERIFY(storedWhileLocked);
        QCOMPARE(afterUnlock, QStringLiteral("pat_new_current"));
    }

    // ListRepository::removeList removed the token before running DELETE FROM lists. When the DELETE
    // failed (locked or read-only database, constraint), the list stayed but its token was gone, so the
    // next sync failed with an authentication error and the user had to re-enter the token.
    void testFailedListRemovalKeepsToken() {
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_failed_remove_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("failed_remove.db"));
        const QString listId = QStringLiteral("cs_failed_remove_list");

        auto& store = gofi::CredentialStore::instance();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(dir.filePath(QStringLiteral("credentials.json")));

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dbPath));
        gofi::TodoListEntry entry;
        entry.id = listId;
        entry.name = QStringLiteral("Failed Remove");
        entry.provider = QStringLiteral("GitHub");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.apiToken = QStringLiteral("pat_keep_me");
        QVERIFY(db.saveList(entry, 0));
        QCOMPARE(store.loadToken(listId), QStringLiteral("pat_keep_me"));

        QSqlQuery trig(QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn")));
        QVERIFY(trig.exec(QStringLiteral(
            "CREATE TRIGGER fail_list_delete BEFORE DELETE ON lists "
            "BEGIN SELECT RAISE(ABORT, 'Simulated list delete failure'); END;")));

        QVERIFY(!db.removeList(listId));
        const auto lists = db.loadLists();
        QCOMPARE(lists.size(), 1);
        QCOMPARE(lists.first().apiToken, QStringLiteral("pat_keep_me"));
        db.close();
        store.setFallbackFilePath(QString());
    }

    // ListRepository::saveList changed the CredentialStore before running the INSERT/UPDATE. When the
    // SQL failed, a new token was stored for a list that was never created, a changed token replaced
    // the one the unchanged list still used, and clearing the token lost it.
    void testFailedListSaveLeavesTokensUnchanged() {
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_failed_save_XXXXXX")));
        QVERIFY(dir.isValid());
        auto& store = gofi::CredentialStore::instance();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(dir.filePath(QStringLiteral("credentials.json")));

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dir.filePath(QStringLiteral("failed_save.db"))));
        gofi::TodoListEntry entry;
        entry.id = QStringLiteral("cs_failed_save_list");
        entry.name = QStringLiteral("Failed Save");
        entry.provider = QStringLiteral("GitHub");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.apiToken = QStringLiteral("pat_original");
        QVERIFY(db.saveList(entry, 0));

        QSqlQuery trig(QSqlDatabase::database(QStringLiteral("gofi_sqlite_conn")));
        QVERIFY(trig.exec(QStringLiteral(
            "CREATE TRIGGER fail_list_update BEFORE UPDATE ON lists "
            "BEGIN SELECT RAISE(ABORT, 'Simulated list update failure'); END;")));
        QVERIFY(trig.exec(QStringLiteral(
            "CREATE TRIGGER fail_list_insert BEFORE INSERT ON lists "
            "BEGIN SELECT RAISE(ABORT, 'Simulated list insert failure'); END;")));

        entry.apiToken = QStringLiteral("pat_changed");
        QVERIFY(!db.saveList(entry, 0));
        QCOMPARE(store.loadToken(entry.id), QStringLiteral("pat_original"));

        entry.apiToken.clear();
        QVERIFY(!db.saveList(entry, 0));
        QCOMPARE(store.loadToken(entry.id), QStringLiteral("pat_original"));

        gofi::TodoListEntry fresh = entry;
        fresh.id = QStringLiteral("cs_failed_save_new");
        fresh.apiToken = QStringLiteral("pat_never_saved");
        QVERIFY(!db.saveList(fresh, 1));
        QVERIFY(store.loadToken(fresh.id).isEmpty());

        db.close();
        store.setFallbackFilePath(QString());
    }

    void testRemovingListWhileKeyringLockedPurgesOrphanAfterUnlock() {
        // When a list is removed while the wallet/keyring is locked and the unlock prompt was dismissed,
        // deleteFromKeyring cannot unlock/delete the item immediately. When the keyring is unlocked
        // in a subsequent session or after unlock, the orphaned secret item must be cleanly purged.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        const QString fakeName = QStringLiteral("cs_orphan_fake");
        const QString clientName = QStringLiteral("cs_orphan_client");
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_orphan_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("orphan_test.db"));
        const QString credsPath = dir.filePath(QStringLiteral("credentials.json"));
        const QString listId = QStringLiteral("cs_orphan_list");
        const QString service = QStringLiteral("org.freedesktop.secrets");

        QDBusConnection fakeConn = QDBusConnection::connectToBus(bus.address, fakeName);
        QDBusConnection clientConn = QDBusConnection::connectToBus(bus.address, clientName);
        QVERIFY(fakeConn.isConnected());
        QVERIFY(clientConn.isConnected());

        FakeSecretService fakeSecrets;
        QVERIFY(fakeConn.registerService(service));
        QVERIFY(fakeConn.registerVirtualObject(QStringLiteral("/org/freedesktop/secrets"), &fakeSecrets, QDBusConnection::SubPath));

        auto& store = gofi::CredentialStore::instance();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(credsPath);
        store.setDBusConnection(clientConn, service);

        auto& db = DatabaseManager::instance();

        // Step 1: Initialize DB and save list with token into Keyring
        QVERIFY(db.initialize(dbPath));
        gofi::TodoListEntry entry;
        entry.id = listId;
        entry.name = QStringLiteral("Orphan Test List");
        entry.provider = QStringLiteral("GitHub");
        entry.serverUrl = QStringLiteral("https://example.invalid");
        entry.apiToken = QStringLiteral("pat_orphan_secret");
        QVERIFY(db.saveList(entry, 0));
        db.close();

        QCOMPARE(fakeSecrets.items.size(), 1);

        // Step 2: Lock the keyring and simulate user dismissing the unlock prompt
        fakeSecrets.lockedPaths.insert(fakeSecrets.items.firstKey());
        fakeSecrets.unlockNeedsPrompt = true;
        fakeSecrets.promptDismisses = true;

        QVERIFY(db.initialize(dbPath));
        const auto lists = db.loadLists();
        QCOMPARE(lists.size(), 1);

        // User removes the list while the keyring is locked
        QVERIFY(db.removeList(listId));
        QCOMPARE(db.loadLists().size(), 0);
        db.close();

        // The list is removed from SQLite, but since the keyring was locked and prompt dismissed,
        // the item could not be removed from fakeSecrets.items yet.
        QCOMPARE(fakeSecrets.items.size(), 1);

        // Step 3: Unlock the keyring (in a new session or after prompt reset)
        store.resetPromptState();
        fakeSecrets.lockedPaths.clear();
        fakeSecrets.unlockNeedsPrompt = false;
        fakeSecrets.promptDismisses = false;

        // Open database again and load lists (which unlocks keyring for the current database)
        QVERIFY(db.initialize(dbPath));
        const auto listsAfterUnlock = db.loadLists();
        QCOMPARE(listsAfterUnlock.size(), 0);
        db.close();

        // The orphaned secret MUST have been purged from the keyring!
        QCOMPARE(fakeSecrets.items.size(), 0);

        store.resetDBusConnection();
        store.setFallbackFilePath(QString());
        fakeConn.unregisterObject(QStringLiteral("/org/freedesktop/secrets"), QDBusConnection::UnregisterTree);
        fakeConn.unregisterService(service);
        QDBusConnection::disconnectFromBus(fakeName);
        QDBusConnection::disconnectFromBus(clientName);
    }
    // A list removed while the wallet was locked leaves a pending deletion keyed by the database path. If the
    // database is then renamed or moved outside the app, no instance ever opens that path again: the entry and
    // the secret stayed forever.
    void testPendingDeletionOfMovedDatabaseIsProcessed() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_pendmove_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString credsPath = dir.filePath(QStringLiteral("credentials.json"));
        FakeKeyring keyring(bus, QStringLiteral("cs_pendmove"), credsPath);
        QVERIFY(keyring.ok);
        const QString oldPath = dir.filePath(QStringLiteral("old.db"));
        const QString newPath = dir.filePath(QStringLiteral("new.db"));
        const QString listId = QStringLiteral("cs_pendmove_list");
        auto& store = gofi::CredentialStore::instance();
        auto& db = DatabaseManager::instance();

        QVERIFY(db.initialize(oldPath));
        QVERIFY(db.saveList(trackerEntry(listId, QStringLiteral("pat_pendmove")), 0));
        QCOMPARE(keyring.fake.items.size(), 1);
        // The wallet is locked and the prompt dismissed while the list is removed.
        keyring.fake.lockedPaths.insert(keyring.fake.items.firstKey());
        keyring.fake.unlockNeedsPrompt = true;
        keyring.fake.promptDismisses = true;
        store.resetPromptState();
        QVERIFY(db.removeList(listId));
        db.close();
        QCOMPARE(keyring.fake.items.size(), 1);
        QVERIFY(fileContents(credsPath).contains("pending_deletions"));

        QVERIFY(QFile::rename(oldPath, newPath));  // moved outside the app
        keyring.fake.lockedPaths.clear();
        keyring.fake.unlockNeedsPrompt = false;
        keyring.fake.promptDismisses = false;
        store.resetPromptState();
        QVERIFY(db.initialize(newPath));
        QCOMPARE(db.loadLists().size(), 0);
        db.close();

        QCOMPARE(keyring.fake.items.size(), 0);
        QVERIFY2(!fileContents(credsPath).contains("pending_deletions"), fileContents(credsPath).constData());
    }

    // ListManagerModel loads in AppController's constructor, before the main window exists. It waited
    // there for the wallet password (up to 30 s + 120 s in a nested event loop), so the app showed no
    // window, or a frozen one, until the dialog was answered (KB-155). Lists must load at once and get
    // their tokens when the prompt is answered.
    void testListsLoadWithoutWaitingForWalletPassword() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_async_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString listId = QStringLiteral("cs_async_list");
        FakeKeyring keyring(bus, QStringLiteral("cs_async"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dir.filePath(QStringLiteral("async.db"))));
        QVERIFY(db.saveList(trackerEntry(listId, QStringLiteral("pat_async_secret")), 0));
        QCOMPARE(keyring.fake.items.size(), 1);

        // Next start: the wallet is closed and the user needs a moment to type the password.
        auto& store = gofi::CredentialStore::instance();
        store.resetPromptState();
        keyring.fake.lockedPaths.insert(keyring.fake.items.firstKey());
        keyring.fake.unlockNeedsPrompt = true;
        keyring.fake.promptDelayMs = 1500;

        gofi::ListManagerModel model;
        const bool answeredDuringLoad = keyring.fake.promptAnswered;
        const bool promptOpenAfterLoad = store.isUnlockInProgress();
        const QString tokenAfterLoad = model.entry(model.indexOfId(listId)).apiToken;
        QSignalSpy reloaded(&model, &gofi::ListManagerModel::credentialsReloaded);

        QVERIFY2(!answeredDuringLoad, "loading the lists waited for the wallet password");
        QVERIFY(promptOpenAfterLoad);
        QCOMPARE(tokenAfterLoad, QString());
        QVERIFY(reloaded.wait(5000));
        QCOMPARE(reloaded.first().first().toStringList(), QStringList{listId});
        QCOMPARE(model.entry(model.indexOfId(listId)).apiToken, QStringLiteral("pat_async_secret"));
        QVERIFY(!store.isUnlockInProgress());
        db.close();
    }

    // The tracker list opened at start-up synced before the wallet password was typed, i.e. without its token:
    // an authentication error, or anonymous results. It must wait for the prompt and then sync with the token.
    void testTrackerSyncWaitsForWalletPassword() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QSKIP("Cannot bind to loopback port in restricted sandbox");
        }
        QStringList requestHeads;
        serveHttpFull(server, [&requestHeads](const QByteArray&, const QByteArray&, const QByteArray& head, const QByteArray&) {
            requestHeads << QString::fromUtf8(head);
            return httpResponse("200 OK", "application/json", "{\"total_count\":0,\"incomplete_results\":false,\"items\":[]}");
        });
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_waitsync_XXXXXX")));
        QVERIFY(dir.isValid());
        FakeKeyring keyring(bus, QStringLiteral("cs_waitsync"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);
        const QString dbPath = dir.filePath(QStringLiteral("waitsync.db"));

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dbPath));
        gofi::TodoListEntry entry = trackerEntry(QStringLiteral("cs_waitsync_list"), QStringLiteral("pat_waitsync_secret"));
        entry.serverUrl = QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
        entry.remoteQuery = QStringLiteral("owner/repo");
        QVERIFY(db.saveList(entry, 0));
        db.close();

        gofi::CredentialStore::instance().resetPromptState();
        keyring.fake.lockedPaths.insert(keyring.fake.items.firstKey());
        keyring.fake.unlockNeedsPrompt = true;
        keyring.fake.promptDelayMs = 1500;

        gofi::AppController controller(dir.filePath(QStringLiteral("activity.log")), dbPath);
        const QString statusAtStart = controller.issueTracker()->lastStatusMessage();
        QTest::qWait(500);
        QVERIFY2(requestHeads.isEmpty(), "synced before the wallet password was typed");
        QCOMPARE(statusAtStart,
                 QCoreApplication::translate("gofi::IssueTrackerService", "Waiting for the keyring to be unlocked..."));

        QTRY_COMPARE_WITH_TIMEOUT(requestHeads.size(), 1, 6000);
        QVERIFY2(requestHeads.first().contains(QStringLiteral("pat_waitsync_secret")), qPrintable(requestHeads.first()));
        QTRY_VERIFY_WITH_TIMEOUT(!controller.issueTracker()->isSyncing(), 5000);
        server.close();
    }

    // CreateItem into a locked collection answers with a prompt. It was never completed, so a token saved
    // while the wallet was closed silently stayed in the plaintext-equivalent fallback file although a
    // keyring exists (KB-156).
    void testTokenSavedIntoLockedCollectionReachesKeyring() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_create_XXXXXX")));
        QVERIFY(dir.isValid());
        const QString credsPath = dir.filePath(QStringLiteral("credentials.json"));
        FakeKeyring keyring(bus, QStringLiteral("cs_create"), credsPath);
        QVERIFY(keyring.ok);
        auto& store = gofi::CredentialStore::instance();

        // The collection unlocks without a password (Unlock answers at once).
        keyring.fake.createNeedsPrompt = true;
        QVERIFY(store.storeToken(QStringLiteral("cs_create_one"), QStringLiteral("pat_create_one")));
        QCOMPARE(keyring.fake.items.size(), 1);
        QVERIFY(!fileContents(credsPath).contains("pat_create_one"));

        // The collection needs the wallet password: the token waits in the file and moves to the keyring once
        // the prompt is answered.
        keyring.fake.createNeedsPrompt = true;
        keyring.fake.unlockNeedsPrompt = true;
        QSignalSpy unlockSpy(&store, &gofi::CredentialStore::keyringUnlockFinished);
        QVERIFY(store.storeToken(QStringLiteral("cs_create_two"), QStringLiteral("pat_create_two")));
        QVERIFY(unlockSpy.wait(5000));
        QCOMPARE(unlockSpy.first().first().toBool(), true);
        QCOMPARE(store.loadToken(QStringLiteral("cs_create_two")), QStringLiteral("pat_create_two"));
        QCOMPARE(keyring.fake.items.size(), 2);
        QVERIFY(!fileContents(credsPath).contains("pat_create_two"));
    }

    // Every settings save deleted the list's keyring item and created it again, even when the token was
    // unchanged: needless D-Bus round trips, a window where the token exists nowhere, and a wallet prompt
    // when the collection is locked (KB-157).
    void testSavingUnchangedTokenKeepsKeyringItem() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_unchanged_XXXXXX")));
        QVERIFY(dir.isValid());
        FakeKeyring keyring(bus, QStringLiteral("cs_unchanged"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);
        const QString dbPath = dir.filePath(QStringLiteral("unchanged.db"));

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dbPath));
        gofi::TodoListEntry entry = trackerEntry(QStringLiteral("cs_unchanged_list"), QStringLiteral("pat_unchanged"));
        QVERIFY(db.saveList(entry, 0));
        QCOMPARE(keyring.fake.createCalls, 1);
        const QString itemPath = keyring.fake.items.firstKey();

        entry.name = QStringLiteral("Renamed");
        QVERIFY(db.saveList(entry, 0));
        db.close();
        // Next start: the token comes from the keyring, the user saves other settings.
        QVERIFY(db.initialize(dbPath));
        const auto lists = db.loadLists();
        QCOMPARE(lists.size(), 1);
        QCOMPARE(lists.first().apiToken, QStringLiteral("pat_unchanged"));
        QVERIFY(db.saveList(lists.first(), 0));
        QCOMPARE(keyring.fake.createCalls, 1);
        QCOMPARE(keyring.fake.items.keys(), QStringList{itemPath});

        // A changed token is written.
        entry.apiToken = QStringLiteral("pat_rotated");
        QVERIFY(db.saveList(entry, 0));
        QCOMPARE(keyring.fake.createCalls, 2);
        QCOMPARE(keyring.fake.items.size(), 1);
        QCOMPARE(keyring.fake.items.first().secretValue, QByteArray("pat_rotated"));
        db.close();
    }

    // Importing a backup reloads the lists while the wallet may still be closed: the password prompt is open
    // and no token is loaded yet, so the status line named every tracker list as "enter the token again",
    // although the tokens were in the wallet and arrived a moment later.
    void testBackupImportMessageWaitsForWalletPassword() {
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_import_XXXXXX")));
        QVERIFY(dir.isValid());
        FakeKeyring keyring(bus, QStringLiteral("cs_import"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);
        const QString dbPath = dir.filePath(QStringLiteral("live.db"));
        const QString backupPath = dir.filePath(QStringLiteral("backup.db"));
        const QString listId = QStringLiteral("cs_import_list");
        gofi::TodoListEntry entry = trackerEntry(listId, QStringLiteral("pat_import_secret"));
        entry.name = QStringLiteral("Import tracker");

        auto& store = gofi::CredentialStore::instance();
        store.resetPromptState();
        gofi::AppController controller(dir.filePath(QStringLiteral("activity.log")), dbPath);
        QVERIFY(DatabaseManager::instance().saveList(entry, 0));
        controller.listManager()->reloadFromDatabase();
        QVERIFY(controller.exportBackup(backupPath));

        // The wallet gets closed; the user types the password a moment after the import.
        keyring.fake.lockedPaths.insert(keyring.fake.items.firstKey());
        keyring.fake.unlockNeedsPrompt = true;
        keyring.fake.promptDelayMs = 1500;
        store.resetPromptState();
        QSignalSpy reloaded(controller.listManager(), &gofi::ListManagerModel::credentialsReloaded);
        QVERIFY(controller.importBackup(backupPath));
        QVERIFY(store.isUnlockInProgress());
        const QString duringPrompt = controller.backupImportedMessage();
        QVERIFY2(!duringPrompt.contains(entry.name), qPrintable(duringPrompt));
        QCOMPARE(duringPrompt, QCoreApplication::translate("gofi::AppController",
                                                           "Backup imported. API tokens will be loaded once the keyring is unlocked."));

        QVERIFY(reloaded.wait(5000));
        QCOMPARE(controller.backupImportedMessage(),
                 QCoreApplication::translate("gofi::AppController", "Backup imported successfully."));
    }

    void testKeyringTokenFollowsDatabaseMovedOutsideApp() {
        // Tokens are scoped to the database path. A database renamed or moved outside the app (or a changed
        // home path) must keep its keyring tokens, and items written without a db_path by unreleased builds
        // are adopted too. An item of another database that still exists is never taken over.
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_moved_XXXXXX")));
        QVERIFY(dir.isValid());
        FakeKeyring keyring(bus, QStringLiteral("cs_moved"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);
        const QString oldDb = dir.filePath(QStringLiteral("old.db"));
        const QString newDb = dir.filePath(QStringLiteral("new.db"));
        const QString otherDb = dir.filePath(QStringLiteral("other.db"));
        const QString movedId = QStringLiteral("cs_moved_list");
        const QString unscopedId = QStringLiteral("cs_unscoped_list");
        const QString sharedId = QStringLiteral("cs_shared_list");

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(oldDb));
        QVERIFY(db.saveList(trackerEntry(movedId, QStringLiteral("pat_moved")), 0));
        QVERIFY(db.saveList(trackerEntry(unscopedId, QString()), 1));
        QVERIFY(db.saveList(trackerEntry(sharedId, QString()), 2));
        db.close();
        QVERIFY(db.initialize(otherDb));
        QVERIFY(db.saveList(trackerEntry(sharedId, QStringLiteral("pat_other_db")), 0));
        db.close();
        QVERIFY(QFile::rename(oldDb, newDb));

        FakeSecretService::ItemData unscoped;
        unscoped.path = QStringLiteral("/org/freedesktop/secrets/item/unscoped");
        unscoped.attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
        unscoped.attributes.insert(QStringLiteral("list_id"), unscopedId);
        unscoped.secretValue = "pat_unscoped";
        keyring.fake.items.insert(unscoped.path, unscoped);

        auto tokens = [&](const QString& dbPath) {
            QHash<QString, QString> result;
            if (db.initialize(dbPath)) {
                for (const auto& e : db.loadLists()) {
                    result.insert(e.id, e.apiToken);
                }
                db.close();
            }
            return result;
        };
        auto itemsFor = [&](const QString& listId) {
            QStringList dbPaths;
            for (const auto& item : std::as_const(keyring.fake.items)) {
                if (item.attributes.value(QStringLiteral("list_id")) == listId) {
                    dbPaths.append(item.attributes.value(QStringLiteral("db_path")));
                }
            }
            return dbPaths;
        };
        const QString newScope = QFileInfo(newDb).canonicalFilePath();

        const auto loaded = tokens(newDb);
        QCOMPARE(loaded.value(movedId), QStringLiteral("pat_moved"));
        QCOMPARE(loaded.value(unscopedId), QStringLiteral("pat_unscoped"));
        QCOMPARE(loaded.value(sharedId), QString());
        // The adopted items now belong to the moved database; the other database keeps its own.
        QCOMPARE(itemsFor(movedId), QStringList{newScope});
        QCOMPARE(itemsFor(unscopedId), QStringList{newScope});
        QCOMPARE(itemsFor(sharedId), QStringList{QFileInfo(otherDb).canonicalFilePath()});
        QCOMPARE(tokens(otherDb).value(sharedId), QStringLiteral("pat_other_db"));

        // Clearing a token also drops a leftover orphan, so it does not come back on the next load.
        keyring.fake.items.insert(unscoped.path, unscoped);
        QVERIFY(db.initialize(newDb));
        QVERIFY(db.saveList(trackerEntry(unscopedId, QString()), 1));
        db.close();
        QCOMPARE(tokens(newDb).value(unscopedId), QString());
        QCOMPARE(itemsFor(unscopedId), QStringList{});
    }

    void testLoadingListsReadsKeyringOncePerDatabase() {
        // Loading the lists must not cost a session, a search and a secret request per tracker list:
        // with a slow or busy wallet every round trip delays the start (and runs a nested event loop).
        PrivateDBus bus;
        if (bus.address.isEmpty()) {
            QSKIP("dbus-daemon is not available");
        }
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_batch_XXXXXX")));
        QVERIFY(dir.isValid());
        FakeKeyring keyring(bus, QStringLiteral("cs_batch"), dir.filePath(QStringLiteral("credentials.json")));
        QVERIFY(keyring.ok);
        const QString dbPath = dir.filePath(QStringLiteral("batch.db"));
        const QStringList ids{QStringLiteral("cs_batch_a"), QStringLiteral("cs_batch_b"),
                              QStringLiteral("cs_batch_c"), QStringLiteral("cs_batch_d")};

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(dbPath));
        for (int i = 0; i < ids.size(); ++i) {
            QVERIFY(db.saveList(trackerEntry(ids.at(i), QStringLiteral("pat_batch_%1").arg(i)), i));
        }
        db.close();

        QVERIFY(db.initialize(dbPath));
        gofi::CredentialStore::instance().resetPromptState();  // nothing cached from the saves
        keyring.fake.calls.clear();
        QHash<QString, QString> loaded;
        for (const auto& e : db.loadLists()) {
            loaded.insert(e.id, e.apiToken);
        }
        db.close();
        for (int i = 0; i < ids.size(); ++i) {
            QCOMPARE(loaded.value(ids.at(i)), QStringLiteral("pat_batch_%1").arg(i));
        }
        const auto& calls = keyring.fake.calls;
        QVERIFY2(calls.value(QStringLiteral("OpenSession")) <= 1,
                 qPrintable(QStringLiteral("OpenSession called %1 times").arg(calls.value(QStringLiteral("OpenSession")))));
        QVERIFY2(calls.value(QStringLiteral("SearchItems")) <= 2,
                 qPrintable(QStringLiteral("SearchItems called %1 times").arg(calls.value(QStringLiteral("SearchItems")))));
        QVERIFY2(calls.value(QStringLiteral("GetSecret")) + calls.value(QStringLiteral("GetSecrets")) <= 1,
                 qPrintable(QStringLiteral("%1 GetSecret + %2 GetSecrets calls").arg(calls.value(QStringLiteral("GetSecret")))
                                .arg(calls.value(QStringLiteral("GetSecrets")))));

        // A service without GetSecrets still yields every token.
        keyring.fake.supportsGetSecrets = false;
        QVERIFY(db.initialize(dbPath));
        gofi::CredentialStore::instance().resetPromptState();
        loaded.clear();
        for (const auto& e : db.loadLists()) {
            loaded.insert(e.id, e.apiToken);
        }
        db.close();
        for (int i = 0; i < ids.size(); ++i) {
            QCOMPARE(loaded.value(ids.at(i)), QStringLiteral("pat_batch_%1").arg(i));
        }
    }

    void testDoubledDataDirectoryIsMovedUp() {
        // Qt's AppDataLocation is <data>/<organization>/<application>, and both are "go-for-it-qt", so the
        // data lived in ~/.local/share/go-for-it-qt/go-for-it-qt. It now lives one level up; an existing
        // doubled directory is moved there on start, with its database, tokens and translations.
        const QString dataRoot = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
            + QStringLiteral("/go-for-it-qt");
        QVERIFY(dataRoot.startsWith(m_testSandbox.path()));
        const QString legacyDir = dataRoot + QStringLiteral("/go-for-it-qt");
        QVERIFY(QDir(dataRoot).removeRecursively());
        QVERIFY(QDir().mkpath(legacyDir + QStringLiteral("/translations")));
        QSettings boot(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("settings"));
        boot.remove(QStringLiteral("Storage/databasePath"));
        boot.sync();

        auto& store = gofi::CredentialStore::instance();
        store.resetDBusConnection();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(QString());
        QVERIFY(!store.isKeyringAvailable());

        const QString listId = QStringLiteral("cs_doubled_dir_list");
        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(legacyDir + QStringLiteral("/goforit.db")));
        QVERIFY(db.saveList(trackerEntry(listId, QStringLiteral("pat_doubled_dir")), 0));
        db.close();
        {
            QFile f(legacyDir + QStringLiteral("/translations/xx.json"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{}");
        }

        QVERIFY(db.initialize());
        QCOMPARE(db.databasePath(), dataRoot + QStringLiteral("/goforit.db"));
        QString token = QStringLiteral("<not loaded>");
        for (const auto& e : db.loadLists()) {
            if (e.id == listId) {
                token = e.apiToken;
            }
        }
        db.close();
        QCOMPARE(token, QStringLiteral("pat_doubled_dir"));
        QVERIFY(!QFileInfo::exists(legacyDir));
        QVERIFY(QFileInfo::exists(dataRoot + QStringLiteral("/translations/xx.json")));

        // A database set explicitly inside the doubled directory follows the move.
        QVERIFY(QDir().mkpath(legacyDir));
        QVERIFY(db.initialize(legacyDir + QStringLiteral("/custom.db")));
        QVERIFY(db.saveList(trackerEntry(QStringLiteral("cs_doubled_custom"), QString()), 0));
        db.close();
        boot.setValue(QStringLiteral("Storage/databasePath"), legacyDir + QStringLiteral("/custom.db"));
        boot.sync();
        QVERIFY(db.initialize());
        QCOMPARE(db.databasePath(), dataRoot + QStringLiteral("/custom.db"));
        db.close();
        boot.sync();
        QCOMPARE(boot.value(QStringLiteral("Storage/databasePath")).toString(), dataRoot + QStringLiteral("/custom.db"));
        boot.remove(QStringLiteral("Storage/databasePath"));
        boot.sync();

        // Nothing is overwritten: with a database in both places the doubled directory stays and is used.
        QVERIFY(QDir().mkpath(legacyDir));
        QVERIFY(QFile::copy(dataRoot + QStringLiteral("/custom.db"), legacyDir + QStringLiteral("/goforit.db")));
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("AppPaths: not moving")));
        QVERIFY(db.initialize());
        QCOMPARE(db.databasePath(), legacyDir + QStringLiteral("/goforit.db"));
        db.close();
        QVERIFY(QFileInfo::exists(dataRoot + QStringLiteral("/goforit.db")));
        QVERIFY(QDir(dataRoot).removeRecursively());
    }

    void testFallbackFileTokenFollowsDatabaseMovedOutsideApp() {
        // Without a keyring, credentials.json keys are "<database path>:<list id>". A database renamed outside
        // the app keeps its tokens; the key of a database that still exists is left alone.
        QTemporaryDir dir(m_testSandbox.filePath(QStringLiteral("cs_moved_file_XXXXXX")));
        QVERIFY(dir.isValid());
        auto& store = gofi::CredentialStore::instance();
        store.resetDBusConnection();
        store.setInMemoryMode(false);
        store.setFallbackFilePath(QString());
        QVERIFY(!store.isKeyringAvailable());
        const QString credsPath = dir.filePath(QStringLiteral("credentials.json"));
        const QString oldDb = dir.filePath(QStringLiteral("old.db"));
        const QString newDb = dir.filePath(QStringLiteral("new.db"));
        const QString otherDb = dir.filePath(QStringLiteral("other.db"));
        const QString movedId = QStringLiteral("cs_moved_file_list");
        const QString sharedId = QStringLiteral("cs_shared_file_list");

        auto& db = DatabaseManager::instance();
        QVERIFY(db.initialize(oldDb));
        QVERIFY(db.saveList(trackerEntry(movedId, QStringLiteral("pat_moved_file")), 0));
        QVERIFY(db.saveList(trackerEntry(sharedId, QString()), 1));
        db.close();
        QVERIFY(db.initialize(otherDb));
        QVERIFY(db.saveList(trackerEntry(sharedId, QStringLiteral("pat_other_file")), 0));
        db.close();
        const QString oldScope = QFileInfo(oldDb).canonicalFilePath();
        QVERIFY(QFile::rename(oldDb, newDb));
        const QString newScope = QFileInfo(newDb).canonicalFilePath();

        QHash<QString, QString> loaded;
        QVERIFY(db.initialize(newDb));
        for (const auto& e : db.loadLists()) {
            loaded.insert(e.id, e.apiToken);
        }
        db.close();
        QCOMPARE(loaded.value(movedId), QStringLiteral("pat_moved_file"));
        QCOMPARE(loaded.value(sharedId), QString());

        const QJsonObject fileTokens = QJsonDocument::fromJson(fileContents(credsPath)).object().value(QStringLiteral("tokens")).toObject();
        QCOMPARE(fileTokens.value(newScope + QLatin1Char(':') + movedId).toString(), QStringLiteral("pat_moved_file"));
        QVERIFY(!fileTokens.contains(oldScope + QLatin1Char(':') + movedId));
        QCOMPARE(fileTokens.value(QFileInfo(otherDb).canonicalFilePath() + QLatin1Char(':') + sharedId).toString(),
                 QStringLiteral("pat_other_file"));
        QVERIFY(!fileTokens.contains(newScope + QLatin1Char(':') + sharedId));
    }
};

QTEST_MAIN(TestCredentials)
#include "tst_credentials.moc"
