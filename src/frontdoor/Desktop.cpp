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

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>
#ifdef PLATFORM_WINDOWS
#include <chrono>
#include <random>
#endif

namespace frontdoor {

namespace {

bool isDir(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// The computer's time zone by its IANA name ("America/New_York"), for PHP, which
// has no way to ask.  Empty if it can't be told.
std::string systemTimeZone() {
#ifdef PLATFORM_WINDOWS
    try {
        return std::string(std::chrono::current_zone()->name());
    } catch (const std::exception&) {
        return "";
    }
#else
    char target[PATH_MAX];
    ssize_t n = readlink("/etc/localtime", target, sizeof(target) - 1);
    std::string path(target, n > 0 ? n : 0);
    size_t at = path.find("zoneinfo/");
    return at == std::string::npos ? "" : path.substr(at + 9);
#endif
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
#ifdef PLATFORM_WINDOWS
    // SO_REUSEADDR there would share a port that another program listens on.
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &one, sizeof(one));
#else
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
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
#ifdef PLATFORM_WINDOWS
    std::string own = fpp_program_of(getpid());
    if (!own.empty()) {
        return own;
    }
#else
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
#endif
    char real[PATH_MAX];
    return realpath(argv0.c_str(), real) ? real : argv0;
}

#ifdef PLATFORM_WINDOWS
constexpr char PATH_SEPARATOR = ';';
#else
constexpr char PATH_SEPARATOR = ':';
#endif

// php-fpm, or on Windows, which has none, php-cgi.
std::string findPhp(const std::string& tree) {
    std::vector<std::string> dirs;
#ifdef PLATFORM_WINDOWS
    dirs = { tree + "/php", dirName(tree) + "/php" };
#endif
    if (const char* path = getenv("PATH")) {
        std::string p = path;
        size_t at = 0;
        while (at <= p.size()) {
            size_t colon = p.find(PATH_SEPARATOR, at);
            dirs.push_back(p.substr(at, colon == std::string::npos ? std::string::npos : colon - at));
            if (colon == std::string::npos) {
                break;
            }
            at = colon + 1;
        }
    }
#ifdef PLATFORM_WINDOWS
    for (auto& d : dirs) {
        std::string p = d + "/php-cgi.exe";
        std::replace(p.begin(), p.end(), '\\', '/');
        if (!d.empty() && isExecutable(p)) {
            return p;
        }
    }
#else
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
#endif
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

#ifdef PLATFORM_WINDOWS
// php-cgi has no Unix socket, so it listens on 127.0.0.1, where any program on
// the computer could ask it to run a PHP file.  Every script starts with a file
// of ours that ends those that come without this run's key.
std::string randomKey() {
    std::random_device rd; // the system's cryptographic generator
    std::string key;
    char hex[9];
    for (int i = 0; i < 8; i++) {
        snprintf(hex, sizeof(hex), "%08x", (unsigned)rd());
        key += hex;
    }
    return key;
}

int freeLoopbackPort() {
    int fd = OpenSocket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return 0;
    }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(a);
    int port = bind(fd, (sockaddr*)&a, sizeof(a)) == 0 && getsockname(fd, (sockaddr*)&a, &len) == 0 ? ntohs(a.sin_port) : 0;
    close(fd);
    return port;
}

// A PHP string holding s.
std::string phpString(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'' || c == '\\') {
            o += '\\';
        }
        o += c;
    }
    return o + "'";
}

bool startPhpCgi(const std::string& php, const std::string& run, DesktopSetup& setup, std::string& error) {
    int port = freeLoopbackPort();
    if (!port) {
        error = "no free port for PHP";
        return false;
    }
    setup.phpKey = randomKey();
    std::string prepend = run + "/prepend.php";
    {
        std::ofstream f(prepend);
        f << "<?php // Written by fpp-frontdoor --desktop at each start.\n"
          << "if (PHP_SAPI === 'cgi-fcgi') {\n"
          << "    if (!hash_equals(" << phpString(setup.phpKey) << ", (string) ($_SERVER['FPP_FRONTDOOR_KEY'] ?? ''))) {\n"
          << "        http_response_code(403);\n"
          << "        exit;\n"
          << "    }\n"
          << "    unset($_SERVER['FPP_FRONTDOOR_KEY'], $_ENV['FPP_FRONTDOOR_KEY']);\n"
          << "}\n"
          << "require_once " << phpString(setup.www + "/common/windowsShell.inc.php") << ";\n";
        if (!f) {
            error = "could not write " + prepend;
            return false;
        }
    }
    std::string ini = run + "/php.ini";
    {
        // No quotes can be in a Windows path, and "\" is an ordinary character
        // in an ini value.
        std::ofstream f(ini);
        f << "; Written by fpp-frontdoor --desktop at each start.\n"
          << "[PHP]\n"
          << "extension_dir = \"" << dirName(php) << "/ext\"\n";
        for (const char* e : { "curl", "ffi", "fileinfo", "gd", "mbstring", "openssl", "sockets", "sqlite3", "zip" }) {
            f << "extension = " << e << "\n";
        }
        if (std::string zone = systemTimeZone(); !zone.empty()) {
            f << "date.timezone = \"" << zone << "\"\n";
        }
        f << "zend_extension = opcache\n"
          << "opcache.enable = 1\n"
          << "; Defined by windowsShell.inc.php instead\n"
          << "disable_functions = exec,shell_exec,system,passthru,popen,pclose,escapeshellarg,escapeshellcmd,realpath,tempnam,"
             "flock,file_put_contents,rename\n"
          << "auto_prepend_file = \"" << prepend << "\"\n"
          << "ffi.enable = true\n"
          << "memory_limit = 512M\n"
          << "max_execution_time = 1000\n"
          << "max_input_time = 900\n"
          << "max_input_vars = 5000\n"
          << "post_max_size = 4G\n"
          << "upload_max_filesize = 4G\n"
          << "upload_tmp_dir = \"" << setup.media << "/upload\"\n"
          << "default_socket_timeout = 900\n"
          << "short_open_tag = On\n"
          << "output_buffering = 1024\n"
          << "display_errors = Off\n"
          << "display_startup_errors = Off\n"
          << "log_errors = On\n"
          << "error_log = \"" << setup.media << "/logs/php.log\"\n";
        if (!f) {
            error = "could not write " + ini;
            return false;
        }
    }
    // For the php.exe of a script too.
    setenv("PHPRC", run.c_str(), 1);
    // As many requests at once as php-fpm's pool has.
    setenv("PHP_FCGI_CHILDREN", "16", 1);
    setup.phpEndpoint = "127.0.0.1:" + std::to_string(port);
    startHelper("php-cgi", { php, "-b", setup.phpEndpoint, "-c", ini });
    return true;
}
#endif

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
#ifdef PLATFORM_WINDOWS
    const char* local = getenv("LOCALAPPDATA");
    std::string media = std::string(local ? local : "") + "/FPP";
    std::replace(media.begin(), media.end(), '\\', '/');
    return media;
#else
    const char* home = getenv("HOME");
    std::string h = home ? home : "";
#if defined(__APPLE__)
    return h + "/Library/Application Support/FPP";
#else
    const char* xdg = getenv("XDG_DATA_HOME");
    return (xdg && xdg[0] == '/') ? std::string(xdg) + "/fpp" : h + "/.local/share/fpp";
#endif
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
#ifdef PLATFORM_WINDOWS
    std::replace(setup.media.begin(), setup.media.end(), '\\', '/');
    std::replace(setup.tree.begin(), setup.tree.end(), '\\', '/');
    std::replace(setup.www.begin(), setup.www.end(), '\\', '/');
#endif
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

    std::string phpFpm = options.phpFpm.empty() ? findPhp(setup.tree) : options.phpFpm;
#ifdef PLATFORM_WINDOWS
    std::replace(phpFpm.begin(), phpFpm.end(), '\\', '/');
#endif

    // What PHP, fppd and every script they run inherit.  FPP_DESKTOP is how
    // scripts/common knows to keep the refusing sudo first on the PATH.
    setenv("FPP_MEDIA_DIR", setup.media.c_str(), 1);
    setenv("FPP_DESKTOP", "1", 1);
#ifdef PLATFORM_OSX
    // php-fpm forks its workers and never execs them.  Looking up a host name
    // in one uses Objective-C, whose check for that kills the worker.
    setenv("OBJC_DISABLE_INITIALIZE_FORK_SAFETY", "YES", 1);
#endif
    std::string path = setup.tree + "/scripts/desktop-bin";
#ifdef PLATFORM_WINDOWS
    path += PATH_SEPARATOR + setup.tree + "/scripts/windows-bin";
#endif
    if (const char* p = getenv("PATH")) {
        path += PATH_SEPARATOR + std::string(p);
    }
    setenv("PATH", path.c_str(), 1);
#ifdef PLATFORM_WINDOWS
    // PHP for scripts, when it was not on the PATH.  Last: it has DLLs whose
    // names GStreamer's have too.
    if (!phpFpm.empty()) {
        path += PATH_SEPARATOR + dirName(phpFpm);
        setenv("PATH", path.c_str(), 1);
    }
    std::string bb = fpp_busybox_path();
    setenv("FPP_BUSYBOX", bb.c_str(), 1);
#endif
    // For scripts/common, which otherwise puts the system's folders first, and
    // for a script that has set a PATH of its own.
    setenv("FPP_DESKTOP_PATH", path.c_str(), 1);

    // Who may have a page, until a UI password is chosen: as fppinit writes it
    // on an appliance.  (Without --allow-remote no other computer gets as far.)
    std::string access = setup.media + "/config/ui-password-config.conf";
    if (::access(access.c_str(), F_OK) != 0) {
        std::ofstream(access) << "<RequireAny>\n  Require all granted\n</RequireAny>\n\nSetEnvIf Host ^ LOCAL_PROTECT=0\n";
    }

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

    if (phpFpm.empty() || !isExecutable(phpFpm)) {
#ifdef PLATFORM_WINDOWS
        error = "php-cgi.exe was not found (give it with --php-fpm)";
#else
        error = "php-fpm was not found (give it with --php-fpm)";
#endif
        return false;
    }
#ifdef PLATFORM_WINDOWS
    return startPhpCgi(phpFpm, run, setup, error);
#else
    // php-fpm, with a pool of the front door's own.
    std::string zone = systemTimeZone();
    std::string phpSocket = run + "/php-fpm.sock";
    // A Unix socket's path has a limit (104 bytes on macOS).
    if (phpSocket.size() > 100) {
        const char* tmp = getenv("TMPDIR");
        phpSocket = std::string(tmp && tmp[0] == '/' ? tmp : "/tmp") + "/fpp-php-fpm-" + std::to_string(getuid()) + ".sock";
    }
    unlink(phpSocket.c_str());
    std::string conf = run + "/php-fpm.conf";
    {
        std::ofstream f(conf);
        // The php.ini overrides FPP_Install_Mac.sh writes, for this pool only.
        f << "; Written by fpp-frontdoor --desktop at each start.\n"
          << "[global]\n"
          << "error_log = " << quoted(setup.media + "/logs/php-fpm.log") << "\n"
          << "daemonize = no\n"
          << "[fpp]\n"
          << "listen = " << quoted(phpSocket) << "\n"
          << "listen.mode = 0600\n"
          << "pm = ondemand\n"
          << "pm.max_children = 16\n"
          << "pm.process_idle_timeout = 60s\n"
          << "clear_env = no\n"
          << (zone.empty() ? "" : "php_value[date.timezone] = " + zone + "\n")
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
    setup.phpEndpoint = "unix:" + phpSocket;
    startHelper("php-fpm", { phpFpm, "-F", "-y", conf });
    return true;
#endif
}

void openBrowser(const std::string& url) {
#ifdef PLATFORM_WINDOWS
    fpp_open_url(url.c_str());
#else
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
#endif
}

} // namespace frontdoor
