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

#include "Desktop.h"
#include "Supervisor.h"
#include "../SysSocket.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

namespace frontdoor {

namespace {

bool isDir(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Whether a listener could take addr:port now: bound and listened on, then
// closed, as trantor's Acceptor will (SO_REUSEADDR; [::] IPv6-only).  A
// machine with no IPv6 has nothing on [::] to clash with.
bool canListen(const std::string& addr, int port) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_flags = AI_NUMERICHOST | AI_PASSIVE;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo(addr.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        return false;
    }
    int fd = OpenSocket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) {
        bool noIPv6 = res->ai_family == AF_INET6 && errno == EAFNOSUPPORT;
        freeaddrinfo(res);
        return noIPv6;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (res->ai_family == AF_INET6) {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    }
    bool ok = bind(fd, res->ai_addr, res->ai_addrlen) == 0 && listen(fd, 1) == 0;
    close(fd);
    freeaddrinfo(res);
    return ok;
}

bool portIsFree(const DesktopOptions& options, int port) {
    return canListen(options.listen, port) && (!options.alsoIPv6 || canListen("::", port));
}

std::string trim(std::string s) {
    s.erase(0, s.find_first_not_of(" \t\r"));
    s.erase(s.find_last_not_of(" \t\r") + 1);
    return s;
}

// Sets key in FPP's settings file, keeping every other line: written beside
// it and renamed over it, so a reader sees the old file or the new one.
bool writeSettingToFile(const std::string& file, const std::string& key, const std::string& value) {
    std::vector<std::string> lines;
    {
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            lines.push_back(line);
        }
    }
    std::string mine = key + " = \"" + value + "\"";
    bool replaced = false;
    for (auto& line : lines) {
        size_t eq = line.find('=');
        if (eq != std::string::npos && trim(line.substr(0, eq)) == key) {
            line = mine;
            replaced = true;
        }
    }
    if (!replaced) {
        lines.push_back(mine);
    }
    std::string tmp = file + ".frontdoor-tmp";
    {
        std::ofstream out(tmp);
        for (auto& line : lines) {
            out << line << "\n";
        }
        if (!out) {
            unlink(tmp.c_str());
            return false;
        }
    }
    return rename(tmp.c_str(), file.c_str()) == 0;
}

bool isExecutable(const std::string& p) {
    return access(p.c_str(), X_OK) == 0 && !isDir(p);
}

bool makeDirs(const std::string& path) {
    std::string at;
    size_t i = 0;
    while (i <= path.size()) {
        size_t slash = path.find('/', i + 1);
        at = path.substr(0, slash);
        if (!at.empty() && !isDir(at) && mkdir(at.c_str(), 0755) != 0 && errno != EEXIST) {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        i = slash;
    }
    return isDir(path);
}

std::string dirName(const std::string& p) {
    size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? "." : slash == 0 ? "/" : p.substr(0, slash);
}

std::string ownPath(const std::string& argv0) {
    char buf[PATH_MAX];
#if defined(__APPLE__)
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) {
        char real[PATH_MAX];
        if (realpath(buf, real)) {
            return real;
        }
    }
#else
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        return buf;
    }
#endif
    char real[PATH_MAX];
    return realpath(argv0.c_str(), real) ? real : argv0;
}

std::string findPhpFpm() {
    std::vector<std::string> dirs;
    if (const char* path = getenv("PATH")) {
        std::string p = path;
        size_t at = 0;
        while (at <= p.size()) {
            size_t colon = p.find(':', at);
            dirs.push_back(p.substr(at, colon == std::string::npos ? std::string::npos : colon - at));
            if (colon == std::string::npos) {
                break;
            }
            at = colon + 1;
        }
    }
    for (const char* d : { "/opt/homebrew/sbin", "/usr/local/sbin", "/usr/sbin" }) {
        dirs.push_back(d);
    }
    for (auto& d : dirs) {
        for (const char* name : { "php-fpm", "php-fpm8.4", "php-fpm8.3" }) {
            std::string p = d + "/" + name;
            if (!d.empty() && isExecutable(p)) {
                return p;
            }
        }
    }
    return "";
}

// A value for php-fpm's ini-style config: quoted, as paths may hold spaces.
std::string quoted(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
        }
        o += c;
    }
    return o + "\"";
}

} // namespace

std::string settingFromFile(const std::string& file, const std::string& key) {
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos || trim(line.substr(0, eq)) != key) {
            continue;
        }
        std::string v = trim(line.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
            v = v.substr(1, v.size() - 2);
        }
        return v;
    }
    return "";
}

int httpPortSetting(const std::string& media) {
    std::string v = settingFromFile(media + "/settings", "HTTPPort");
    if (v.empty() || v.find_first_not_of("0123456789") != std::string::npos || v.size() > 5) {
        return 80;
    }
    int port = std::atoi(v.c_str());
    return port > 0 && port <= 65535 ? port : 80;
}

std::string defaultMediaDir() {
    const char* home = getenv("HOME");
    std::string h = home ? home : "";
#if defined(__APPLE__)
    return h + "/Library/Application Support/FPP";
#else
    const char* xdg = getenv("XDG_DATA_HOME");
    return (xdg && xdg[0] == '/') ? std::string(xdg) + "/fpp" : h + "/.local/share/fpp";
#endif
}

bool setUpDesktop(const DesktopOptions& options, DesktopSetup& setup, std::string& error) {
    // FPP's own files: the front door is <tree>/src/fpp-frontdoor.
    setup.tree = options.tree.empty() ? dirName(dirName(ownPath(options.argv0))) : options.tree;
    setup.www = setup.tree + "/www";
    if (!isDir(setup.www)) {
        error = "FPP's web pages are not at " + setup.www;
        return false;
    }
    setup.fppd = setup.tree + "/src/fppd";
#ifdef PLATFORM_WINDOWS
    setup.fppd += ".exe";
#endif

    setup.media = options.media.empty() ? defaultMediaDir() : options.media;
    while (setup.media.size() > 1 && setup.media.back() == '/') {
        setup.media.pop_back();
    }
#ifdef PLATFORM_WINDOWS
    bool absolute = setup.media.size() > 2 && setup.media[1] == ':' && (setup.media[2] == '/' || setup.media[2] == '\\');
#else
    bool absolute = !setup.media.empty() && setup.media[0] == '/';
#endif
    if (!absolute) {
        error = "the media folder must be an absolute path: " + setup.media;
        return false;
    }
    // The folders FPP_Install_Mac.sh makes.
    for (const char* sub : { "", "/backups", "/cache", "/config", "/effects", "/images", "/logs", "/music", "/playlists",
                             "/plugindata", "/plugins", "/scripts", "/sequences", "/tmp", "/upload", "/videos",
                             "/virtualdisplay_assets" }) {
        if (!makeDirs(setup.media + sub)) {
            error = "could not make " + setup.media + sub + ": " + strerror(errno);
            return false;
        }
    }

    // One FPP per media folder: fppd's ports and files are not shareable.
    // Held for the life of the process (children do not inherit it).
    std::string lockFile = setup.media + "/tmp/fpp-frontdoor.lock";
    int lockFd = open(lockFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lockFd < 0 || flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
        error = errno == EWOULDBLOCK ? "FPP is already running for " + setup.media : "could not lock " + lockFile + ": " + strerror(errno);
        return false;
    }

    // A front door for this folder that was killed may have left its fppd
    // and php-fpm running.  Before anything of ours is started.
    std::string run = setup.media + "/tmp/frontdoor";
    if (!makeDirs(run)) {
        error = "could not make " + run + ": " + strerror(errno);
        return false;
    }
    takeOverChildRecords(run + "/children");

    // The port, before php-fpm and fppd start: both read HTTPPort to reach
    // FPP's own API, and other players learn it from fppd's pings.  The one
    // asked for, or the one this folder used last time while it is free (a
    // player that moved off 80 keeps its new port, so links to it keep
    // working); else 80, else 8080 and up.  A Mac whose own Apache has 80,
    // or Linux without CAP_NET_BIND_SERVICE, lands on 8080.
    std::string settingsFile = setup.media + "/settings";
    int savedPort = httpPortSetting(setup.media);
    if (options.port > 0) {
        if (!portIsFree(options, options.port)) {
            error = "port " + std::to_string(options.port) + " is in use or not allowed";
            return false;
        }
        setup.port = options.port;
    } else {
        std::vector<int> tries = { savedPort };
        if (savedPort != 80) {
            tries.push_back(80);
        }
        for (int p = 8080; p < 8100; ++p) {
            if (p != savedPort) {
                tries.push_back(p);
            }
        }
        setup.port = 0;
        for (int p : tries) {
            if (portIsFree(options, p)) {
                setup.port = p;
                break;
            }
        }
        if (!setup.port) {
            error = "no free port for the web UI (tried " + std::to_string(savedPort) + ", 80 and 8080-8099)";
            return false;
        }
        if (setup.port != savedPort) {
            setup.portNote = "port " + std::to_string(savedPort) + " is in use or not allowed";
        }
    }
    if (setup.port != savedPort) {
        if (!writeSettingToFile(settingsFile, "HTTPPort", std::to_string(setup.port))) {
            error = "could not write HTTPPort to " + settingsFile + ": " + strerror(errno);
            return false;
        }
    }

    // What PHP, fppd and every script they run inherit.  FPP_DESKTOP is how
    // scripts/common knows to keep the refusing sudo first on the PATH.
    setenv("FPP_MEDIA_DIR", setup.media.c_str(), 1);
    setenv("FPP_DESKTOP", "1", 1);
    std::string path = setup.tree + "/scripts/desktop-bin";
    if (const char* p = getenv("PATH")) {
        path += std::string(":") + p;
    }
    setenv("PATH", path.c_str(), 1);

    // The Content-Security-Policy.  The appliance generates it into FPP's own
    // etc/ at each boot (ManageApacheContentPolicy.sh, from FPPINIT); FPP's
    // files may not be writable here, so it goes in the media folder, named in
    // FPP_CSP_FILE for this run and for the PHP that regenerates it later (a
    // cape's vendor hosts, the override file).  The front door reads the file
    // again whenever it changes.
    setup.cspFile = run + "/apache2.csp";
    setenv("FPP_CSP_FILE", setup.cspFile.c_str(), 1);
    std::string generator = setup.tree + "/scripts/ManageApacheContentPolicy.sh";
    int rc = runAndWait({ generator, "regenerate-norestart" }, 30);
    if (rc != 0) {
        // No jq (macOS before 15 ships none), most likely.  Pages are still
        // served, without a policy, as they were before it was generated.
        fprintf(stderr, "fpp-frontdoor: desktop: the Content-Security-Policy was not generated (%s exited %d)\n",
                generator.c_str(), rc);
    }

    // php-fpm, with a pool of the front door's own.
    std::string phpFpm = options.phpFpm.empty() ? findPhpFpm() : options.phpFpm;
    if (phpFpm.empty() || !isExecutable(phpFpm)) {
        error = "php-fpm was not found (give it with --php-fpm)";
        return false;
    }
    setup.phpSocket = run + "/php-fpm.sock";
    // A Unix socket's path has a limit (104 bytes on macOS).
    if (setup.phpSocket.size() > 100) {
        const char* tmp = getenv("TMPDIR");
        setup.phpSocket = std::string(tmp && tmp[0] == '/' ? tmp : "/tmp") + "/fpp-php-fpm-" + std::to_string(getuid()) + ".sock";
    }
    unlink(setup.phpSocket.c_str());
    std::string conf = run + "/php-fpm.conf";
    {
        std::ofstream f(conf);
        // The php.ini overrides FPP_Install_Mac.sh writes, for this pool only.
        f << "; Written by fpp-frontdoor --desktop at each start.\n"
          << "[global]\n"
          << "error_log = " << quoted(setup.media + "/logs/php-fpm.log") << "\n"
          << "daemonize = no\n"
          << "[fpp]\n"
          << "listen = " << quoted(setup.phpSocket) << "\n"
          << "listen.mode = 0600\n"
          << "pm = ondemand\n"
          << "pm.max_children = 16\n"
          << "pm.process_idle_timeout = 60s\n"
          << "clear_env = no\n"
          << "catch_workers_output = yes\n"
          << "php_value[max_execution_time] = 1000\n"
          << "php_value[max_input_time] = 900\n"
          << "php_value[max_input_vars] = 5000\n"
          << "php_value[post_max_size] = 4G\n"
          << "php_value[upload_max_filesize] = 4G\n"
          << "php_value[upload_tmp_dir] = " << quoted(setup.media + "/upload") << "\n"
          << "php_value[default_socket_timeout] = 900\n"
          << "php_value[short_open_tag] = On\n"
          << "php_value[output_buffering] = 1024\n"
          // As the appliance's php.ini-production has them.  A development
          // php.ini (Homebrew's) prints warnings into the page, where one
          // inside a <script> stops the page's JavaScript.
          << "php_admin_flag[display_errors] = off\n"
          << "php_admin_flag[display_startup_errors] = off\n"
          << "php_admin_flag[log_errors] = on\n";
        if (!f) {
            error = "could not write " + conf;
            return false;
        }
    }
    startHelper("php-fpm", { phpFpm, "-F", "-y", conf });
    return true;
}

void openBrowser(const std::string& url) {
    std::thread([url]() {
#if defined(__APPLE__)
        pid_t pid = spawnChild({ "/usr/bin/open", url });
#else
        pid_t pid = spawnChild({ "/usr/bin/xdg-open", url });
#endif
        if (pid > 0) {
            int st;
            waitpid(pid, &st, 0);
        }
    }).detach();
}

} // namespace frontdoor
