#include "AppPaths.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>

namespace gofi::AppPaths {

QString dataDir() {
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/go-for-it-qt");
}

QString legacyDataDir() {
    return dataDir() + QStringLiteral("/go-for-it-qt");
}

bool migrateLegacyDataDir() {
    const QString legacy = legacyDataDir();
    const QString target = dataDir();
    const QDir legacyDir(legacy);
    if (!QFileInfo(legacy).isDir() || QFileInfo(legacy).isSymLink()) {
        return true;
    }
    const QFileInfoList entries = legacyDir.entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    for (const QFileInfo& entry : entries) {
        const QFileInfo dest(QDir(target).filePath(entry.fileName()));
        if (dest.exists() || dest.isSymLink()) {
            qWarning() << "AppPaths: not moving" << legacy << "to" << target << "because"
                       << dest.filePath() << "already exists";
            return false;
        }
    }
    bool complete = true;
    for (const QFileInfo& entry : entries) {
        const QString dest = QDir(target).filePath(entry.fileName());
        if (!QDir().rename(entry.absoluteFilePath(), dest)) {
            qWarning() << "AppPaths: could not move" << entry.absoluteFilePath() << "to" << dest;
            complete = false;
        }
    }
    if (complete) {
        QDir().rmdir(legacy);
    }

    QSettings boot(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("go-for-it-qt"), QStringLiteral("settings"));
    const QString configured = boot.value(QStringLiteral("Storage/databasePath")).toString().trimmed();
    const QString prefix = legacy + QLatin1Char('/');
    if (configured.startsWith(prefix)) {
        const QString moved = QDir(target).filePath(configured.mid(prefix.size()));
        if (QFileInfo::exists(moved) && !QFileInfo::exists(configured)) {
            boot.setValue(QStringLiteral("Storage/databasePath"), moved);
            boot.sync();
        }
    }
    return complete;
}

} // namespace gofi::AppPaths
