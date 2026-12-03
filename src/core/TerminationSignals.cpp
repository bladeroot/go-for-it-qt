#include "TerminationSignals.h"

#include <QCoreApplication>
#include <QSocketNotifier>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace gofi {

namespace {

int s_signalPipe[2] = {-1, -1};
volatile sig_atomic_t s_quitRequested = 0;

void onTerminationSignal(int sig) {
    if (s_quitRequested) {
        // Still running after the first request (e.g. stuck in a nested event loop): give up.
        ::signal(sig, SIG_DFL);
        ::raise(sig);
        return;
    }
    s_quitRequested = 1;
    const char byte = static_cast<char>(sig);
    (void)!::write(s_signalPipe[1], &byte, 1);  // async-signal-safe; the event loop does the rest
}

} // namespace

void installQuitOnTerminationSignals(QCoreApplication* app) {
    if (!app || s_signalPipe[0] >= 0) {
        return;
    }
    if (::pipe2(s_signalPipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        s_signalPipe[0] = s_signalPipe[1] = -1;
        return;
    }
    auto* notifier = new QSocketNotifier(s_signalPipe[0], QSocketNotifier::Read, app);
    QObject::connect(notifier, &QSocketNotifier::activated, app, []() {
        char buf[16];
        while (::read(s_signalPipe[0], buf, sizeof buf) > 0) {
        }
        QCoreApplication::quit();
    });

    struct sigaction action {};
    action.sa_handler = onTerminationSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    for (const int sig : {SIGTERM, SIGHUP, SIGINT}) {
        ::sigaction(sig, &action, nullptr);
    }
}

} // namespace gofi
