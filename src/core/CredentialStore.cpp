#include "CredentialStore.h"
#include "DatabaseManager.h"
#include "AppPaths.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDBusConnectionInterface>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSaveFile>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTimer>
#include <sys/stat.h>
#include <memory>
#include <utility>

namespace gofi {

namespace {

struct UmaskGuard {
    mode_t oldUmask;
    explicit UmaskGuard(mode_t mask) : oldUmask(::umask(mask)) {}
    ~UmaskGuard() { ::umask(oldUmask); }
};

} // namespace

static QList<QDBusObjectPath> parseObjectPathList(const QVariant& var) {
    if (var.userType() == qMetaTypeId<QDBusArgument>()) {
        const QDBusArgument arg = var.value<QDBusArgument>();
        QList<QDBusObjectPath> paths;
        arg >> paths;
        return paths;
    }
    if (var.canConvert<QList<QDBusObjectPath>>()) {
        return var.value<QList<QDBusObjectPath>>();
    }
    if (var.canConvert<QDBusArgument>()) {
        const QDBusArgument arg = var.value<QDBusArgument>();
        QList<QDBusObjectPath> paths;
        arg >> paths;
        return paths;
    }
    return qdbus_cast<QList<QDBusObjectPath>>(var);
}

CredentialStore& CredentialStore::instance() {
    static CredentialStore store;
    return store;
}

CredentialStore::CredentialStore() {
    qDBusRegisterMetaType<SecretServiceSecret>();
    qDBusRegisterMetaType<StringStringMap>();
}

void CredentialStore::setFallbackFilePath(const QString& path) {
    m_fallbackPath = path;
}

QString CredentialStore::fallbackFilePath() const {
    return defaultFallbackFilePath();
}

void CredentialStore::setInMemoryMode(bool enabled) {
    m_inMemory = enabled;
}

bool CredentialStore::isInMemoryMode() const {
    return m_inMemory;
}

void CredentialStore::clearInMemoryTokens() {
    m_inMemoryTokens.clear();
}

void CredentialStore::setDBusConnection(const QDBusConnection& connection, const QString& serviceName) {
    m_customBus = connection;
    m_serviceName = serviceName;
    resetPromptState();
}

void CredentialStore::resetDBusConnection() {
    m_customBus.reset();
    m_serviceName = QStringLiteral("org.freedesktop.secrets");
    resetPromptState();
}

void CredentialStore::resetPromptState() {
    m_unlockPromptDismissed = false;
    // A prompt still open belongs to the previous bus/session: its answer is ignored.
    m_unlockInProgress = false;
    ++m_unlockGeneration;
    m_unlockResult.reset();
    m_keyringTokens.clear();
}

QDBusConnection CredentialStore::activeBus() const {
    if (m_customBus.has_value()) {
        return *m_customBus;
    }
    return QDBusConnection::sessionBus();
}

bool CredentialStore::isKeyringAvailable() const {
    if (!m_customBus.has_value() && QStandardPaths::isTestModeEnabled()) {
        return false;
    }
    QDBusConnection bus = activeBus();
    if (!bus.isConnected()) {
        return false;
    }
    auto* iface = bus.interface();
    if (!iface) {
        return false;
    }
    if (iface->isServiceRegistered(m_serviceName)) {
        return true;
    }
    // KWallet / GNOME Keyring are usually started on demand by D-Bus activation: start it now
    // instead of treating a not-yet-running service as missing (KB-154).
    const QDBusReply<QStringList> activatable = iface->activatableServiceNames();
    if (!activatable.isValid() || !activatable.value().contains(m_serviceName)) {
        return false;
    }
    const QDBusReply<void> started = iface->startService(m_serviceName);
    if (!started.isValid()) {
        qWarning() << "CredentialStore: cannot start" << m_serviceName << ":" << started.error().message();
        return false;
    }
    return iface->isServiceRegistered(m_serviceName);
}

QString CredentialStore::currentDbScope() const {
    const QString dbPath = DatabaseManager::instance().databasePath();
    if (dbPath.isEmpty() || dbPath == QStringLiteral(":memory:")) {
        return {};
    }
    const QFileInfo fi(dbPath);
    const QString canonical = fi.canonicalFilePath();
    if (!canonical.isEmpty()) {
        return canonical;
    }
    return fi.absoluteFilePath();
}

QString CredentialStore::scopedKey(const QString& listId) const {
    const QString dbScope = currentDbScope();
    return dbScope.isEmpty() ? listId : QStringLiteral("%1:%2").arg(dbScope, listId);
}

QString CredentialStore::defaultFallbackFilePath() const {
    if (!m_fallbackPath.isEmpty()) {
        return m_fallbackPath;
    }
    const QString dbPath = DatabaseManager::instance().databasePath();
    if (!dbPath.isEmpty() && dbPath != QStringLiteral(":memory:")) {
        return QFileInfo(dbPath).dir().filePath(QStringLiteral("credentials.json"));
    }
    return AppPaths::dataDir() + QStringLiteral("/credentials.json");
}

QList<QDBusObjectPath> CredentialStore::unlockObjects(const QList<QDBusObjectPath>& locked) {
    if (locked.isEmpty() || m_unlockPromptDismissed || m_unlockInProgress) {
        return {};
    }
    QDBusConnection bus = activeBus();
    QDBusMessage unlockMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("Unlock")
    );
    unlockMsg << QVariant::fromValue(locked);
    const QDBusMessage unlockReply = bus.call(unlockMsg, QDBus::BlockWithGui, 3000);
    if (unlockReply.type() != QDBusMessage::ReplyMessage || unlockReply.arguments().isEmpty()) {
        return {};
    }
    QList<QDBusObjectPath> unlocked = parseObjectPathList(unlockReply.arguments().at(0));
    if (!unlocked.isEmpty()) {
        return unlocked;
    }
    if (unlockReply.arguments().size() < 2) {
        return {};
    }
    const QDBusObjectPath promptPath = unlockReply.arguments().at(1).value<QDBusObjectPath>();
    if (promptPath.path().isEmpty() || promptPath.path() == QStringLiteral("/")) {
        return {};
    }
    // The user has to type the wallet password. Don't wait for it (KB-155): the window would not
    // appear, or would freeze, until the dialog is answered. The caller goes on as if the keyring were
    // locked; keyringUnlockFinished() tells when to load the tokens again.
    startUnlockPrompt(promptPath.path());
    return {};
}

void CredentialStore::startUnlockPrompt(const QString& promptPath) {
    QDBusConnection bus = activeBus();
    const QString service = m_serviceName;
    const quint64 generation = ++m_unlockGeneration;
    m_unlockInProgress = true;

    QPointer<SecretPromptHelper> helper = new SecretPromptHelper(this);
    // Completed and a failed Prompt call may both arrive; only the first one counts.
    auto released = std::make_shared<bool>(false);
    const auto release = [bus, service, promptPath, helper, released]() {
        if (*released) {
            return false;
        }
        *released = true;
        if (helper) {
            QDBusConnection connection = bus;
            connection.disconnect(service, promptPath, QStringLiteral("org.freedesktop.Secret.Prompt"),
                           QStringLiteral("Completed"), helper.data(), SLOT(completed(bool,QDBusVariant)));
            helper->deleteLater();
        }
        return true;
    };
    bus.connect(service, promptPath, QStringLiteral("org.freedesktop.Secret.Prompt"),
                QStringLiteral("Completed"), helper.data(), SLOT(completed(bool,QDBusVariant)));
    connect(helper.data(), &SecretPromptHelper::done, this, [this, generation, helper, release]() {
        const bool unlocked = helper && !helper->dismissed;
        if (release()) {
            finishUnlock(generation, unlocked);
        }
    });

    QDBusMessage promptMsg = QDBusMessage::createMethodCall(
        service, promptPath, QStringLiteral("org.freedesktop.Secret.Prompt"), QStringLiteral("Prompt"));
    promptMsg << QString();
    // Prompt() should return at once, but an implementation that answers only when the dialog closes must
    // not count as failed after the default 25 s.
    auto* watcher = new QDBusPendingCallWatcher(bus.asyncCall(promptMsg, 10 * 60 * 1000), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, generation, release](QDBusPendingCallWatcher* w) {
        w->deleteLater();
        if (!w->isError()) {
            return;  // the answer comes with the Completed signal
        }
        qWarning() << "CredentialStore: keyring unlock prompt failed:" << w->error().message();
        if (release()) {
            finishUnlock(generation, false);
        }
    });
}

CredentialStore::BusyScope::BusyScope(CredentialStore& s) : store(s) {
    ++store.m_busyDepth;
}

CredentialStore::BusyScope::~BusyScope() {
    if (--store.m_busyDepth == 0 && store.m_unlockResult.has_value()) {
        QTimer::singleShot(0, &store, &CredentialStore::deliverUnlockResult);
    }
}

void CredentialStore::finishUnlock(quint64 generation, bool unlocked) {
    if (generation != m_unlockGeneration) {
        return;  // answer to a prompt of an earlier bus/session
    }
    m_unlockInProgress = false;
    if (!unlocked) {
        // One prompt per session: don't ask again on every token access.
        m_unlockPromptDismissed = true;
    }
    m_unlockResult = unlocked;
    if (m_busyDepth == 0) {
        QTimer::singleShot(0, this, &CredentialStore::deliverUnlockResult);
    }
}

void CredentialStore::deliverUnlockResult() {
    if (!m_unlockResult.has_value() || m_busyDepth > 0) {
        return;  // delivered when the running operation ends
    }
    const bool unlocked = *m_unlockResult;
    m_unlockResult.reset();
    if (unlocked) {
        BusyScope busy(*this);
        processPendingDeletions();
    }
    Q_EMIT keyringUnlockFinished(unlocked);
}

void CredentialStore::dismissPrompt(const QString& promptPath) {
    if (promptPath.isEmpty() || promptPath == QStringLiteral("/")) {
        return;
    }
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_serviceName, promptPath, QStringLiteral("org.freedesktop.Secret.Prompt"), QStringLiteral("Dismiss"));
    activeBus().asyncCall(msg);
}

QDBusObjectPath CredentialStore::defaultCollectionPath() const {
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("ReadAlias")
    );
    msg << QStringLiteral("default");
    const QDBusMessage reply = activeBus().call(msg, QDBus::BlockWithGui, 1000);
    if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
        const QDBusObjectPath path = reply.arguments().at(0).value<QDBusObjectPath>();
        if (!path.path().isEmpty() && path.path() != QStringLiteral("/")) {
            return path;
        }
    }
    return QDBusObjectPath(QStringLiteral("/org/freedesktop/secrets/aliases/default"));
}

void CredentialStore::unlockKeyringForCurrentDatabase() {
    BusyScope busy(*this);
    if (m_inMemory || !isKeyringAvailable() || m_unlockPromptDismissed) {
        return;
    }
    const QString dbScope = currentDbScope();
    if (dbScope.isEmpty()) {
        return;
    }
    QDBusConnection bus = activeBus();
    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    attributes.insert(QStringLiteral("db_path"), dbScope);

    QDBusMessage searchMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("SearchItems")
    );
    searchMsg << QVariant::fromValue(attributes);

    const QDBusMessage searchReply = bus.call(searchMsg, QDBus::BlockWithGui, 2000);
    if (searchReply.type() != QDBusMessage::ReplyMessage || searchReply.arguments().size() < 2) {
        return;
    }

    const QList<QDBusObjectPath> locked = parseObjectPathList(searchReply.arguments().at(1));
    if (!locked.isEmpty()) {
        unlockObjects(locked);
    }
    if (!m_unlockPromptDismissed && !m_unlockInProgress) {
        processPendingDeletions();
    }
}

bool CredentialStore::openSecretServiceSession(QString& sessionPath) const {
    QDBusConnection bus = activeBus();
    if (!isKeyringAvailable()) {
        return false;
    }
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("OpenSession")
    );
    msg << QStringLiteral("plain") << QVariant::fromValue(QDBusVariant(QString()));
    const QDBusMessage reply = bus.call(msg, QDBus::BlockWithGui, 1000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() < 2) {
        return false;
    }
    const QDBusObjectPath sessionObj = reply.arguments().at(1).value<QDBusObjectPath>();
    sessionPath = sessionObj.path();
    return !sessionPath.isEmpty();
}

bool CredentialStore::storeInKeyring(const QString& listId, const QString& token) {
    if (!isKeyringAvailable() || listId.isEmpty()) {
        return false;
    }
    QString sessionPath;
    if (!openSecretServiceSession(sessionPath)) {
        return false;
    }

    QDBusConnection bus = activeBus();
    deleteFromKeyring(listId);

    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets/aliases/default"),
        QStringLiteral("org.freedesktop.Secret.Collection"),
        QStringLiteral("CreateItem")
    );

    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    attributes.insert(QStringLiteral("list_id"), listId);
    const QString dbScope = currentDbScope();
    if (!dbScope.isEmpty()) {
        attributes.insert(QStringLiteral("db_path"), dbScope);
    }

    QVariantMap properties;
    properties.insert(QStringLiteral("org.freedesktop.Secret.Item.Label"), QStringLiteral("Go for It Qt (%1)").arg(listId));
    properties.insert(QStringLiteral("org.freedesktop.Secret.Item.Attributes"), QVariant::fromValue(attributes));

    SecretServiceSecret secret;
    secret.session = QDBusObjectPath(sessionPath);
    secret.parameters = QByteArray();
    secret.value = token.toUtf8();
    secret.contentType = QStringLiteral("text/plain");

    msg << properties;
    msg << QVariant::fromValue(secret);
    msg << true;

    const auto createItem = [&]() -> std::pair<bool, QString> {
        const QDBusMessage reply = bus.call(msg, QDBus::BlockWithGui, 1500);
        if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
            return {false, {}};
        }
        const QDBusObjectPath itemPath = reply.arguments().at(0).value<QDBusObjectPath>();
        if (!itemPath.path().isEmpty() && itemPath.path() != QStringLiteral("/")) {
            return {true, {}};
        }
        const QString prompt = reply.arguments().size() > 1
            ? reply.arguments().at(1).value<QDBusObjectPath>().path() : QString();
        return {false, prompt};
    };

    auto [created, prompt] = createItem();
    if (!created && !prompt.isEmpty() && prompt != QStringLiteral("/")) {
        // The collection is locked (KB-156). Unlock it instead of leaving the token in the fallback
        // file: either right away, then create the item again, or through the password prompt, after
        // which loading the tokens moves the file token into the keyring.
        dismissPrompt(prompt);
        if (!unlockObjects({defaultCollectionPath()}).isEmpty()) {
            created = createItem().first;
        }
    }
    if (created) {
        m_keyringTokens.insert(scopedKey(listId), token);
    }
    return created;
}

QString CredentialStore::loadFromKeyring(const QString& listId) {
    if (!isKeyringAvailable() || listId.isEmpty()) {
        return {};
    }
    QString sessionPath;
    if (!openSecretServiceSession(sessionPath)) {
        return {};
    }

    QDBusConnection bus = activeBus();
    const QString dbScope = currentDbScope();

    auto performSearch = [&](const StringStringMap& attrs) -> QList<QDBusObjectPath> {
        QDBusMessage searchMsg = QDBusMessage::createMethodCall(
            m_serviceName,
            QStringLiteral("/org/freedesktop/secrets"),
            QStringLiteral("org.freedesktop.Secret.Service"),
            QStringLiteral("SearchItems")
        );
        searchMsg << QVariant::fromValue(attrs);

        const QDBusMessage searchReply = bus.call(searchMsg, QDBus::BlockWithGui, 1000);
        if (searchReply.type() != QDBusMessage::ReplyMessage || searchReply.arguments().isEmpty()) {
            return {};
        }

        QList<QDBusObjectPath> unlocked = parseObjectPathList(searchReply.arguments().at(0));
        if (unlocked.isEmpty() && searchReply.arguments().size() > 1) {
            const QList<QDBusObjectPath> locked = parseObjectPathList(searchReply.arguments().at(1));
            if (!locked.isEmpty()) {
                unlocked = unlockObjects(locked);
            }
        }
        return unlocked;
    };

    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    attributes.insert(QStringLiteral("list_id"), listId);
    if (!dbScope.isEmpty()) {
        attributes.insert(QStringLiteral("db_path"), dbScope);
    }

    QList<QDBusObjectPath> unlocked = performSearch(attributes);
    if (unlocked.isEmpty()) {
        return {};
    }

    const QString token = readKeyringSecret(unlocked.first().path(), sessionPath);
    if (!token.isEmpty()) {
        m_keyringTokens.insert(scopedKey(listId), token);
    }
    return token;
}

QString CredentialStore::readKeyringSecret(const QString& itemPath, const QString& sessionPath) const {
    QDBusMessage getSecretMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        itemPath,
        QStringLiteral("org.freedesktop.Secret.Item"),
        QStringLiteral("GetSecret")
    );
    getSecretMsg << QVariant::fromValue(QDBusObjectPath(sessionPath));

    const QDBusMessage secretReply = activeBus().call(getSecretMsg, QDBus::BlockWithGui, 1000);
    if (secretReply.type() != QDBusMessage::ReplyMessage || secretReply.arguments().isEmpty()) {
        return {};
    }

    const QVariant secretArgVar = secretReply.arguments().at(0);
    SecretServiceSecret secret;
    if (secretArgVar.canConvert<SecretServiceSecret>()) {
        secret = secretArgVar.value<SecretServiceSecret>();
    } else if (secretArgVar.canConvert<QDBusArgument>()) {
        const QDBusArgument arg = secretArgVar.value<QDBusArgument>();
        arg >> secret;
    }
    return QString::fromUtf8(secret.value);
}

bool CredentialStore::isOrphanedScope(const QString& dbPath) const {
    if (dbPath.isEmpty()) {
        return true;
    }
    return dbPath != currentDbScope() && QDir::isAbsolutePath(dbPath) && !QFileInfo::exists(dbPath);
}

std::optional<StringStringMap> CredentialStore::keyringItemAttributes(const QString& itemPath) const {
    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_serviceName,
        itemPath,
        QStringLiteral("org.freedesktop.DBus.Properties"),
        QStringLiteral("Get")
    );
    msg << QStringLiteral("org.freedesktop.Secret.Item") << QStringLiteral("Attributes");
    const QDBusMessage reply = activeBus().call(msg, QDBus::BlockWithGui, 1000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        return std::nullopt;
    }
    QVariant value = reply.arguments().at(0);
    if (value.userType() == qMetaTypeId<QDBusVariant>()) {
        value = value.value<QDBusVariant>().variant();
    }
    StringStringMap attributes;
    if (value.userType() == qMetaTypeId<QDBusArgument>()) {
        value.value<QDBusArgument>() >> attributes;
    } else if (value.canConvert<StringStringMap>()) {
        attributes = value.value<StringStringMap>();
    } else {
        return std::nullopt;
    }
    return attributes;
}

QList<QDBusObjectPath> CredentialStore::orphanedKeyringItems(const QString& listId) {
    if (currentDbScope().isEmpty() || !isKeyringAvailable() || listId.isEmpty()) {
        return {};
    }
    QDBusMessage searchMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("SearchItems")
    );
    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    attributes.insert(QStringLiteral("list_id"), listId);
    searchMsg << QVariant::fromValue(attributes);
    const QDBusMessage searchReply = activeBus().call(searchMsg, QDBus::BlockWithGui, 1000);
    if (searchReply.type() != QDBusMessage::ReplyMessage || searchReply.arguments().isEmpty()) {
        return {};
    }

    const auto orphansOf = [this](const QList<QDBusObjectPath>& items) {
        QList<QDBusObjectPath> orphans;
        for (const auto& item : items) {
            const auto attrs = keyringItemAttributes(item.path());
            if (attrs && isOrphanedScope(attrs->value(QStringLiteral("db_path")))) {
                orphans.append(item);
            }
        }
        return orphans;
    };
    QList<QDBusObjectPath> result = orphansOf(parseObjectPathList(searchReply.arguments().at(0)));
    if (searchReply.arguments().size() > 1) {
        const QList<QDBusObjectPath> locked = orphansOf(parseObjectPathList(searchReply.arguments().at(1)));
        if (!locked.isEmpty()) {
            result.append(unlockObjects(locked));
        }
    }
    return result;
}

QStringList CredentialStore::orphanedFileKeys(const QString& listId, const QJsonObject& tokens) const {
    QStringList keys;
    if (currentDbScope().isEmpty() || listId.isEmpty()) {
        return keys;
    }
    const QString suffix = QLatin1Char(':') + listId;
    for (auto it = tokens.constBegin(); it != tokens.constEnd(); ++it) {
        const QString& key = it.key();
        if (key.size() <= suffix.size() || !key.endsWith(suffix)) {
            continue;
        }
        const QString dbPath = key.left(key.size() - suffix.size());
        if (QDir::isAbsolutePath(dbPath) && isOrphanedScope(dbPath)) {
            keys.append(key);
        }
    }
    return keys;
}

QString CredentialStore::loadOrphanedToken(const QString& listId) {
    // A fallback file token is newer than a keyring item (see loadToken), so it wins here as well.
    const QJsonObject tokens = readFallbackJson().value(QStringLiteral("tokens")).toObject();
    for (const QString& key : orphanedFileKeys(listId, tokens)) {
        const QString token = tokens.value(key).toString();
        if (!token.isEmpty()) {
            return token;
        }
    }
    const QList<QDBusObjectPath> items = orphanedKeyringItems(listId);
    QString sessionPath;
    if (items.isEmpty() || !openSecretServiceSession(sessionPath)) {
        return {};
    }
    for (const auto& item : items) {
        const QString token = readKeyringSecret(item.path(), sessionPath);
        if (!token.isEmpty()) {
            return token;
        }
    }
    return {};
}

void CredentialStore::deleteOrphanedTokens(const QString& listId) {
    QJsonObject root = readFallbackJson();
    QJsonObject tokens = root.value(QStringLiteral("tokens")).toObject();
    const QStringList keys = orphanedFileKeys(listId, tokens);
    if (!keys.isEmpty()) {
        for (const QString& key : keys) {
            tokens.remove(key);
        }
        root[QStringLiteral("tokens")] = tokens;
        writeFallbackJson(root);
    }
    QDBusConnection bus = activeBus();
    for (const auto& item : orphanedKeyringItems(listId)) {
        QDBusMessage delMsg = QDBusMessage::createMethodCall(
            m_serviceName,
            item.path(),
            QStringLiteral("org.freedesktop.Secret.Item"),
            QStringLiteral("Delete")
        );
        bus.call(delMsg, QDBus::BlockWithGui, 1000);
    }
}

bool CredentialStore::deleteFromKeyring(const QString& listId) {
    return deleteFromKeyring(listId, currentDbScope());
}

bool CredentialStore::deleteFromKeyring(const QString& listId, const QString& dbScope) {
    if (!isKeyringAvailable() || listId.isEmpty()) {
        return false;
    }
    if (dbScope == currentDbScope()) {
        m_keyringTokens.remove(scopedKey(listId));
    }
    QDBusConnection bus = activeBus();
    QDBusMessage searchMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("SearchItems")
    );

    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    attributes.insert(QStringLiteral("list_id"), listId);
    if (!dbScope.isEmpty()) {
        attributes.insert(QStringLiteral("db_path"), dbScope);
    }
    searchMsg << QVariant::fromValue(attributes);

    const QDBusMessage searchReply = bus.call(searchMsg, QDBus::BlockWithGui, 1000);
    if (searchReply.type() != QDBusMessage::ReplyMessage || searchReply.arguments().isEmpty()) {
        return false;
    }

    const QList<QDBusObjectPath> unlockedInitial = parseObjectPathList(searchReply.arguments().at(0));
    QList<QDBusObjectPath> itemsToDelete = unlockedInitial;
    int lockedCount = 0;
    if (searchReply.arguments().size() > 1) {
        const QList<QDBusObjectPath> locked = parseObjectPathList(searchReply.arguments().at(1));
        if (!locked.isEmpty()) {
            lockedCount = locked.size();
            const QList<QDBusObjectPath> unlockedNow = unlockObjects(locked);
            itemsToDelete.append(unlockedNow);
        }
    }

    for (const auto& item : itemsToDelete) {
        QDBusMessage delMsg = QDBusMessage::createMethodCall(
            m_serviceName,
            item.path(),
            QStringLiteral("org.freedesktop.Secret.Item"),
            QStringLiteral("Delete")
        );
        bus.call(delMsg, QDBus::BlockWithGui, 1000);
    }

    if (lockedCount > 0 && itemsToDelete.size() < (unlockedInitial.size() + lockedCount)) {
        return false;
    }
    return true;
}

QJsonObject CredentialStore::readFallbackJson() const {
    const QString path = defaultFallbackFilePath();
    if (path.isEmpty() || !QFile::exists(path)) {
        return {};
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QByteArray data = file.readAll();
    file.close();
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    return doc.object();
}

bool CredentialStore::writeFallbackJson(const QJsonObject& root) {
    const QString path = defaultFallbackFilePath();
    if (path.isEmpty()) {
        return false;
    }
    QFileInfo fi(path);
    QDir dir = fi.dir();

    // Ensure umask 0077 so all created files and directories have owner-only permissions (0600 / 0700)
    // from the initial open/mkdir syscall, preventing any temporary exposure with 0644/0755
    UmaskGuard umaskGuard(0077);

    if (!dir.exists()) {
        dir.mkpath(QStringLiteral("."));
        QFile::setPermissions(dir.absolutePath(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }

    const QJsonDocument doc(root);
    const QByteArray data = doc.toJson(QJsonDocument::Indented);
    if (file.write(data) != data.size()) {
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        return false;
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

bool CredentialStore::storeInFile(const QString& listId, const QString& token) {
    if (listId.isEmpty()) {
        return false;
    }
    const QString dbScope = currentDbScope();
    const QString tokenKey = dbScope.isEmpty() ? listId : QStringLiteral("%1:%2").arg(dbScope, listId);
    QJsonObject root = readFallbackJson();
    root[QStringLiteral("version")] = 1;
    QJsonObject tokens = root.value(QStringLiteral("tokens")).toObject();
    if (token.isEmpty() && !tokens.contains(tokenKey) && !tokens.contains(listId)) {
        return true;  // nothing to remove: don't rewrite (or create) the file
    }
    if (token.isEmpty()) {
        tokens.remove(tokenKey);
        tokens.remove(listId);
    } else {
        tokens[tokenKey] = token;
        if (tokenKey != listId) {
            tokens.remove(listId);
        }
    }
    root[QStringLiteral("tokens")] = tokens;
    return writeFallbackJson(root);
}

QString CredentialStore::loadFromFile(const QString& listId) const {
    if (listId.isEmpty()) {
        return {};
    }
    return fileTokenFrom(readFallbackJson().value(QStringLiteral("tokens")).toObject(), listId);
}

QString CredentialStore::fileTokenFrom(const QJsonObject& tokens, const QString& listId) const {
    const QString dbScope = currentDbScope();
    const QString tokenKey = dbScope.isEmpty() ? listId : QStringLiteral("%1:%2").arg(dbScope, listId);
    if (tokens.contains(tokenKey)) {
        return tokens.value(tokenKey).toString();
    }
    if (!dbScope.isEmpty() && tokens.contains(listId)) {
        return tokens.value(listId).toString();
    }
    return {};
}

bool CredentialStore::deleteFromFile(const QString& listId) {
    return storeInFile(listId, QString());
}

void CredentialStore::recordPendingDeletion(const QString& listId) {
    if (listId.isEmpty() || m_inMemory) {
        return;
    }
    const QString dbScope = currentDbScope();
    const QString tokenKey = dbScope.isEmpty() ? listId : QStringLiteral("%1:%2").arg(dbScope, listId);
    QJsonObject root = readFallbackJson();
    root[QStringLiteral("version")] = 1;
    QJsonArray pendingArr = root.value(QStringLiteral("pending_deletions")).toArray();
    for (const QJsonValue& val : pendingArr) {
        if (val.toString() == tokenKey) {
            return;
        }
    }
    pendingArr.append(tokenKey);
    root[QStringLiteral("pending_deletions")] = pendingArr;
    writeFallbackJson(root);
}

void CredentialStore::removePendingDeletion(const QString& listId) {
    if (listId.isEmpty() || m_inMemory) {
        return;
    }
    const QString dbScope = currentDbScope();
    const QString tokenKey = dbScope.isEmpty() ? listId : QStringLiteral("%1:%2").arg(dbScope, listId);
    QJsonObject root = readFallbackJson();
    if (!root.contains(QStringLiteral("pending_deletions"))) {
        return;
    }
    const QJsonArray pendingArr = root.value(QStringLiteral("pending_deletions")).toArray();
    QJsonArray newArr;
    bool found = false;
    for (const QJsonValue& val : pendingArr) {
        const QString str = val.toString();
        if (str == tokenKey || (dbScope.isEmpty() && str == listId)) {
            found = true;
        } else {
            newArr.append(val);
        }
    }
    if (found) {
        if (newArr.isEmpty()) {
            root.remove(QStringLiteral("pending_deletions"));
        } else {
            root[QStringLiteral("pending_deletions")] = newArr;
        }
        writeFallbackJson(root);
    }
}

void CredentialStore::processPendingDeletions() {
    if (m_inMemory || !isKeyringAvailable() || m_unlockPromptDismissed) {
        return;
    }
    const QString dbScope = currentDbScope();
    const QString prefix = dbScope.isEmpty() ? QString() : dbScope + QStringLiteral(":");

    QJsonObject root = readFallbackJson();
    if (!root.contains(QStringLiteral("pending_deletions"))) {
        return;
    }
    const QJsonArray pendingArr = root.value(QStringLiteral("pending_deletions")).toArray();
    if (pendingArr.isEmpty()) {
        return;
    }

    QJsonArray remainingArr;
    bool modified = false;

    for (const QJsonValue& val : pendingArr) {
        const QString itemKey = val.toString();
        QString listId;
        bool matchesScope = false;
        if (!prefix.isEmpty()) {
            if (itemKey.startsWith(prefix)) {
                matchesScope = true;
                listId = itemKey.mid(prefix.length());
            }
        } else {
            if (!itemKey.contains(QLatin1Char(':'))) {
                matchesScope = true;
                listId = itemKey;
            }
        }

        if (matchesScope && !listId.isEmpty()) {
            if (deleteFromKeyring(listId)) {
                modified = true;
                continue;
            }
        } else if (!matchesScope) {
            // Recorded under a database path that no longer exists (the database was moved or renamed since):
            // no instance will ever open that scope again, so delete it from here. A path that still exists
            // is another database, whose own instance deletes it.
            const int sep = itemKey.lastIndexOf(QLatin1Char(':'));
            const QString otherScope = sep > 0 ? itemKey.left(sep) : QString();
            const QString otherListId = sep > 0 ? itemKey.mid(sep + 1) : QString();
            if (!otherListId.isEmpty() && QDir::isAbsolutePath(otherScope) && isOrphanedScope(otherScope)
                && deleteFromKeyring(otherListId, otherScope)) {
                modified = true;
                continue;
            }
        }
        remainingArr.append(val);
    }

    if (modified) {
        if (remainingArr.isEmpty()) {
            root.remove(QStringLiteral("pending_deletions"));
        } else {
            root[QStringLiteral("pending_deletions")] = remainingArr;
        }
        writeFallbackJson(root);
    }
}

bool CredentialStore::storeToken(const QString& listId, const QString& token) {
    BusyScope busy(*this);
    if (listId.isEmpty()) {
        return false;
    }
    removePendingDeletion(listId);
    if (m_inMemory) {
        if (token.isEmpty()) {
            m_inMemoryTokens.remove(listId);
        } else {
            m_inMemoryTokens[listId] = token;
        }
        return true;
    }

    if (token.isEmpty()) {
        return deleteToken(listId);
    }

    if (isKeyringAvailable()) {
        // An unchanged token (every settings save) is not written again (KB-157).
        const auto known = m_keyringTokens.constFind(scopedKey(listId));
        if ((known != m_keyringTokens.constEnd() && *known == token) || storeInKeyring(listId, token)) {
            deleteFromFile(listId);
            return true;
        }
    }

    return storeInFile(listId, token);
}

QString CredentialStore::loadToken(const QString& listId) {
    BusyScope busy(*this);
    if (listId.isEmpty()) {
        return {};
    }
    if (m_inMemory) {
        return m_inMemoryTokens.value(listId);
    }

    // Prefer the fallback file: a token only exists in credentials.json if a previous
    // keyring write failed (e.g. wallet was locked or offline) or from manual/migration edits.
    // If a fallback token exists, it is newer than any stale item remaining in the keyring.
    const QString fileToken = loadFromFile(listId);
    if (!fileToken.isEmpty()) {
        if (isKeyringAvailable() && storeInKeyring(listId, fileToken)) {
            deleteFromFile(listId);
        }
        return fileToken;
    }

    if (isKeyringAvailable()) {
        const QString keyringToken = loadFromKeyring(listId);
        if (!keyringToken.isEmpty()) {
            return keyringToken;
        }
    }

    // The database was renamed or moved outside the app: take over the tokens left under its old path.
    const QString orphanedToken = loadOrphanedToken(listId);
    if (!orphanedToken.isEmpty() && storeToken(listId, orphanedToken)) {
        deleteOrphanedTokens(listId);
    }
    return orphanedToken;
}

QHash<QString, QString> CredentialStore::loadTokens(const QStringList& listIds) {
    BusyScope busy(*this);
    QHash<QString, QString> result;
    if (m_inMemory) {
        for (const QString& listId : listIds) {
            result.insert(listId, m_inMemoryTokens.value(listId));
        }
        return result;
    }

    const QJsonObject fileTokens = readFallbackJson().value(QStringLiteral("tokens")).toObject();
    const bool keyring = isKeyringAvailable();
    QStringList fromKeyring;
    for (const QString& listId : listIds) {
        if (listId.isEmpty() || result.contains(listId)) {
            continue;
        }
        const QString fileToken = fileTokenFrom(fileTokens, listId);
        if (fileToken.isEmpty()) {
            fromKeyring.append(listId);
            continue;
        }
        // As in loadToken: a fallback file token is newer than the keyring item and moves there.
        if (keyring && storeInKeyring(listId, fileToken)) {
            deleteFromFile(listId);
        }
        result.insert(listId, fileToken);
    }

    KeyringSnapshot snapshot;
    if (keyring && !fromKeyring.isEmpty()) {
        snapshot = readKeyringTokens(fromKeyring);
    }
    for (const QString& listId : std::as_const(fromKeyring)) {
        const QString token = snapshot.tokens.value(listId);
        if (!token.isEmpty()) {
            m_keyringTokens.insert(scopedKey(listId), token);
            result.insert(listId, token);
        } else if (snapshot.orphaned.contains(listId) || !orphanedFileKeys(listId, fileTokens).isEmpty()) {
            // A leftover under an old database path (KB-158) is taken over one list at a time; rare.
            result.insert(listId, loadToken(listId));
        } else {
            result.insert(listId, QString());
        }
    }
    return result;
}

CredentialStore::KeyringSnapshot CredentialStore::readKeyringTokens(const QStringList& listIds) {
    KeyringSnapshot snapshot;
    const QString dbScope = currentDbScope();
    const QSet<QString> wanted(listIds.cbegin(), listIds.cend());

    QDBusMessage searchMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("SearchItems")
    );
    StringStringMap attributes;
    attributes.insert(QStringLiteral("application"), QStringLiteral("go-for-it-qt"));
    searchMsg << QVariant::fromValue(attributes);
    QDBusConnection bus = activeBus();
    const QDBusMessage searchReply = bus.call(searchMsg, QDBus::BlockWithGui, 2000);
    if (searchReply.type() != QDBusMessage::ReplyMessage || searchReply.arguments().isEmpty()) {
        return snapshot;
    }

    enum class Kind { Other, Current, Orphaned };
    const auto kindOf = [&](const QDBusObjectPath& item, QString& listId) {
        const auto attrs = keyringItemAttributes(item.path());
        if (!attrs) {
            return Kind::Other;
        }
        listId = attrs->value(QStringLiteral("list_id"));
        if (!wanted.contains(listId)) {
            return Kind::Other;
        }
        const QString dbPath = attrs->value(QStringLiteral("db_path"));
        if (dbScope.isEmpty() || dbPath == dbScope) {
            return Kind::Current;
        }
        return isOrphanedScope(dbPath) ? Kind::Orphaned : Kind::Other;
    };

    QHash<QString, QDBusObjectPath> current;
    const auto collect = [&](const QList<QDBusObjectPath>& items) {
        for (const auto& item : items) {
            QString listId;
            const Kind kind = kindOf(item, listId);
            if (kind == Kind::Current && !current.contains(listId)) {
                current.insert(listId, item);
            } else if (kind == Kind::Orphaned) {
                snapshot.orphaned.insert(listId);
            }
        }
    };
    collect(parseObjectPathList(searchReply.arguments().at(0)));

    if (searchReply.arguments().size() > 1) {
        QList<QDBusObjectPath> lockedRelevant;
        for (const auto& item : parseObjectPathList(searchReply.arguments().at(1))) {
            QString listId;
            const Kind kind = kindOf(item, listId);
            if (kind == Kind::Orphaned) {
                snapshot.orphaned.insert(listId);
            }
            if (kind != Kind::Other) {
                lockedRelevant.append(item);
            }
        }
        if (!lockedRelevant.isEmpty()) {
            // Usually starts the password prompt and returns nothing; keyringUnlockFinished reloads.
            collect(unlockObjects(lockedRelevant));
        }
    }

    QString sessionPath;
    if (current.isEmpty() || !openSecretServiceSession(sessionPath)) {
        return snapshot;
    }
    QList<QDBusObjectPath> items;
    QHash<QString, QString> listOfItem;
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        items.append(it.value());
        listOfItem.insert(it.value().path(), it.key());
    }

    QDBusMessage secretsMsg = QDBusMessage::createMethodCall(
        m_serviceName,
        QStringLiteral("/org/freedesktop/secrets"),
        QStringLiteral("org.freedesktop.Secret.Service"),
        QStringLiteral("GetSecrets")
    );
    secretsMsg << QVariant::fromValue(items) << QVariant::fromValue(QDBusObjectPath(sessionPath));
    const QDBusMessage secretsReply = bus.call(secretsMsg, QDBus::BlockWithGui, 2000);
    if (secretsReply.type() == QDBusMessage::ReplyMessage && !secretsReply.arguments().isEmpty()
        && secretsReply.arguments().at(0).canConvert<QDBusArgument>()) {
        const QDBusArgument arg = secretsReply.arguments().at(0).value<QDBusArgument>();
        arg.beginMap();
        while (!arg.atEnd()) {
            QDBusObjectPath item;
            SecretServiceSecret secret;
            arg.beginMapEntry();
            arg >> item >> secret;
            arg.endMapEntry();
            const QString token = QString::fromUtf8(secret.value);
            if (listOfItem.contains(item.path()) && !token.isEmpty()) {
                snapshot.tokens.insert(listOfItem.value(item.path()), token);
            }
        }
        arg.endMap();
        return snapshot;
    }
    // A service without GetSecrets: one request per item.
    for (const auto& item : std::as_const(items)) {
        const QString token = readKeyringSecret(item.path(), sessionPath);
        if (!token.isEmpty()) {
            snapshot.tokens.insert(listOfItem.value(item.path()), token);
        }
    }
    return snapshot;
}

bool CredentialStore::deleteToken(const QString& listId) {
    BusyScope busy(*this);
    if (listId.isEmpty()) {
        return false;
    }
    removePendingDeletion(listId);
    if (m_inMemory) {
        m_inMemoryTokens.remove(listId);
        return true;
    }
    bool ok = true;
    if (isKeyringAvailable()) {
        ok = deleteFromKeyring(listId) && ok;
    }
    ok = deleteFromFile(listId) && ok;
    // A cleared token must not come back from a leftover under an old database path.
    deleteOrphanedTokens(listId);
    return ok;
}

bool CredentialStore::removeListCredentials(const QString& listId) {
    BusyScope busy(*this);
    if (listId.isEmpty()) {
        return false;
    }
    if (m_inMemory) {
        m_inMemoryTokens.remove(listId);
        return true;
    }
    deleteFromFile(listId);
    deleteOrphanedTokens(listId);
    bool deletedFromKeyring = false;
    if (isKeyringAvailable()) {
        deletedFromKeyring = deleteFromKeyring(listId);
    }
    if (!deletedFromKeyring) {
        recordPendingDeletion(listId);
    } else {
        removePendingDeletion(listId);
    }
    return true;
}

int CredentialStore::migratePlaintextDatabaseTokens() {
    BusyScope busy(*this);
    auto& dbMgr = DatabaseManager::instance();
    if (!dbMgr.isOpen()) {
        return 0;
    }
    QSqlQuery q(dbMgr.db());
    if (!q.exec(QStringLiteral("SELECT id, api_token FROM lists WHERE api_token IS NOT NULL AND api_token != ''"))) {
        return 0;
    }
    int migratedCount = 0;
    QVector<QPair<QString, QString>> toMigrate;
    while (q.next()) {
        const QString id = q.value(0).toString();
        const QString token = q.value(1).toString();
        if (!id.isEmpty() && !token.isEmpty()) {
            toMigrate.append({id, token});
        }
    }
    for (const auto& item : toMigrate) {
        if (storeToken(item.first, item.second)) {
            QSqlQuery updateQ(dbMgr.db());
            updateQ.prepare(QStringLiteral("UPDATE lists SET api_token = '' WHERE id = :id"));
            updateQ.bindValue(QStringLiteral(":id"), item.first);
            if (updateQ.exec()) {
                ++migratedCount;
            }
        }
    }
    return migratedCount;
}

} // namespace gofi
