/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#if __has_include(<sys/inotify.h>)
#define HAS_INOTIFY 1
#include <sys/inotify.h>
#endif

#include <sys/stat.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <unistd.h>
#include <vector>

#include "FileMonitor.h"
#include "Timers.h"
#include "common_mini.h"
#include "log.h"

#ifdef PLATFORM_OSX
#include <sys/event.h>
#endif

class FileMonitorInfo {
public:
    FileMonitorInfo() = default;
    ~FileMonitorInfo() = default;

    // More than the time in whole seconds: two saves within one second are two
    // changes.  The inode tells a file renamed over this one from it.
    bool checkForChanges(const std::string& fn) {
        struct stat st;
        long long now[4] = { 0, 0, 0, 0 };
        if (stat(fn.c_str(), &st) == 0) {
#ifdef PLATFORM_OSX
            const struct timespec& mt = st.st_mtimespec;
#else
            const struct timespec& mt = st.st_mtim;
#endif
            now[0] = mt.tv_sec;
            now[1] = mt.tv_nsec;
            now[2] = st.st_size;
            now[3] = (long long)st.st_ino;
        } else if (errno != ENOENT && errno != ENOTDIR) {
            return false; // there, but not readable at this moment
        }
        if (memcmp(now, seen, sizeof(now)) != 0) {
            memcpy(seen, now, sizeof(now));
            return true; // File has changed
        }
        return false; // No change
    }

    long long seen[4] = { 0, 0, 0, 0 }; // modified (s, ns), size and inode; 0s if missing
#ifdef PLATFORM_OSX
    int watchFd = -1;       // open for kqueue to report writes to the file
    long long watchIno = 0; // the inode that is
#endif
    int inotify_watch_fd = -1; // Inotify watch descriptor
    bool isDirectory = false;  // Is this a directory, just looking for create/delete events

    std::map<std::string, std::function<void()>> callbacks; // Callbacks for this file
};

#ifndef HAS_INOTIFY
// macOS and Windows.  The system says that something in a folder changed, and
// fileChangedEvent() then looks at the watched files for what it was.  Only if
// a folder can't be watched are the files looked at every POLL_MS instead.
static constexpr int SETTLE_MS = 50; // a save is several events: look once after them
static constexpr int POLL_MS = 2000;
static const std::string CHANGED_TIMER = "FileMonitorChanged";
static const std::string POLL_TIMER = "FileMonitor";
static std::atomic<bool> s_checkPending{ false };
static std::atomic<bool> s_running{ false };
static std::function<void()> s_check; // set before s_running, then only read

// From any thread.
static void FilesChanged() {
    if (s_running && !s_checkPending.exchange(true)) {
        Timers::INSTANCE.addTimer(CHANGED_TIMER, GetTimeMS() + SETTLE_MS, []() {
            // Before looking, so that a change made meanwhile gets a look too.
            s_checkPending = false;
            s_check();
        });
    }
}

// The rest are guarded by FileMonitor::mutex_.
static std::set<std::string> s_folders;   // watched
static std::set<std::string> s_unwatched; // could not be: polled
static bool s_polling = false;
#ifdef PLATFORM_OSX
static int s_kqueue = -1;

static int WatchPath(const std::string& path, struct stat* st) {
    if (s_kqueue < 0) {
        s_kqueue = kqueue();
        if (s_kqueue < 0) {
            return -1;
        }
        fcntl(s_kqueue, F_SETFD, FD_CLOEXEC);
    }
    // O_EVTONLY: does not keep its volume from being ejected
    int fd = open(path.c_str(), O_EVTONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct kevent change;
    EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME, 0, nullptr);
    if (kevent(s_kqueue, &change, 1, nullptr, 0, nullptr) < 0 || (st && fstat(fd, st) != 0)) {
        close(fd);
        return -1;
    }
    return fd;
}
#endif

static bool WatchFolder(const std::string& folder) {
#ifdef PLATFORM_WINDOWS
    return fpp_watch_folder(folder.c_str(), FilesChanged);
#else
    // Reports files made, renamed and deleted in it, not writes to them.
    // Stays open: the folders are watched for as long as fppd runs.
    return WatchPath(folder, nullptr) >= 0;
#endif
}

// Watches the file at `path` now, if it isn't the one already watched.
static void WatchFile(const std::string& path, FileMonitorInfo& info) {
#ifdef PLATFORM_OSX
    if (info.watchFd >= 0 && info.watchIno == info.seen[3]) {
        return;
    }
    if (info.watchFd >= 0) {
        close(info.watchFd); // which also ends its kevent
        info.watchFd = -1;
    }
    struct stat st;
    info.watchFd = WatchPath(path, &st);
    info.watchIno = info.watchFd >= 0 ? (long long)st.st_ino : 0;
#endif
}
#endif

FileMonitor FileMonitor::INSTANCE;
FileMonitor::FileMonitor() :
    inotify_fd_(-1) {
#ifdef HAS_INOTIFY
    inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
#endif
}
FileMonitor::~FileMonitor() {
#ifdef HAS_INOTIFY
    if (inotify_fd_ >= 0) {
        close(inotify_fd_);
        inotify_fd_ = -1;
    }
#endif
}

void FileMonitor::Initialize(std::map<int, std::function<bool(int)>>& callbacks) {
    if (inotify_fd_ >= 0) {
        callbacks[inotify_fd_] = [this](int fd) {
            this->fileChangedEvent();
            return false;
        };
    }
#ifndef HAS_INOTIFY
    s_check = [this]() { this->fileChangedEvent(); };
    s_running = true;
#ifdef PLATFORM_OSX
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (s_kqueue >= 0) {
            callbacks[s_kqueue] = [](int fd) {
                struct kevent events[16];
                struct timespec none = { 0, 0 };
                while (kevent(fd, nullptr, 0, events, 16, &none) > 0) {
                }
                FilesChanged();
                return false;
            };
        }
    }
#endif
    // Startup has added files and saved some of them: look at them once, which
    // also starts the polling if a folder needs it.
    FilesChanged();
#endif
}
void FileMonitor::Cleanup() {
#ifdef HAS_INOTIFY
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : fileMapping_) {
        inotify_rm_watch(inotify_fd_, entry.first);
    }
#endif
#ifndef HAS_INOTIFY
    s_running = false;
    Timers::INSTANCE.stopPeriodicTimer(CHANGED_TIMER);
    Timers::INSTANCE.stopPeriodicTimer(POLL_TIMER);
#endif
    fileMapping_.clear();
    files_.clear();
}
FileMonitor& FileMonitor::AddFile(const std::string& id, const std::string& file, const std::function<void()>& callback, bool modificationsOnly) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = files_.find(file);
    if (it == files_.end()) {
        files_[file].checkForChanges(file);
    }
    auto& fileInfo = files_[file];
    fileInfo.callbacks[id] = callback;
#ifdef HAS_INOTIFY
    if (!modificationsOnly) {
        std::string dir = file.substr(0, file.find_last_of("/") + 1);
        auto dit = files_.find(dir);
        if (dit == files_.end()) {
            // IN_MOVED_TO catches files that appear via an atomic rename
            // (write-temp-then-rename), which is how config files are written so
            // a reader never sees a partially-written file. Without it, watchers
            // on rename-replaced files would silently stop firing.
            int inotify_watch_fd = inotify_add_watch(inotify_fd_, dir.c_str(), IN_CREATE | IN_DELETE | IN_MOVED_TO);
            fileMapping_[inotify_watch_fd] = dir;
            files_[dir].inotify_watch_fd = inotify_watch_fd;
            files_[dir].isDirectory = true; // Mark as directory for create/delete events
        }
    }
    if (FileExists(file) && fileInfo.inotify_watch_fd < 0) {
        // IN_CLOSE_WRITE, not IN_MODIFY: one save is an open with O_TRUNC and
        // one or more writes, each its own IN_MODIFY, so every save ran the
        // callbacks two or more times -- the first time on a truncated file.
        // A channel output reload per event re-created every output twice.
        int inotify_watch_fd = inotify_add_watch(inotify_fd_, file.c_str(), IN_CLOSE_WRITE);
        if (inotify_watch_fd < 0) {
            return *this;
        }
        fileMapping_[inotify_watch_fd] = file;
        fileInfo.inotify_watch_fd = inotify_watch_fd;
    }
#else
    std::string dir = file.substr(0, file.find_last_of("/") + 1);
    if (!s_folders.count(dir) && !s_unwatched.count(dir)) {
        if (WatchFolder(dir)) {
            s_folders.insert(dir);
        } else {
            LogWarn(VB_GENERAL, "Can't watch %s for changes (%s), looking every %d ms\n", dir.c_str(), FPPstrerror(errno), POLL_MS);
            s_unwatched.insert(dir);
        }
    }
    WatchFile(file, fileInfo);
    FilesChanged(); // one made between the look above and the watch
#endif
    return *this;
}
FileMonitor& FileMonitor::RemoveFile(const std::string& id, const std::string& file) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = files_.find(file);
    if (it != files_.end()) {
        it->second.callbacks.erase(id);
        if (it->second.callbacks.empty() && !it->second.isDirectory) {
            // If no callbacks left, remove the file from monitoring
#ifdef HAS_INOTIFY
            if (it->second.inotify_watch_fd >= 0) {
                inotify_rm_watch(inotify_fd_, it->second.inotify_watch_fd);
                fileMapping_.erase(it->second.inotify_watch_fd);
            }
#elif defined(PLATFORM_OSX)
            if (it->second.watchFd >= 0) {
                close(it->second.watchFd);
            }
#endif
            files_.erase(it);
        }
    }
    return *this;
}

// Copy the matching callbacks out and invoke them with mutex_ released.
// Callbacks do arbitrary heavyweight work (reloading channel outputs, plugin
// teardown); if one crashes, the process exit path runs ~Plugin -> RemoveFile
// on this same thread, and holding mutex_ here turns that crash into a
// self-deadlocked zombie instead of a clean crash-exit.
// `id` empty means "every callback on this file".
void FileMonitor::fireCallbacks(const std::string& id, const std::string& file) {
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = files_.find(file);
        if (it != files_.end()) {
            if (id.empty()) {
                for (const auto& callback : it->second.callbacks) {
                    callbacks.push_back(callback.second);
                }
            } else {
                auto cit = it->second.callbacks.find(id);
                if (cit != it->second.callbacks.end()) {
                    callbacks.push_back(cit->second);
                }
            }
        }
    }
    if (!callbacks.empty()) {
        std::lock_guard<std::mutex> cbLock(callbackMutex_);
        for (auto& callback : callbacks) {
            callback();
        }
    }
}

FileMonitor& FileMonitor::TriggerFileChanged(const std::string& file) {
    fireCallbacks("", file);
    return *this;
}

FileMonitor& FileMonitor::TriggerFileChanged(const std::string& id, const std::string& file) {
    // An empty id would mean "all" to fireCallbacks(); AddFile() allows one, so
    // keep the two overloads from silently converging on different behaviour.
    if (id.empty()) {
        return *this;
    }
    fireCallbacks(id, file);
    return *this;
}

void FileMonitor::fileChangedEvent() {
#ifdef HAS_INOTIFY
    char buffer[16384];
    size_t buffer_i;
    struct inotify_event* pevent;
    ssize_t r;
    size_t event_size;

    memset(buffer, 0, sizeof(buffer));
    r = read(inotify_fd_, buffer, sizeof(buffer));
    if (r <= 0) {
        return;
    }
    buffer_i = 0;
    while (buffer_i < r) {
        /* Parse events and queue them. */
        pevent = (struct inotify_event*)&buffer[buffer_i];
        event_size = offsetof(struct inotify_event, name) + pevent->len;
        buffer_i += event_size;

        // Callbacks are collected under the lock but invoked after it is
        // released -- see TriggerFileChanged for why holding mutex_ across a
        // callback is not survivable.
        std::vector<std::function<void()>> pendingCallbacks;
        std::unique_lock<std::mutex> lock(mutex_);
        std::string path = fileMapping_[pevent->wd];

        // printf("%d) %s: (%s)    id: %d   mask: %X\n", buffer_i, path.c_str(), pevent->name, pevent->wd, pevent->mask);

        if (pevent->mask & IN_IGNORED) {
            // The kernel auto-removed this watch -- e.g. the file was deleted, or
            // it was replaced via an atomic rename (write-temp-then-rename), which
            // unlinks the old inode. Drop our stale wd mapping and clear the
            // file's watch descriptor so a subsequent IN_CREATE/IN_MOVED_TO for
            // the same name re-arms an inode watch on the new file.
            auto mit = fileMapping_.find(pevent->wd);
            if (mit != fileMapping_.end()) {
                auto fit = files_.find(mit->second);
                if (fit != files_.end() && fit->second.inotify_watch_fd == pevent->wd) {
                    fit->second.inotify_watch_fd = -1;
                }
                fileMapping_.erase(mit);
            }
            continue;
        } else if (pevent->mask & (IN_CREATE | IN_MOVED_TO)) {
            // A watched file appeared: either created in place (IN_CREATE) or
            // atomically renamed into place (IN_MOVED_TO). For a rename over an
            // existing file the previous inode watch is gone (its IN_IGNORED is
            // handled above or still queued), so re-arm an IN_CLOSE_WRITE watch on the
            // current inode before notifying.
            path += pevent->name;
            auto it = files_.find(path);
            if (it != files_.end()) {
                bool notify = false;
                if (pevent->mask & IN_MOVED_TO) {
                    // New inode in place: drop any stale watch on the replaced
                    // inode (the kernel auto-removes it) and always notify.
                    if (it->second.inotify_watch_fd >= 0) {
                        fileMapping_.erase(it->second.inotify_watch_fd);
                        it->second.inotify_watch_fd = -1;
                    }
                    notify = true;
                }
                if (it->second.inotify_watch_fd < 0) {
                    int wd = inotify_add_watch(inotify_fd_, path.c_str(), IN_CLOSE_WRITE);
                    if (wd >= 0) {
                        it->second.inotify_watch_fd = wd;
                        fileMapping_[wd] = path;
                    }
                    notify = true;
                }
                if (notify) {
                    for (const auto& callback : it->second.callbacks) {
                        pendingCallbacks.push_back(callback.second);
                    }
                }
            }
        } else if (pevent->mask & IN_DELETE) {
            path += pevent->name;
            auto it = files_.find(path);
            if (it != files_.end()) {
                if (it->second.inotify_watch_fd >= 0) {
                    inotify_rm_watch(inotify_fd_, it->second.inotify_watch_fd);
                    fileMapping_.erase(it->second.inotify_watch_fd);
                    it->second.inotify_watch_fd = -1; // Reset watch descriptor
                }
                // Notify whether or not the file's own watch is still here:
                // the unlink frees the inode first, so that watch's IN_IGNORED
                // is usually queued ahead of this and has already cleared it.
                // Gating on it meant a deleted file was never reported.
                for (const auto& callback : it->second.callbacks) {
                    pendingCallbacks.push_back(callback.second);
                }
            }
        } else if (pevent->mask & IN_CLOSE_WRITE) {
            auto it = files_.find(path);
            if (it != files_.end()) {
                for (const auto& callback : it->second.callbacks) {
                    pendingCallbacks.push_back(callback.second);
                }
            }
        }
        lock.unlock();
        if (!pendingCallbacks.empty()) {
            std::lock_guard<std::mutex> cbLock(callbackMutex_);
            for (auto& callback : pendingCallbacks) {
                callback();
            }
        }
        if (buffer_i >= r) {
            r = read(inotify_fd_, buffer, sizeof(buffer));
            if (r <= 0) {
                break; // No more events to process
            }
            buffer_i = 0;
        }
    }
#else
    std::vector<std::function<void()>> pendingCallbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& fileEntry : files_) {
            const std::string& file = fileEntry.first;
            FileMonitorInfo& fileInfo = fileEntry.second;
            bool changed = fileInfo.checkForChanges(file);
            if (changed) {
                WatchFile(file, fileInfo);
                // Again, for a write between the look and the watch.
                fileInfo.checkForChanges(file);
            }
            if (changed) {
                for (const auto& callback : fileInfo.callbacks) {
                    pendingCallbacks.push_back(callback.second);
                }
            }
        }
        // A folder that can be watched by now no longer needs the polling.
        for (auto it = s_unwatched.begin(); it != s_unwatched.end();) {
            if (WatchFolder(*it)) {
                s_folders.insert(*it);
                it = s_unwatched.erase(it);
            } else {
                ++it;
            }
        }
        if (s_unwatched.empty() == s_polling) {
            s_polling = !s_polling;
            if (s_polling) {
                Timers::INSTANCE.addPeriodicTimer(POLL_TIMER, POLL_MS, [this]() { this->fileChangedEvent(); });
            } else {
                Timers::INSTANCE.stopPeriodicTimer(POLL_TIMER);
            }
        }
    }
    if (!pendingCallbacks.empty()) {
        std::lock_guard<std::mutex> cbLock(callbackMutex_);
        for (auto& callback : pendingCallbacks) {
            callback();
        }
    }
#endif
}