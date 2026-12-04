#pragma once

#include <QByteArray>
#include <QLockFile>
#include <QObject>
#include <QString>
#include <memory>

class QLocalServer;

namespace gofi {

// One GUI and one TUI per database (the two front ends may run side by side): the first instance of a kind
// holds a lock file and listens on a local socket next to it (both in the runtime directory, named after the
// kind and a hash of the database path). A second GUI for the same database finds the lock taken, asks the
// first one to show its window (also from the tray; it passes its XDG activation token, so Wayland compositors
// let the window take focus) and exits; a second TUI prints a warning naming the running one and exits.
// A lock left by a crashed instance is taken over (QLockFile checks the owner's pid).
class SingleInstance : public QObject {
    Q_OBJECT
public:
    enum class Role {
        Primary,     // this process owns the database and listens for activation requests
        Secondary,   // another process owns it; call activatePrimary() and exit
        Unavailable  // the lock or socket could not be set up; run without the protection
    };

    enum class Kind { Gui, Tui };

    // runtimeDir empty: QStandardPaths::RuntimeLocation.
    SingleInstance(Kind kind, const QString& databasePath, const QString& runtimeDir = {}, QObject* parent = nullptr);
    ~SingleInstance() override;

    Role claim();
    // Secondary only: asks the primary to show its window; true once it confirmed.
    bool activatePrimary(const QByteArray& activationToken, int timeoutMs = 3000);
    // Secondary only: the pid of the instance holding the lock (0 if unknown).
    [[nodiscard]] qint64 ownerPid() const;

    [[nodiscard]] QString socketPath() const { return m_socketPath; }
    [[nodiscard]] QString lockPath() const { return m_lockPath; }

signals:
    void activationRequested(const QString& activationToken);

private:
    void onNewConnection();

    QString m_socketPath;
    QString m_lockPath;
    std::unique_ptr<QLockFile> m_lock;
    QLocalServer* m_server = nullptr;
};

// The TUI's check for both entry points (go-for-it-tui, go-for-it-qt --tui): nullptr after printing a
// warning to stderr when another TUI already runs on this database; otherwise the instance to keep alive.
std::unique_ptr<SingleInstance> claimTuiInstance(const QString& customDbPath);

} // namespace gofi
