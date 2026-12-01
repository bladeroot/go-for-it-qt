#pragma once

#include <QString>

namespace gofi::AppPaths {

// Per-user data directory, ~/.local/share/go-for-it-qt. Qt's AppDataLocation is
// <data>/<organization>/<application>; both are "go-for-it-qt", so versions up to 2.0.7 kept their data
// one level deeper, in ~/.local/share/go-for-it-qt/go-for-it-qt.
[[nodiscard]] QString dataDir();
[[nodiscard]] QString legacyDataDir();

// Moves the contents of legacyDataDir() up into dataDir() and points Storage/databasePath at the new
// place. All or nothing: if any entry already exists in dataDir(), nothing is moved (a database and its
// -wal/-shm files must stay together) and false is returned. Returns true when there is nothing to move.
bool migrateLegacyDataDir();

} // namespace gofi::AppPaths
