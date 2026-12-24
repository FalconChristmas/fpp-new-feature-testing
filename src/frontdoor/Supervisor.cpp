/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "Supervisor.h"

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#if defined(__APPLE__)
#include <libproc.h>
#endif
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <climits>
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

namespace frontdoor {

namespace {

using Clock = std::chrono::steady_clock;

// fppd is crash-looping when this many runs in a row each died within
// STABLE_RUN of starting.  (Its systemd unit gives up after 5 starts in 200 s;
// counting runs rather than a window also catches an fppd that takes long to
// start and die, as on a slow board.)
constexpr int LOOP_CRASHES = 5;
constexpr auto STABLE_RUN = std::chrono::seconds(60);
constexpr int MAX_PAUSE_SECONDS = 30;
// How long a stop waits for fppd to finish before it is killed.
constexpr auto STOP_WAIT = std::chrono::seconds(20);
// How long all the scripts run before fppd starts, or before and after it
// stops, have between them.
constexpr int START_HOOK_SECONDS = 60;
constexpr int STOP_HOOK_SECONDS = 5;
constexpr long long LOG_ROTATE_SIZE = 10 * 1024 * 1024;
constexpr int LOGS_KEPT = 4;
constexpr auto LOG_CHECK = std::chrono::seconds(60);

struct State {
    SupervisorConfig config;
    bool active = false;
    bool quit = false;
    bool wanted = true;  // fppd should be running
    bool gaveUp = false; // it kept crashing in safe mode
    bool safeMode = false;
    int safeCrashes = 0;
    int restarts = 0;
    int crashes = 0; // runs in a row that died soon after starting
    Clock::time_point nextStart{};
    pid_t pid = 0;
    // Bumped each time a process ends, so a stop can wait for its own.
    unsigned long ended = 0;
    std::thread thread;
    std::thread logThread;
};

std::mutex lock;
std::condition_variable changed;
State state;
// The UI's Start, Stop and Restart, one at a time: a stop lets go of lock
// while the scripts run.  Always taken before lock.
std::mutex control;
// Set as fppd is to stop: scripts still running for its start are ended.
std::atomic<bool> abandonStart{ false };

void say(const std::string& message) {
    fprintf(stderr, "fpp-frontdoor: %s\n", message.c_str());
}

// takeOverChildRecords(): where the children are recorded, "" for nowhere.
std::string recordDir;

std::string realPath(const std::string& path) {
    char buf[PATH_MAX];
    return realpath(path.c_str(), buf) ? std::string(buf) : path;
}

// The program a process runs, or "" if it is gone or can't be seen.
std::string programOf(pid_t pid) {
#if defined(PLATFORM_WINDOWS)
    return fpp_program_of(pid);
#elif defined(__APPLE__)
    char buf[PROC_PIDPATHINFO_MAXSIZE];
    int n = proc_pidpath(pid, buf, sizeof(buf));
    return n > 0 ? std::string(buf, n) : std::string();
#else
    char buf[PATH_MAX];
    std::string link = "/proc/" + std::to_string(pid) + "/exe";
    ssize_t n = readlink(link.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) {
        return "";
    }
    std::string p(buf, n);
    // A program rebuilt since it started.
    const std::string deleted = " (deleted)";
    if (p.size() > deleted.size() && p.compare(p.size() - deleted.size(), deleted.size(), deleted) == 0) {
        p.resize(p.size() - deleted.size());
    }
    return p;
#endif
}

void record(pid_t pid, const std::string& program) {
    if (recordDir.empty()) {
        return;
    }
    std::string file = recordDir + "/" + std::to_string(pid);
    if (FILE* f = fopen(file.c_str(), "w")) {
        fputs(program.c_str(), f);
        fclose(f);
    }
}

void forget(pid_t pid) {
    if (!recordDir.empty()) {
        unlink((recordDir + "/" + std::to_string(pid)).c_str());
    }
}

// Waits for a child of ours to end; its exit status.
int reap(pid_t pid) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    forget(pid);
    return st;
}

// Ends a process that is not our child, and its process group: SIGTERM, then
// SIGKILL if it is still there after STOP_WAIT.
void endLeftover(pid_t pid);

pid_t spawn(bool safe) {
    std::vector<std::string> args;
    args.push_back(state.config.program);
    // In the foreground, always: a daemonizing fppd would look like one that
    // exited at once.
    args.push_back("-f");
    for (auto& a : state.config.args) {
        args.push_back(a);
    }
    if (safe) {
        args.push_back("--safe-mode");
    }
    // In its own directory, as the macOS LaunchAgent runs it: there fppd
    // finds libfpp.dylib (a bare install name) through the working
    // directory, and started from anywhere else dyld aborts it.  systemd runs
    // it from /, and on Linux the rpath finds libfpp.so either way.
    std::string dir = realPath(state.config.program);
    size_t slash = dir.find_last_of("/\\");
    dir = slash == std::string::npos ? std::string() : dir.substr(0, slash ? slash : 1);
    return spawnChild(args, dir);
}

} // namespace

// Everything the child needs is built before fork(): after it, in a process
// with other threads, only async-signal-safe calls are allowed.
pid_t spawnChild(const std::vector<std::string>& args, const std::string& dir) {
    std::string program = args.empty() ? std::string() : realPath(args[0]);
    std::vector<char*> argv;
    for (auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
#if defined(PLATFORM_WINDOWS)
    const int ours[3] = { 0, 1, 2 };
    pid_t pid = args.empty() ? -1 : fpp_spawn(argv[0], argv.data(), nullptr, dir.empty() ? nullptr : dir.c_str(), ours);
    if (pid > 0) {
        // As PR_SET_PDEATHSIG below, and it takes what the child started too.
        fpp_end_with_us(pid);
        record(pid, program);
    }
    return pid;
#else
    long maxFd = sysconf(_SC_OPEN_MAX);
    if (maxFd < 0 || maxFd > 65536) {
        maxFd = 65536;
    }
#if defined(__linux__)
    pid_t parent = getpid();
#endif

    pid_t pid = fork();
    if (pid == 0) {
        // Its own process group: a Ctrl-C meant for the front door in a
        // terminal does not reach it; the front door stops it as it exits.
        setpgid(0, 0);
#if defined(__linux__)
        // And it goes with the front door if that is killed outright.
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) {
            _exit(127);
        }
#endif
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        for (int s : { SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGCHLD }) {
            signal(s, SIG_DFL);
        }
        // Not the front door's listening sockets or connections.
        for (long fd = 3; fd < maxFd; ++fd) {
            close((int)fd);
        }
        if (!dir.empty() && chdir(dir.c_str()) != 0) {
            _exit(127);
        }
        execv(argv[0], argv.data());
        _exit(127);
    }
    if (pid > 0) {
        record(pid, program);
    }
    return pid;
#endif
}

int runAndWait(const std::vector<std::string>& args, int timeoutSeconds, const std::atomic<bool>* abandon) {
    pid_t pid = spawnChild(args);
    if (pid < 0) {
        return -1;
    }
    int st = 0;
    for (int waited = 0;; waited += 100) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            break;
        }
        if (r < 0 && errno != EINTR) {
            forget(pid);
            return -1;
        }
        if (waited >= timeoutSeconds * 1000 || (abandon && *abandon)) {
            kill(-pid, SIGKILL);
            reap(pid);
            return -1;
        }
        usleep(100 * 1000);
    }
    forget(pid);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

namespace {

bool exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

// Runs name's scripts in turn: the user's hook first for what comes before
// (preStart, preStop) and last for what comes after, as fppinit does.  Not
// while holding lock.
void runHooks(const std::string& name, bool userFirst, bool plugins, int seconds, const std::atomic<bool>* abandon) {
    const std::string& media = state.config.media;
    if (media.empty()) {
        return;
    }
    auto deadline = Clock::now() + std::chrono::seconds(seconds);
    auto run = [&](const std::string& what, const std::vector<std::string>& script) {
        int left = (int)std::chrono::duration_cast<std::chrono::seconds>(deadline - Clock::now()).count();
        if (abandon && *abandon) {
            return;
        }
        if (left <= 0) {
            say("no time left for " + what);
            return;
        }
        say("running " + what);
        std::vector<std::string> args;
#if !defined(PLATFORM_WINDOWS)
        // As scripts/functions does: it need not be executable.
        args.push_back("/bin/bash");
#endif
        args.insert(args.end(), script.begin(), script.end());
        int rc = runAndWait(args, left, abandon);
        if (rc != 0) {
            say(what + (rc < 0 ? " did not finish" : " exited with status " + std::to_string(rc)));
        }
    };
    const std::string user = media + "/scripts/UserCallbackHook.sh";
    if (userFirst && exists(user)) {
        run("UserCallbackHook.sh " + name, { user, name });
    }
    std::vector<std::string> names;
    if (DIR* d = plugins ? opendir((media + "/plugins").c_str()) : nullptr) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') {
                names.push_back(e->d_name);
            }
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    for (auto& plugin : names) {
        std::string script = media + "/plugins/" + plugin + "/scripts/" + name + ".sh";
        if (exists(script)) {
            run("the plugin " + plugin + "'s " + name + ".sh", { script });
        }
    }
    if (!userFirst && exists(user)) {
        run("UserCallbackHook.sh " + name, { user, name });
    }
}

// Copies a log to <name>.1 and empties it, for a writer that keeps the file
// open and would go on writing to it under its new name.
bool copyAndEmpty(const std::string& from, const std::string& to) {
    std::ifstream in(from, std::ios::binary);
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    out << in.rdbuf();
    out.close();
    in.close();
    return out && std::ofstream(from, std::ios::binary | std::ios::trunc).good();
}

void rotateLogs(const std::string& dir) {
    std::vector<std::string> big;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string name = e->d_name;
            struct stat st;
            // fpp-app.log is the app's own, which sees to it.
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".log") == 0 && name != "fpp-app.log" &&
                stat((dir + "/" + name).c_str(), &st) == 0 && S_ISREG(st.st_mode) && (long long)st.st_size > LOG_ROTATE_SIZE) {
                big.push_back(dir + "/" + name);
            }
        }
        closedir(d);
    }
    for (auto& log : big) {
        for (int i = LOGS_KEPT; i > 1; --i) {
            rename((log + "." + std::to_string(i - 1)).c_str(), (log + "." + std::to_string(i)).c_str());
        }
        const std::string php = "/php-fpm.log";
        bool held = log.size() > php.size() && log.compare(log.size() - php.size(), php.size(), php) == 0;
        if (held ? !copyAndEmpty(log, log + ".1") : rename(log.c_str(), (log + ".1").c_str()) != 0) {
            say("could not rotate " + log + ": " + strerror(errno));
        }
    }
}

void keepLogs() {
    std::unique_lock<std::mutex> l(lock);
    const std::string dir = state.config.media + "/logs";
    while (!state.quit) {
        l.unlock();
        rotateLogs(dir);
        l.lock();
        changed.wait_for(l, LOG_CHECK, [] { return state.quit; });
    }
}

int pauseSeconds(int crashes) {
    int s = 1;
    for (int i = 1; i < crashes && s < MAX_PAUSE_SECONDS; ++i) {
        s *= 2;
    }
    return s < MAX_PAUSE_SECONDS ? s : MAX_PAUSE_SECONDS;
}

// Decides what comes after a process that ended.  Holds the lock.
void ended(int st, Clock::time_point started) {
    auto now = Clock::now();
    ++state.ended;
    state.pid = 0;
    bool crashed = !(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (WIFEXITED(st)) {
        say("fppd exited with status " + std::to_string(WEXITSTATUS(st)));
    } else if (WIFSIGNALED(st)) {
        say("fppd was ended by signal " + std::to_string(WTERMSIG(st)));
    }
    if (!state.wanted || state.quit) {
        return;
    }
    if (!crashed) {
        // It was asked to quit (fpp -q, or the 'q' command): stay stopped
        // until the UI starts it again.
        state.wanted = false;
        return;
    }
    ++state.restarts;
    if (now - started >= STABLE_RUN) {
        // Not a crash loop: start over, plugins included.
        state.crashes = 0;
        state.safeMode = false;
        state.safeCrashes = 0;
    }
    ++state.crashes;
    if (state.safeMode) {
        if (++state.safeCrashes >= LOOP_CRASHES) {
            say("fppd keeps crashing in safe mode too: leaving it stopped until it is started from the UI");
            state.gaveUp = true;
            state.wanted = false;
            return;
        }
        state.nextStart = now + std::chrono::seconds(pauseSeconds(state.safeCrashes));
        return;
    }
    if (state.crashes >= LOOP_CRASHES) {
        say("fppd keeps crashing: starting it in safe mode, without plugins");
        state.safeMode = true;
        state.safeCrashes = 0;
        state.nextStart = now;
        return;
    }
    state.nextStart = now + std::chrono::seconds(pauseSeconds(state.crashes));
}

void run() {
    std::unique_lock<std::mutex> l(lock);
    while (!state.quit) {
        if (!state.wanted || state.pid != 0) {
            changed.wait(l);
            continue;
        }
        if (Clock::now() < state.nextStart) {
            changed.wait_until(l, state.nextStart);
            continue;
        }
        bool safe = state.safeMode;
        abandonStart = false;
        l.unlock();
        runHooks("preStart", true, !safe, START_HOOK_SECONDS, &abandonStart);
        l.lock();
        if (state.quit || !state.wanted || state.safeMode != safe || abandonStart) {
            continue; // stopped, or told to start over, meanwhile
        }
        pid_t pid = spawn(safe);
        if (pid < 0) {
            say(std::string("could not start fppd: ") + strerror(errno));
            state.nextStart = Clock::now() + std::chrono::seconds(MAX_PAUSE_SECONDS);
            continue;
        }
        state.pid = pid;
        say(std::string(safe ? "started fppd in safe mode" : "started fppd") + " (pid " + std::to_string(pid) + ")");
        auto started = Clock::now();
        changed.notify_all();
        l.unlock();
        std::thread after([safe] { runHooks("postStart", false, !safe, START_HOOK_SECONDS, &abandonStart); });
        int st = reap(pid);
        abandonStart = true;
        after.join();
        l.lock();
        ended(st, started);
        changed.notify_all();
    }
}

// Ends the running fppd and waits for it.  Holds the lock (through l), but
// not while the scripts run; its callers hold control.
void stopLocked(std::unique_lock<std::mutex>& l) {
    state.wanted = false;
    abandonStart = true;
    if (state.pid == 0) {
        return;
    }
    pid_t pid = state.pid;
    unsigned long was = state.ended;
    const bool plugins = !state.safeMode;
    l.unlock();
    runHooks("preStop", true, plugins, STOP_HOOK_SECONDS, nullptr);
    l.lock();
    if (state.ended != was) {
        return; // it ended by itself meanwhile
    }
    // SIGCONT too: a stopped (SIGSTOP) fppd cannot act on SIGTERM.
    kill(pid, SIGCONT);
    kill(pid, SIGTERM);
    if (!changed.wait_for(l, STOP_WAIT, [&] { return state.ended != was; })) {
        say("fppd did not stop within " + std::to_string(std::chrono::seconds(STOP_WAIT).count()) + " seconds: killing it");
        kill(pid, SIGKILL);
        changed.wait(l, [&] { return state.ended != was; });
    }
    l.unlock();
    runHooks("postStop", false, plugins, STOP_HOOK_SECONDS, nullptr);
    l.lock();
}

void startLocked() {
    state.wanted = true;
    state.gaveUp = false;
    state.safeMode = false;
    state.safeCrashes = 0;
    state.crashes = 0;
    state.nextStart = Clock::now();
    changed.notify_all();
}

} // namespace

void startSupervisor(const SupervisorConfig& config) {
    std::lock_guard<std::mutex> l(lock);
    state.config = config;
    state.active = true;
    if (!config.media.empty()) {
        // For the scripts, which fppinit's unit gives them too.
        std::string src = realPath(config.program);
        src = src.substr(0, src.find_last_of("/\\"));
        setenv("SRCDIR", src.c_str(), 1);
        setenv("FPPDIR", src.substr(0, src.find_last_of("/\\")).c_str(), 1);
        setenv("MEDIADIR", config.media.c_str(), 1);
        state.logThread = std::thread(keepLogs);
    }
    state.thread = std::thread(run);
}

bool supervising() {
    std::lock_guard<std::mutex> l(lock);
    return state.active;
}

namespace {
struct Helper {
    std::string name;
    std::vector<std::string> args;
    pid_t pid = 0;
    std::thread thread;
};
std::vector<std::unique_ptr<Helper>> helpers;
bool helpersQuit = false;

void runHelper(Helper* h) {
    std::unique_lock<std::mutex> l(lock);
    int pause = 1;
    while (!helpersQuit) {
        pid_t pid = spawnChild(h->args);
        if (pid < 0) {
            say("could not start " + h->name + ": " + strerror(errno));
        } else {
            h->pid = pid;
            say("started " + h->name + " (pid " + std::to_string(pid) + ")");
            auto started = Clock::now();
            l.unlock();
            int st = reap(pid);
            l.lock();
            h->pid = 0;
            changed.notify_all();
            if (helpersQuit) {
                break;
            }
            say(h->name + (WIFSIGNALED(st) ? " was ended by signal " + std::to_string(WTERMSIG(st)) : " exited with status " + std::to_string(WEXITSTATUS(st))));
            if (Clock::now() - started >= STABLE_RUN) {
                pause = 1;
            }
        }
        changed.wait_for(l, std::chrono::seconds(pause), [] { return helpersQuit; });
        pause = std::min(pause * 2, MAX_PAUSE_SECONDS);
    }
}
} // namespace

void startHelper(const std::string& name, const std::vector<std::string>& args) {
    std::lock_guard<std::mutex> l(lock);
    auto h = std::make_unique<Helper>();
    h->name = name;
    h->args = args;
    Helper* raw = h.get();
    helpers.push_back(std::move(h));
    raw->thread = std::thread(runHelper, raw);
}

void stopSupervisor() {
    std::lock_guard<std::mutex> c(control);
    std::unique_lock<std::mutex> l(lock);
    if (state.active) {
        stopLocked(l);
        state.quit = true;
        changed.notify_all();
        l.unlock();
        state.thread.join();
        if (state.logThread.joinable()) {
            state.logThread.join();
        }
        l.lock();
    }
    helpersQuit = true;
    changed.notify_all();
    for (auto& h : helpers) {
        if (h->pid != 0) {
            kill(h->pid, SIGTERM);
        }
    }
    auto deadline = Clock::now() + STOP_WAIT;
    for (auto& h : helpers) {
        if (!changed.wait_until(l, deadline, [&] { return h->pid == 0; })) {
            say(h->name + " did not stop: killing it");
            kill(h->pid, SIGKILL);
            changed.wait(l, [&] { return h->pid == 0; });
        }
    }
    l.unlock();
    for (auto& h : helpers) {
        h->thread.join();
    }
}

bool fppdStart() {
    std::lock_guard<std::mutex> c(control);
    std::lock_guard<std::mutex> l(lock);
    if (state.pid != 0) {
        return false;
    }
    startLocked();
    return true;
}

void fppdStop() {
    std::lock_guard<std::mutex> c(control);
    std::unique_lock<std::mutex> l(lock);
    stopLocked(l);
    state.nextStart = Clock::now();
}

void fppdRestart() {
    std::lock_guard<std::mutex> c(control);
    std::unique_lock<std::mutex> l(lock);
    stopLocked(l);
    startLocked();
}

namespace {
bool alive(pid_t pid) {
    return kill(pid, 0) == 0 || errno == EPERM;
}

void endLeftover(pid_t pid) {
    kill(-pid, SIGCONT);
    kill(-pid, SIGTERM);
    kill(pid, SIGCONT);
    kill(pid, SIGTERM);
    auto deadline = Clock::now() + STOP_WAIT;
    while (alive(pid) && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (alive(pid)) {
        say("pid " + std::to_string(pid) + " did not stop: killing it");
    }
    // The rest of its group too, whether or not it went quietly.
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
}
} // namespace

void takeOverChildRecords(const std::string& dir) {
    if (DIR* d = opendir(dir.c_str())) {
        std::vector<std::pair<pid_t, std::string>> found;
        while (dirent* e = readdir(d)) {
            char* end = nullptr;
            long pid = strtol(e->d_name, &end, 10);
            if (e->d_name[0] == '\0' || *end != '\0' || pid <= 1) {
                continue;
            }
            std::string file = dir + "/" + e->d_name;
            std::string program;
            if (FILE* f = fopen(file.c_str(), "r")) {
                char buf[PATH_MAX];
                size_t n = fread(buf, 1, sizeof(buf), f);
                program.assign(buf, n);
                fclose(f);
            }
            found.emplace_back((pid_t)pid, program);
            unlink(file.c_str());
        }
        closedir(d);
        for (auto& [pid, program] : found) {
            // Only the program we started: the pid may be another's by now.
            std::string now = programOf(pid);
            if (program.empty() || now.empty() || realPath(now) != program) {
                continue;
            }
            say("ending " + program + " (pid " + std::to_string(pid) + "), left running by an earlier front door");
            endLeftover(pid);
        }
    } else {
        mkdir(dir.c_str(), 0700);
    }
    std::lock_guard<std::mutex> l(lock);
    recordDir = dir;
}

std::string supervisorState() {
    std::lock_guard<std::mutex> l(lock);
    if (state.pid != 0) {
        return state.safeMode ? "running (safe mode)" : "running";
    }
    if (state.gaveUp) {
        return "stopped: it kept crashing";
    }
    return state.wanted ? "restarting" : "stopped";
}

int fppdRestarts() {
    std::lock_guard<std::mutex> l(lock);
    return state.restarts;
}

} // namespace frontdoor
