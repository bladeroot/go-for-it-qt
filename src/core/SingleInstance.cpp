#include "SingleInstance.h"
#include "DatabaseManager.h"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QLocalServer>
#include <QLocalSocket>
#include <QStandardPaths>
#include <QTextStream>
#include <QThread>

namespace gofi {

namespace {

constexpr char ActivateCommand[] = "activate";
constexpr char ConfirmReply[] = "ok\n";

QString databaseIdentity(const QString& databasePath) {
    if (databasePath.isEmpty() || databasePath == QLatin1String(":memory:")) return databasePath;
    const QFileInfo info(databasePath);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
}

} // namespace

SingleInstance::SingleInstance(Kind kind, const QString& databasePath, const QString& runtimeDir, QObject* parent)
    : QObject(parent)
{
    QString dir = runtimeDir;
    if (dir.isEmpty()) dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (dir.isEmpty()) dir = QDir::tempPath();
    const QByteArray hash = QCryptographicHash::hash(databaseIdentity(databasePath).toUtf8(), QCryptographicHash::Sha1).toHex().left(16);
    const QString base = QDir(dir).filePath(QStringLiteral("go-for-it-qt-%1-%2")
        .arg(kind == Kind::Gui ? QStringLiteral("gui") : QStringLiteral("tui"), QString::fromLatin1(hash)));
    m_socketPath = base + QStringLiteral(".sock");
    m_lockPath = base + QStringLiteral(".lock");
}

SingleInstance::~SingleInstance() {
    if (m_server) {
        m_server->close();  // removes the socket file
    }
}

SingleInstance::Role SingleInstance::claim() {
    if (!QDir().mkpath(QFileInfo(m_lockPath).absolutePath())) return Role::Unavailable;
    m_lock = std::make_unique<QLockFile>(m_lockPath);
    m_lock->setStaleLockTime(0);  // stale only when the owner process is gone
    if (!m_lock->tryLock(0)) {
        const QLockFile::LockError error = m_lock->error();
        m_lock.reset();
        return error == QLockFile::LockFailedError ? Role::Secondary : Role::Unavailable;
    }
    // A socket file left by a crashed owner would make listen() fail.
    QLocalServer::removeServer(m_socketPath);
    m_server = new QLocalServer(this);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server->listen(m_socketPath)) {
        delete m_server;
        m_server = nullptr;
        // Still the only owner; a second instance just cannot ask us to show the window.
        return Role::Primary;
    }
    connect(m_server, &QLocalServer::newConnection, this, &SingleInstance::onNewConnection);
    return Role::Primary;
}

void SingleInstance::onNewConnection() {
    while (QLocalSocket* socket = m_server->nextPendingConnection()) {
        connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QLocalSocket::readyRead, this, [this, socket]() {
            if (!socket->canReadLine()) {
                if (socket->bytesAvailable() > 4096) socket->abort();
                return;
            }
            const QByteArray line = socket->readLine().trimmed();
            const qsizetype space = line.indexOf(' ');
            const QByteArray command = space < 0 ? line : line.left(space);
            if (command != ActivateCommand) {
                socket->abort();
                return;
            }
            const QString token = space < 0 ? QString() : QString::fromUtf8(line.mid(space + 1));
            socket->write(ConfirmReply);
            socket->flush();
            socket->disconnectFromServer();
            emit activationRequested(token);
        });
    }
}

qint64 SingleInstance::ownerPid() const {
    QLockFile probe(m_lockPath);
    qint64 pid = 0;
    QString host;
    QString app;
    return probe.getLockInfo(&pid, &host, &app) ? pid : 0;
}

bool SingleInstance::activatePrimary(const QByteArray& activationToken, int timeoutMs) {
    const QDeadlineTimer deadline(timeoutMs);
    // The owner may hold the lock but not listen yet (it is starting up at the same moment).
    while (true) {
        QLocalSocket socket;
        socket.connectToServer(m_socketPath);
        if (socket.waitForConnected(int(qMax<qint64>(1, deadline.remainingTime())))) {
            QByteArray message(ActivateCommand);
            const QByteArray token = activationToken.trimmed();
            if (!token.isEmpty() && !token.contains('\n')) message += ' ' + token;
            message += '\n';
            socket.write(message);
            if (!socket.waitForBytesWritten(int(qMax<qint64>(1, deadline.remainingTime())))) return false;
            QByteArray reply;
            while (!reply.contains('\n') && socket.waitForReadyRead(int(qMax<qint64>(1, deadline.remainingTime())))) {
                reply += socket.readAll();
            }
            return reply.startsWith(ConfirmReply);
        }
        if (deadline.hasExpired()) return false;
        QThread::msleep(50);
    }
}

std::unique_ptr<SingleInstance> claimTuiInstance(const QString& customDbPath) {
    const QString databasePath = DatabaseManager::resolveDatabasePath(customDbPath);
    auto instance = std::make_unique<SingleInstance>(SingleInstance::Kind::Tui, databasePath);
    if (instance->claim() != SingleInstance::Role::Secondary) return instance;
    QTextStream err(stderr);
    err << "Go for It Qt TUI is already running for this database";
    if (const qint64 pid = instance->ownerPid(); pid > 0) err << " (pid " << pid << ")";
    err << ": " << databasePath << "\n"
        << "Switch to that terminal, or use --db to open another database. The GUI may run next to it.\n";
    return nullptr;
}

} // namespace gofi
