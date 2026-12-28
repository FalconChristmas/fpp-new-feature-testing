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
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace frontdoor {

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

// Up to FRESH, PHP's half is used as it is; up to USABLE it is used and PHP is
// asked again behind the answer; older, the answer waits for PHP.
constexpr auto FRESH = std::chrono::seconds(5);
constexpr auto USABLE = std::chrono::seconds(45);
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

bool parseJson(std::string_view text, Json::Value& out) {
    Json::CharReaderBuilder b;
    std::unique_ptr<Json::CharReader> r(b.newCharReader());
    std::string errors;
    return r->parse(text.data(), text.data() + text.size(), &out, &errors) && out.isObject();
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
    for (const char* f : { "/etc/fpp/platform", "/etc/fpp/container", "/etc/fpp/rfs_version", "/tmp/fpp_uuid" }) {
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
    s += updateLockHeld() ? "updating" : "";
    return s;
}

/////////////////////////////////////////////////////////////////////////////
// PHP's half

std::shared_ptr<const Half> askPhp(const drogon::HttpRequestPtr& req) {
    auto h = std::make_shared<Half>();
    h->inputs = inputsNow();
    auto r = config.php(req, "uri=/system/status&systemonly=1");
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

/////////////////////////////////////////////////////////////////////////////
// What changes all the time.  Linux only; elsewhere it is PHP's, some seconds
// old.

#ifdef __linux__
std::mutex cpuLock;
std::array<unsigned long long, 2> cpuBefore{}, cpuNow{}; // idle, total
int cpuSamples = 0;

void sampleCpu() {
    std::ifstream in("/proc/stat");
    std::string name;
    unsigned long long v[7] = {};
    in >> name;
    for (auto& x : v) {
        in >> x;
    }
    if (!in || name != "cpu") {
        return;
    }
    std::lock_guard<std::mutex> l(cpuLock);
    cpuBefore = cpuNow;
    cpuNow = { v[3], v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] };
    cpuSamples++;
}

void addUtilization(Json::Value& u) {
    {
        std::lock_guard<std::mutex> l(cpuLock);
        const auto total = cpuNow[1] - cpuBefore[1];
        if (cpuSamples > 1 && total > 0) {
            u["CPU"] = 100.0 - 100.0 * (cpuNow[0] - cpuBefore[0]) / total;
        }
    }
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
    if (total > 0) {
        u["Memory"] = (total - rest) / total * 100;
    }
    std::ifstream up("/proc/uptime");
    double seconds = 0;
    if (up >> seconds) {
        const long minutes = (long)seconds / 60;
        const long days = minutes / 1440;
        u["Uptime"] = (days ? std::to_string(days) + " days " : "") + std::to_string(minutes / 60 % 24) + ":" + std::to_string(minutes % 60);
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
#ifdef __linux__
    sampleCpu();
    drogon::app().getLoop()->runEvery(5.0, sampleCpu);
#endif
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
#ifdef __linux__
    addUtilization(view["Utilization"]);
#endif
    const bool simple = hasKey(query, "simple");
    if (hasKey(query, "nonetwork")) {
        status.removeMember("wifi");
        status.removeMember("interfaces");
        view.removeMember("IPs");
    }
    if (simple) {
        for (const char* name : { "Utilization", "Kernel", "LocalGitVersion", "RemoteGitVersion", "UpgradeSource", "IPs" }) {
            view.removeMember(name);
        }
    }
    if (hasKey(query, "noplugins")) {
        status.removeMember("pluginHeaderIndicators");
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
