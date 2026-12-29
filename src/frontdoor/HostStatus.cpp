/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#include "HostStatus.h"

#include <drogon/HttpAppFramework.h>

#include <json/json.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

#if defined(PLATFORM_WINDOWS)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

namespace frontdoor {

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// Up to FRESH, PHP's half is used as it is; up to USABLE it is used and PHP is
// asked again behind the answer; older, the answer waits for PHP.  Nearly
// everything in it changes only with inputsNow(), so these can be long.
constexpr auto FRESH = std::chrono::seconds(60);
constexpr auto USABLE = std::chrono::seconds(180);
// While an update runs, its progress is worked out from what is running.
constexpr auto FRESH_UPDATING = std::chrono::seconds(1);

HostStatusConfig config;

struct Half {
    Json::Value json;
    HeaderList headers;
    std::string inputs; // inputsNow() before PHP was asked
    Clock::time_point at;
    bool updating = false;
};
std::mutex halfLock;
std::condition_variable halfDone;
std::shared_ptr<const Half> half;
bool asking = false;

// The plugins' header icons, which only PHP can ask the plugins for.  As old
// as PHP itself lets them get (FPP_PLUGIN_INDICATOR_TTL).
constexpr auto PLUGINS_FRESH = std::chrono::seconds(5);
std::mutex pluginsLock;
Json::Value plugins(Json::arrayValue);
std::string pluginsInputs;
Clock::time_point pluginsAt;
bool pluginsAsking = false;

bool parseJson(std::string_view text, Json::Value& out, bool array = false) {
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    std::string errors;
    return r->parse(text.data(), text.data() + text.size(), &out, &errors) && (array ? out.isArray() : out.isObject());
}

/////////////////////////////////////////////////////////////////////////////
// What PHP's half is made from

void addFile(std::string& s, const fs::path& p) {
    std::error_code e;
    auto t = fs::last_write_time(p, e);
    if (e) {
        s += "-;";
        return;
    }
    s += std::to_string((long long)t.time_since_epoch().count());
    auto size = fs::is_regular_file(p, e) ? fs::file_size(p, e) : 0;
    s += "/" + std::to_string(e ? 0 : size) + ";";
}

// An update or rebuild holds this lock (www/common/updateLock.inc.php).
bool updateLockHeld() {
    int fd = open((config.media + "/tmp/fpp-update.lock").c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    bool held = flock(fd, LOCK_SH | LOCK_NB) != 0;
    if (!held) {
        flock(fd, LOCK_UN);
    }
    close(fd);
    return held;
}

void addAddresses(std::string& s) {
    struct ifaddrs* all = nullptr;
    if (getifaddrs(&all) != 0) {
        return;
    }
    for (struct ifaddrs* i = all; i; i = i->ifa_next) {
        s += i->ifa_name;
        s += ":" + std::to_string((unsigned)i->ifa_flags);
        char text[INET6_ADDRSTRLEN] = "";
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET) {
            inet_ntop(AF_INET, &((struct sockaddr_in*)i->ifa_addr)->sin_addr, text, sizeof(text));
        } else if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET6) {
            inet_ntop(AF_INET6, &((struct sockaddr_in6*)i->ifa_addr)->sin6_addr, text, sizeof(text));
        }
        s += text;
        s += ";";
    }
    freeifaddrs(all);
}

// Every file, folder and address PHP's half depends on, as they are now.  One
// missing here is only noticed when the half is next asked for because of its
// age.
std::string inputsNow() {
    std::string s;
    const fs::path media(config.media);
    const fs::path tree = fs::path(config.www).parent_path();
    for (const char* f : { "settings", "fpp-info.json", "tmp/cape-info.json", "tmp/boot_delay", "crashes", "plugins",
                           "config/channeloutputs.json", "logs/fpp_system_upgrades.log", "tmp/fpp-update-activity.cache" }) {
        addFile(s, media / f);
    }
    for (const char* f : { "www/fppversion.php", "www/settings.json", "src/fppd", "src/fppd.exe", "src/libfpp.so", ".git/HEAD", ".git/packed-refs" }) {
        addFile(s, tree / f);
    }
    std::ifstream head(tree / ".git/HEAD");
    std::string line;
    if (std::getline(head, line) && line.rfind("ref: ", 0) == 0) {
        addFile(s, tree / ".git" / line.substr(5));
    }
#ifndef PLATFORM_WINDOWS
    for (const char* f : { "/etc/fpp/platform", "/etc/fpp/container", "/etc/fpp/rfs_version", "/etc/os-release", "/tmp/fpp_uuid" }) {
        addFile(s, f);
    }
#endif
    std::error_code e;
    std::vector<fs::path> interfaces;
    for (fs::directory_iterator i(media / "config", e), end; !e && i != end; i.increment(e)) {
        if (i->path().filename().string().rfind("interface.", 0) == 0) {
            interfaces.push_back(i->path());
        }
    }
    std::sort(interfaces.begin(), interfaces.end());
    for (auto& p : interfaces) {
        s += p.filename().string();
        addFile(s, p);
    }
    addAddresses(s);
    char host[256] = "";
    gethostname(host, sizeof(host) - 1);
    s += host;
    s += updateLockHeld() ? "updating" : "";
    return s;
}

/////////////////////////////////////////////////////////////////////////////
// PHP's half

std::shared_ptr<const Half> askPhp(const drogon::HttpRequestPtr& req) {
    auto h = std::make_shared<Half>();
    h->inputs = inputsNow();
    auto r = config.php(req, "uri=/system/status&systemonly=1&noplugins=1");
    if (!r || r->getStatusCode() != drogon::k200OK || !parseJson(r->body(), h->json) || !h->json.isMember("advancedView")) {
        return nullptr;
    }
    for (auto& [name, value] : r->headers()) {
        std::string n = name;
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return std::tolower(c); });
        // Those of the one answer they came with; Relay gives each its own.
        if (n != "expires" && n != "cache-control" && n != "vary" && n != "content-length") {
            h->headers.emplace_back(name, value);
        }
    }
    h->headers.emplace_back("Content-Type", std::string(r->contentTypeString()));
    h->updating = h->json["updateActivity"]["inProgress"].asBool() || h->inputs.ends_with("updating");
    h->at = Clock::now();
    return h;
}

// One request to PHP at a time, however many clients wait for it.
std::shared_ptr<const Half> currentHalf(const drogon::HttpRequestPtr& req) {
    const std::string inputs = inputsNow();
    std::unique_lock<std::mutex> lock(halfLock);
    for (int tries = 0; tries < 3; tries++) {
        const auto age = half ? Clock::now() - half->at : Clock::duration::max();
        const auto fresh = half && half->updating ? Clock::duration(FRESH_UPDATING) : Clock::duration(FRESH);
        if (half && half->inputs == inputs && age <= fresh) {
            return half;
        }
        if (half && half->inputs == inputs && !half->updating && age <= USABLE) {
            if (!asking) {
                asking = true;
                std::thread([req]() {
                    auto h = askPhp(req);
                    std::unique_lock<std::mutex> l(halfLock);
                    if (h) {
                        half = h;
                    }
                    asking = false;
                    halfDone.notify_all();
                }).detach();
            }
            return half;
        }
        if (asking) {
            // Asked before what this request is to see, perhaps: look again.
            halfDone.wait(lock, [] { return !asking; });
            continue;
        }
        asking = true;
        lock.unlock();
        auto h = askPhp(req);
        lock.lock();
        asking = false;
        if (h) {
            half = h;
        }
        halfDone.notify_all();
        return h; // made after this request came, whatever changed since
    }
    return half;
}

// The plugins' icons, for a player with a plugin that could have one.
Json::Value pluginIndicators(const drogon::HttpRequestPtr& req) {
    std::string inputs;
    std::error_code e;
    for (fs::directory_iterator i(fs::path(config.media) / "plugins", e), end; !e && i != end; i.increment(e)) {
        std::error_code none;
        if (fs::exists(i->path() / "api.php", none)) {
            inputs += i->path().filename().string() + "/";
        }
    }
    std::unique_lock<std::mutex> lock(pluginsLock);
    if (inputs.empty()) {
        plugins = Json::Value(Json::arrayValue);
        pluginsInputs.clear();
        return plugins;
    }
    auto ask = [req, inputs]() {
        auto r = config.php(req, "uri=/plugin/headerIndicators");
        Json::Value v;
        std::lock_guard<std::mutex> l(pluginsLock);
        if (r && r->getStatusCode() == drogon::k200OK && parseJson(r->body(), v, true)) {
            plugins = v;
            pluginsInputs = inputs;
        }
        pluginsAt = Clock::now();
        pluginsAsking = false;
    };
    if (pluginsInputs != inputs && !pluginsAsking) {
        pluginsAsking = true;
        lock.unlock();
        ask();
        lock.lock();
    } else if (!pluginsAsking && Clock::now() - pluginsAt > PLUGINS_FRESH) {
        pluginsAsking = true;
        std::thread(ask).detach();
    }
    return plugins;
}

/////////////////////////////////////////////////////////////////////////////
// What changes all the time, as PHP words it (www/common.php)

// The computer's CPU time since it started: idle, and all of it.
bool cpuTimes(unsigned long long& idle, unsigned long long& total) {
#if defined(PLATFORM_WINDOWS)
    FILETIME i, k, u;
    if (!GetSystemTimes(&i, &k, &u)) {
        return false;
    }
    auto value = [](const FILETIME& t) { return ((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime; };
    idle = value(i);
    total = value(k) + value(u); // the kernel's includes the idle time
    return true;
#elif defined(__APPLE__)
    host_cpu_load_info_data_t load;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    static const host_t host = mach_host_self();
    if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&load, &n) != KERN_SUCCESS) {
        return false;
    }
    idle = load.cpu_ticks[CPU_STATE_IDLE];
    total = idle + load.cpu_ticks[CPU_STATE_USER] + load.cpu_ticks[CPU_STATE_SYSTEM] + load.cpu_ticks[CPU_STATE_NICE];
    return true;
#else
    std::ifstream in("/proc/stat");
    std::string name;
    unsigned long long v[7] = {};
    in >> name;
    for (auto& x : v) {
        in >> x;
    }
    idle = v[3];
    total = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6];
    return in && name == "cpu";
#endif
}

std::mutex cpuLock;
std::array<unsigned long long, 2> cpuBefore{}, cpuNow{}; // idle, total
int cpuSamples = 0;

void sampleCpu() {
    unsigned long long idle = 0, total = 0;
    if (cpuTimes(idle, total)) {
        std::lock_guard<std::mutex> l(cpuLock);
        cpuBefore = cpuNow;
        cpuNow = { idle, total };
        cpuSamples++;
    }
}

// Percent, or below 0 when it can't be told.
double memoryUsed() {
#if defined(PLATFORM_WINDOWS)
    MEMORYSTATUSEX m = {};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) && m.ullTotalPhys ? 100.0 * (m.ullTotalPhys - m.ullAvailPhys) / m.ullTotalPhys : -1;
#elif defined(__APPLE__)
    // memory_pressure's "System-wide memory free percentage"
    int level = 0;
    size_t size = sizeof(level);
    return sysctlbyname("kern.memorystatus_level", &level, &size, nullptr, 0) == 0 ? 100 - level : -1;
#else
    std::ifstream mem("/proc/meminfo");
    std::string line;
    double total = 0, rest = 0;
    while (std::getline(mem, line)) {
        std::istringstream l(line);
        std::string key;
        double kb = 0;
        l >> key >> kb;
        if (key == "MemTotal:") {
            total = kb;
        } else if (key == "MemFree:" || key == "Buffers:" || key == "Cached:") {
            rest += kb;
        }
    }
    return total > 0 ? (total - rest) / total * 100 : -1;
#endif
}

std::string uptime() {
    char text[64] = "";
#if defined(PLATFORM_WINDOWS)
    const unsigned long long s = GetTickCount64() / 1000;
    snprintf(text, sizeof(text), "%llu days, %02llu:%02llu", s / 86400, s % 86400 / 3600, s % 3600 / 60);
#elif defined(__APPLE__)
    // What uptime(1) prints between "up" and the first comma
    timeval boot{};
    size_t size = sizeof(boot);
    if (sysctlbyname("kern.boottime", &boot, &size, nullptr, 0) != 0 || !boot.tv_sec) {
        return "";
    }
    long s = (long)(time(nullptr) - boot.tv_sec);
    s += s > 60 ? 30 : 0;
    const long days = s / 86400, hours = s % 86400 / 3600, minutes = s % 3600 / 60;
    if (days) {
        snprintf(text, sizeof(text), "%ld day%s", days, days > 1 ? "s" : "");
    } else if (hours && minutes) {
        snprintf(text, sizeof(text), "%ld:%02ld", hours, minutes);
    } else if (hours) {
        snprintf(text, sizeof(text), "%ld hr%s", hours, hours > 1 ? "s" : "");
    } else if (minutes) {
        snprintf(text, sizeof(text), "%ld min%s", minutes, minutes > 1 ? "s" : "");
    } else {
        snprintf(text, sizeof(text), "%ld sec%s", s % 60, s % 60 > 1 ? "s" : "");
    }
#else
    std::ifstream up("/proc/uptime");
    double seconds = 0;
    if (up >> seconds) {
        const long minutes = (long)seconds / 60;
        const long days = minutes / 1440;
        snprintf(text, sizeof(text), "%ld:%ld", minutes / 60 % 24, minutes % 60);
        return (days ? std::to_string(days) + " days " : "") + text;
    }
#endif
    return text;
}

void addUtilization(Json::Value& u) {
    {
        std::lock_guard<std::mutex> l(cpuLock);
        const auto total = cpuNow[1] - cpuBefore[1];
        if (cpuSamples > 1 && total > 0) {
            u["CPU"] = 100.0 - 100.0 * (cpuNow[0] - cpuBefore[0]) / total;
        }
    }
    const double memory = memoryUsed();
    if (memory >= 0) {
        u["Memory"] = memory;
    }
    const std::string up = uptime();
    if (!up.empty()) {
        u["Uptime"] = up;
    }
    for (auto& [name, path] : { std::pair<const char*, std::string>{ "Media", config.media + "/upload" }, { "Root", "/" } }) {
        std::error_code e;
        const auto space = fs::space(path, e);
        if (!e) {
            u["Disk"][name]["Free"] = (Json::UInt64)space.available;
            u["Disk"][name]["Total"] = (Json::UInt64)space.capacity;
        }
    }
}

#ifdef __linux__
// The signal of each wireless interface PHP's half names, by asking iw again.
// (/proc/net/wireless would do without a program, but each read of it puts a
// warning in the kernel's log.)
constexpr auto WIFI_FRESH = std::chrono::seconds(5);
std::mutex wifiLock;
std::map<std::string, Json::Value> wifiNow;
Clock::time_point wifiAt;

Json::Value wifiSignal(const std::string& interface) {
    static const char* const places[] = { "/usr/sbin/iw", "/usr/bin/iw", "/sbin/iw", "/bin/iw" };
    std::string out;
    for (const char* iw : places) {
        if (access(iw, X_OK) != 0) {
            continue;
        }
        if (FILE* f = popen((std::string(iw) + " dev '" + interface + "' link 2>/dev/null").c_str(), "re")) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
                out.append(buf, n);
            }
            pclose(f);
        }
        break;
    }
    Json::Value w;
    w["interface"] = interface;
    w["link"] = 0;
    w["level"] = 0;
    w["unit"] = "dBm";
    w["noise"] = 0;
    w["desc"] = "weak";
    if (out.empty() || out.find("Not connected") != std::string::npos) {
        return w;
    }
    int level = 0;
    const size_t at = out.find("signal:");
    if (at != std::string::npos && sscanf(out.c_str() + at + 7, "%d", &level) == 1) {
        const int percent = std::clamp(2 * (level + 100), 0, 100);
        w["level"] = level;
        w["pct"] = percent;
        w["link"] = percent;
    }
    w["desc"] = level > -50 ? "excellent" : level > -60 ? "good" : level > -70 ? "fair" : "weak";
    return w;
}

void updateNetwork(Json::Value& status) {
    std::map<std::string, Json::Value> now;
    if (status["wifi"].isArray() && !status["wifi"].empty()) {
        std::lock_guard<std::mutex> l(wifiLock);
        const bool old = Clock::now() - wifiAt > WIFI_FRESH;
        for (auto& w : status["wifi"]) {
            const std::string name = w["interface"].asString();
            if (name.empty() || name.find('\'') != std::string::npos) {
                continue;
            }
            if (old || !wifiNow.count(name)) {
                wifiNow[name] = wifiSignal(name);
                wifiAt = Clock::now();
            }
            w = wifiNow[name];
        }
        now = wifiNow;
    }
    for (auto& i : status["interfaces"]) {
        const std::string name = i["ifname"].asString();
        if (i.isMember("wifi") && now.count(name)) {
            i["wifi"] = now[name];
        }
        if (i.isMember("rxPackets")) {
            std::ifstream in("/sys/class/net/" + name + "/statistics/rx_packets");
            Json::UInt64 n;
            if (in >> n) {
                i["rxPackets"] = n;
            }
        }
    }
}
#endif

// Whether the query has this key, as PHP's isset($_GET[key]) finds it.
bool hasKey(const std::string& query, const std::string& key) {
    size_t at = 0;
    while (at <= query.size()) {
        size_t end = std::min(query.find('&', at), query.size());
        std::string k = query.substr(at, std::min(query.find('=', at), end) - at);
        std::string low;
        for (char c : k) {
            low.push_back((char)std::tolower((unsigned char)c));
        }
        if (k == key || k.rfind(key + "[", 0) == 0 || low.rfind(key + "%5b", 0) == 0) {
            return true;
        }
        at = end + 1;
    }
    return false;
}

} // namespace

void setUpHostStatus(HostStatusConfig c) {
    config = std::move(c);
    sampleCpu();
    drogon::app().getLoop()->runEvery(5.0, sampleCpu);
}

bool hostStatusAnswers(const std::string& query) {
    // An escaped letter in a key is PHP's to read.
    return !hasKey(query, "ip") && query.find('%') == std::string::npos;
}

bool answerHostStatus(const drogon::HttpRequestPtr& req, const std::string& query, const Callback& cb, const HeaderList& extras) {
    // fppd's half, for a request that wants it; for one that doesn't, whether
    // fppd is there, since PHP's half says more when it isn't.
    const bool systemOnly = hasKey(query, "systemonly");
    Json::Value status(Json::objectValue);
    if (systemOnly) {
        if (!waitUntilAccepting(config.fppd, 0)) {
            return false;
        }
    } else {
        drogon::HttpResponsePtr r;
        {
            Relay relay([&r](const drogon::HttpResponsePtr& resp) { r = resp; }, false, {});
            relay.whole();
            Timeouts t;
            t.connectMs = 200;
            t.idleMs = 3000;
            relayHttp(config.fppd, t, "GET", "/fppd/status", { { "Host", "localhost" } }, "", relay);
        }
        if (!r || r->getStatusCode() != drogon::k200OK || !parseJson(r->body(), status)) {
            return false;
        }
    }
    auto h = currentHalf(req);
    if (!h) {
        return false;
    }
    for (auto& name : h->json.getMemberNames()) {
        const Json::Value& v = h->json[name];
        if ((name == "warnings" || name == "warningInfo") && status[name].isArray()) {
            for (auto& w : v) {
                status[name].append(w);
            }
        } else {
            status[name] = v;
        }
    }
    // PHP's half may be from before fppd came back.
    status["fppdRestartBlocked"] = Json::Value(Json::objectValue);
    status["fppdRestartBlocked"]["blocked"] = false;
    Json::Value& view = status["advancedView"];
    const bool simple = hasKey(query, "simple");
    if (!simple) {
        addUtilization(view["Utilization"]);
    }
    if (hasKey(query, "nonetwork")) {
        status.removeMember("wifi");
        status.removeMember("interfaces");
        view.removeMember("IPs");
    }
#ifdef __linux__
    else {
        updateNetwork(status);
    }
#endif
    if (simple) {
        for (const char* name : { "Utilization", "Kernel", "LocalGitVersion", "RemoteGitVersion", "UpgradeSource", "IPs" }) {
            view.removeMember(name);
        }
    }
    if (!hasKey(query, "noplugins")) {
        status["pluginHeaderIndicators"] = pluginIndicators(req);
    }
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    b["emitUTF8"] = true;
    b["precision"] = 15;
    const std::string text = Json::writeString(b, status);
    Relay relay(cb, false, extras);
    relay.acceptEncoding(req->getHeader("accept-encoding"));
    relay.fromScript();
    relay.headers(200, h->headers);
    relay.body(text.data(), text.size());
    relay.end();
    return true;
}

} // namespace frontdoor
