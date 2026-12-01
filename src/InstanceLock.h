//
// Created by mctrivia on 21/12/24.
//
// Cross-platform single-instance guard.
//   - Windows: a named mutex in Global\ (one per machine, every session - a second
//     node would fight the first over chain.db and its ports), Local\ if Global\ cannot
//     be created.  The OS releases it automatically on process exit
//     OR crash, so no signal-handler cleanup is needed - which also means it does
//     NOT install SIGINT/SIGTERM handlers that would fight the node's graceful
//     shutdown).
//   - POSIX:   a PID lock file + flock (the original mctrivia implementation).
//

#ifndef INSTANCELOCK_H
#define INSTANCELOCK_H

#include <string>

class InstanceLock {
public:
    explicit InstanceLock(const std::string &lockName);
    ~InstanceLock();

    // Attempts to acquire the lock, returns true if successful.  waitMs > 0 keeps retrying
    // for that long while another holder exists - lets a node restarted straight after the
    // old one exited (supervisor, update) start while the old process is still winding down.
    bool acquire(unsigned int waitMs = 0);

    // Windows: true when the last acquire() failed because another process holds the lock
    // (as opposed to the lock not being creatable at all).
    bool heldElsewhere() const { return _heldElsewhere; }

    // Windows: best effort to bring another process's window with exactly this title to the
    // foreground (restoring it if minimised).  Windows may refuse the switch, and a tab in
    // Windows Terminal is not found this way.  No-op elsewhere.
    static void showWindowTitled(const std::string& title);

    // Releases the lock (optional, auto-cleans on exit)
    void release();

private:
    std::string _lockFilePath;
    bool _heldElsewhere = false;
#ifdef _WIN32
    void* _mutexHandle;            // HANDLE to the named mutex (nullptr = not held)
#else
    static int _lockFileDescriptor;
    void setupSignalHandlers();
    static void cleanupOnSignal(int sig);
#endif
};

#endif // INSTANCELOCK_H
