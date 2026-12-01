//
// Created by mctrivia on 21/12/24.
//
// Cross-platform single-instance guard - see InstanceLock.h.
//

#include "InstanceLock.h"
#include <iostream>
#include <csignal>
#include <fstream>
#include <string>

#ifndef _WIN32
// Static POSIX lock-file descriptor. Only declared (in InstanceLock.h) on
// non-Windows; the Windows build uses a named mutex (_mutexHandle) instead, so
// this definition must be guarded or MSVC errors that it's not a member.
int InstanceLock::_lockFileDescriptor = -1;
#endif

#ifdef _WIN32
// ============================== Windows ==============================
#include <windows.h>

// Constructor: remember the mutex name.  acquire() puts it in Global\ (all sessions on
// the machine) and falls back to Local\ (this login session) only if that fails.
InstanceLock::InstanceLock(const std::string &lockName) : _mutexHandle(nullptr) {
    _lockFilePath = "DigiAsset_" + lockName;
}

// Attempt to acquire the lock via a named mutex.  The mutex exists exactly as long as a
// process holds a handle to it, so "already exists" means another instance is running.
bool InstanceLock::acquire(unsigned int waitMs) {
    _heldElsewhere = false;
    DWORD started = GetTickCount();
    while (true) {
        HANDLE h = CreateMutexA(nullptr, TRUE, ("Global\\" + _lockFilePath).c_str());
        DWORD err = GetLastError();
        if (h == nullptr && err == ERROR_ACCESS_DENIED) {
            //the name exists but was made by another security context (an elevated or
            //service-run node) whose mutex we may not open: that is a running instance too.
            //Falling back to Local\ here would start a second node next to it
            err = ERROR_ALREADY_EXISTS;
        } else if (h == nullptr) {
            //Global\ not available at all (restricted token): one per session is the best we can do
            h = CreateMutexA(nullptr, TRUE, ("Local\\" + _lockFilePath).c_str());
            err = GetLastError();
            if (h == nullptr) {
                std::cerr << "Failed to create instance lock (error " << err << ")." << std::endl;
                return false;
            }
        }
        if (h != nullptr && err != ERROR_ALREADY_EXISTS) {
            // Held for the lifetime of the process; Windows releases it automatically on
            // normal exit OR crash, so no signal-handler cleanup is required.
            _mutexHandle = h;
            return true;
        }
        if (h != nullptr) CloseHandle(h);
        if (GetTickCount() - started >= waitMs) break;
        Sleep(250);
    }
    _heldElsewhere = true;
    return false;
}

void InstanceLock::showWindowTitled(const std::string& title) {
    HWND existing = FindWindowA(nullptr, title.c_str());
    if (existing == nullptr || existing == GetConsoleWindow()) return;
    if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
    SetForegroundWindow(existing);
}

// Release the mutex (also happens automatically on process exit).
void InstanceLock::release() {
    if (_mutexHandle != nullptr) {
        ReleaseMutex((HANDLE) _mutexHandle);
        CloseHandle((HANDLE) _mutexHandle);
        _mutexHandle = nullptr;
    }
}

InstanceLock::~InstanceLock() {
    release();
}

#elif defined(__APPLE__)
// ============================== macOS ==============================

#include <mach-o/dyld.h>
#include <unistd.h>
#include <csignal>
#include <sys/file.h>
#include <fcntl.h>
#include <limits.h>

static std::string getExecutablePath() {
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) == 0) {
        std::string exePath(path);
        return exePath.substr(0, exePath.find_last_of('/'));
    }
    return ".";
}

InstanceLock::InstanceLock(const std::string& lockName) {
    _lockFilePath = getExecutablePath() + "/" + lockName + ".lock";
}

bool InstanceLock::acquire(unsigned int /*waitMs: Windows only*/) {
    _lockFileDescriptor = open(_lockFilePath.c_str(), O_CREAT | O_RDWR, 0666);
    if (_lockFileDescriptor < 0) {
        std::cerr << "Failed to open or create lock file: " << _lockFilePath << std::endl;
        return false;
    }

    pid_t existingPid = 0;
    std::ifstream inFile(_lockFilePath);
    inFile >> existingPid;
    inFile.close();

    if (existingPid > 0 && kill(existingPid, 0) == 0) {
        std::cerr << "Another instance is already running (PID " << existingPid << ")." << std::endl;
        return false;
    }

    if (flock(_lockFileDescriptor, LOCK_EX | LOCK_NB) == -1) {
        std::cerr << "Another instance is already running (active lock)." << std::endl;
        return false;
    }

    ftruncate(_lockFileDescriptor, 0);
    dprintf(_lockFileDescriptor, "%d\n", getpid());

    setupSignalHandlers();
    return true;
}

void InstanceLock::setupSignalHandlers() {
    signal(SIGINT,  cleanupOnSignal);
    signal(SIGTERM, cleanupOnSignal);
    signal(SIGSEGV, cleanupOnSignal);
    signal(SIGABRT, cleanupOnSignal);
}

void InstanceLock::cleanupOnSignal(int sig) {
    if (_lockFileDescriptor != -1) {
        unlink(getExecutablePath().append("/digiasset_core.lock").c_str());
    }
    exit(sig);
}

InstanceLock::~InstanceLock() { release(); }

void InstanceLock::release() {
    if (_lockFileDescriptor != -1) {
        unlink(_lockFilePath.c_str());
        close(_lockFileDescriptor);
    }
}

#else // Linux

#include <unistd.h>
#include <csignal>
#include <sys/file.h>
#include <fcntl.h>
#include <limits.h>

static std::string getExecutablePath() {
    char path[PATH_MAX];
    ssize_t count = readlink("/proc/self/exe", path, PATH_MAX);
    if (count != -1) {
        std::string exePath(path, count);
        return exePath.substr(0, exePath.find_last_of('/'));
    }
    return ".";
}

InstanceLock::InstanceLock(const std::string& lockName) {
    _lockFilePath = getExecutablePath() + "/" + lockName + ".lock";
}

bool InstanceLock::acquire(unsigned int /*waitMs: Windows only*/) {
    _lockFileDescriptor = open(_lockFilePath.c_str(), O_CREAT | O_RDWR, 0666);
    if (_lockFileDescriptor < 0) {
        std::cerr << "Failed to open or create lock file: " << _lockFilePath << std::endl;
        return false;
    }

    pid_t existingPid = 0;
    std::ifstream inFile(_lockFilePath);
    inFile >> existingPid;
    inFile.close();

    if (existingPid > 0 && kill(existingPid, 0) == 0) {
        std::cerr << "Another instance is already running (PID " << existingPid << ")." << std::endl;
        return false;
    }

    if (flock(_lockFileDescriptor, LOCK_EX | LOCK_NB) == -1) {
        std::cerr << "Another instance is already running (active lock)." << std::endl;
        return false;
    }

    ftruncate(_lockFileDescriptor, 0);
    dprintf(_lockFileDescriptor, "%d\n", getpid());

    setupSignalHandlers();
    return true;
}

void InstanceLock::setupSignalHandlers() {
    signal(SIGINT,  cleanupOnSignal);
    signal(SIGTERM, cleanupOnSignal);
    signal(SIGSEGV, cleanupOnSignal);
    signal(SIGABRT, cleanupOnSignal);
}

void InstanceLock::cleanupOnSignal(int sig) {
    if (_lockFileDescriptor != -1) {
        unlink(getExecutablePath().append("/digiasset_core.lock").c_str());
    }
    exit(sig);
}

InstanceLock::~InstanceLock() { release(); }

void InstanceLock::release() {
    if (_lockFileDescriptor != -1) {
        unlink(_lockFilePath.c_str());
        close(_lockFileDescriptor);
    }
}

#endif

#ifndef _WIN32
void InstanceLock::showWindowTitled(const std::string&) {}
#endif
