#pragma once

class QCoreApplication;

namespace gofi {

// SIGTERM (session stop, kill), SIGHUP (terminal closed) and SIGINT quit the event loop normally instead of
// killing the process, so aboutToQuit and destructors run: a running timer is stopped and logged, and the TUI
// restores the terminal (KB-162). A second signal while quitting ends the process with the default action.
void installQuitOnTerminationSignals(QCoreApplication* app);

} // namespace gofi
