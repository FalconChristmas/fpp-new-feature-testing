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

#include "Policy.h"
#include "Bcrypt.h"

#include <drogon/utils/Utilities.h>
#include <trantor/utils/Utilities.h>

#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <crypt.h>
#endif

#include <chrono>
#include <unordered_map>

#include <fstream>
#include <memory>
#include <mutex>
#include <regex>
#include <vector>

namespace frontdoor {

// Browsers say where a request comes from: Sec-Fetch-Site, sent only to
// HTTPS (and localhost) origins, and Origin, sent with every cross-origin
// POST/PUT/DELETE.  Clients that are not browsers (xLights, other players,
// scripts) send neither and are not affected.  See etc/apache2.site for why
// each rule is as it is; this is the same two rules.
bool refusedCrossSite(const drogon::HttpRequestPtr& req, const std::string& path) {
    const std::string& site = req->getHeader("sec-fetch-site");
    bool head = req->isHead();
    std::string method = head ? "HEAD" : std::string(req->methodString());

    // 1. Anything but GET/HEAD/OPTIONS that another site's page sent.  The
    //    WLED-compatible endpoints are left open: WLED apps drive them from
    //    anywhere.  An Origin naming the host a reverse proxy was asked for
    //    (X-Forwarded-Host) is this UI seen through an older player's
    //    /proxy/, which passed the browser's Origin on.
    static const std::regex wled("^/(json|win|ws)(/|$)");
    if (method != "GET" && method != "HEAD" && method != "OPTIONS" && !std::regex_search(path, wled)) {
        if (site == "cross-site" || site == "same-site") {
            return true;
        }
        const std::string& origin = req->getHeader("origin");
        if (site.empty() && !origin.empty()) {
            const std::string& host = req->getHeader("host");
            const std::string& fwd = req->getHeader("x-forwarded-host");
            if (origin != "http://" + host && origin != "https://" + host && origin != "http://" + fwd && origin != "https://" + fwd) {
                return true;
            }
        }
    }

    // 2. GETs that act rather than read, when another site's page sent them.
    //    Only Sec-Fetch-Site can tell, so only over HTTPS; over plain HTTP
    //    these stay open until they stop answering GET in FPP 11.  Keep the
    //    lists in step with etc/apache2.site and www/common.php.
    static const std::regex crossSite("^(cross-site|same-site)$", std::regex::icase);
    static const std::regex actingApi(
        "^(/proxy/[^/]+)?/api/(index\\.php|api\\.php|command/|events/[^/]+/trigger|file/move/|git/reset|network/interface/add/|"
        "playlists/(stop|pause|resume|stopgracefully|stopgracefullyafterloop)$|playlist/[^/]+/start|playlist/repeat/|"
        "plugin/[^/]+/upgrade|sequence/current/(stop|togglePause)|sequence/[^/]+/start/|scripts/[^/]+/run|system/(reboot|shutdown)$|"
        "system/fppd/(start|stop|restart)$)",
        std::regex::icase);
    static const std::regex actingPage(
        "^/(changebranch|copystorage|disableKiosk|flash-storage|formatstorage|gitCheckoutVersion|growsd|installKiosk|manualUpdate|"
        "newpartitionsd|packagesHelper|rebootRemoteFPP|rebuildfpp|resetConfig|restartRemoteFPPD|run_normalize|runEventScript|"
        "shutdownRemoteFPP|upgradeCapeFirmware|upgradefpp|upgradeOS)\\.php$",
        std::regex::icase);
    if (std::regex_search(site, crossSite) && (std::regex_search(path, actingApi) || std::regex_search(path, actingPage))) {
        return true;
    }
    return false;
}

namespace {

const char* FILE_ATTR = "frontdoor.file";
const char* SANDBOX_ATTR = "frontdoor.sandbox";

struct Csp {
    std::string policy;
    std::vector<std::pair<std::regex, std::string>> byLocation;
};

std::mutex cspLock;
std::string cspPath = "/opt/fpp/etc/apache2.csp";
int64_t cspStamp = -2;
std::shared_ptr<const Csp> csp;

int64_t stamp(const std::string& f) {
    struct stat st;
    if (::stat(f.c_str(), &st) != 0) {
        return -1;
    }
#ifdef __APPLE__
    return (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec + st.st_size;
#else
    return (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec + st.st_size;
#endif
}

// The quoted words of a line: Header set Content-Security-Policy "..." and
// <LocationMatch "...">.
std::vector<std::string> quotedWords(const std::string& line) {
    std::vector<std::string> out;
    size_t i = 0;
    while ((i = line.find('"', i)) != std::string::npos) {
        size_t e = line.find('"', i + 1);
        if (e == std::string::npos) {
            break;
        }
        out.push_back(line.substr(i + 1, e - i - 1));
        i = e + 1;
    }
    return out;
}

std::shared_ptr<const Csp> loadCsp() {
    std::lock_guard<std::mutex> l(cspLock);
    int64_t now = stamp(cspPath);
    if (csp && now == cspStamp) {
        return csp;
    }
    auto c = std::make_shared<Csp>();
    std::ifstream in(cspPath);
    std::string line;
    bool inLocation = false;
    std::string location;
    while (std::getline(in, line)) {
        if (line.find("<LocationMatch") != std::string::npos) {
            auto q = quotedWords(line);
            inLocation = !q.empty();
            location = inLocation ? q[0] : "";
            // Written for Apache's config, where "$" is escaped as "\$".
            for (size_t p; (p = location.find("\\$")) != std::string::npos;) {
                location.erase(p, 1);
            }
        } else if (line.find("</LocationMatch>") != std::string::npos) {
            inLocation = false;
        } else if (line.find("Content-Security-Policy") != std::string::npos && line.find("Header") != std::string::npos) {
            auto q = quotedWords(line);
            if (q.empty()) {
                continue;
            }
            if (inLocation) {
                try {
                    c->byLocation.emplace_back(std::regex(location), q.back());
                } catch (const std::regex_error&) {
                }
            } else {
                c->policy = q.back();
            }
        }
    }
    csp = c;
    cspStamp = now;
    return csp;
}

// The site config's <FilesMatch> lists: no X-XSS-Protection on these, and
// no CSP on the second (which is the first less .mjs, .pdf and .svg).
const std::regex& noXss() {
    static const std::regex r(
        "\\.(appcache|atom|bbaw|png|js|bmp|crx|css|cur|eot|f4[abpv]|flv|geojson|gif|htc|ic[os]|jpe?g|m?js|json(ld)?|m4[av]|"
        "manifest|map|markdown|md|mp4|oex|og[agv]|opus|otf|pdf|png|rdf|rss|safariextz|svgz?|swf|topojson|tt[cf]|txt|vcard|"
        "vcf|vtt|webapp|web[mp]|webmanifest|woff2?|xloc|xpi)$");
    return r;
}
const std::regex& noCsp() {
    static const std::regex r(
        "\\.(appcache|atom|bbaw|png|js|bmp|crx|css|cur|eot|f4[abpv]|flv|geojson|gif|htc|ic[os]|jpe?g|json(ld)?|m4[av]|"
        "manifest|map|markdown|md|mp4|oex|og[agv]|opus|otf|png|rdf|rss|safariextz|swf|topojson|tt[cf]|txt|vcard|vcf|vtt|"
        "webapp|web[mp]|webmanifest|woff2?|xloc|xpi)$");
    return r;
}

} // namespace

void setCspFile(const std::string& path) {
    std::lock_guard<std::mutex> l(cspLock);
    cspPath = path;
    cspStamp = -2;
    csp.reset();
}

void setAnswerFile(const drogon::HttpRequestPtr& req, const std::string& file) {
    req->attributes()->insert(FILE_ATTR, file);
}

void setSandboxed(const drogon::HttpRequestPtr& req) {
    req->attributes()->insert(SANDBOX_ATTR, true);
}

void addSecurityHeaders(const drogon::HttpRequestPtr& req, const drogon::HttpResponsePtr& resp) {
    std::string file = req->attributes()->find(FILE_ATTR) ? req->attributes()->get<std::string>(FILE_ATTR) : req->path();
    size_t q = file.find('?');
    if (q != std::string::npos) {
        file.resize(q);
    }
    int status = (int)resp->statusCode();
    if (resp->getHeader("x-content-type-options").empty()) {
        resp->addHeader("X-Content-Type-Options", "nosniff");
    }
    if (std::regex_search(file, noXss())) {
        resp->removeHeader("x-xss-protection");
    } else {
        resp->removeHeader("x-xss-protection");
        resp->addHeader("X-XSS-Protection", "1; mode=block");
    }
    if (req->attributes()->find(SANDBOX_ATTR)) {
        resp->removeHeader("content-security-policy");
        resp->addHeader("Content-Security-Policy", "sandbox");
        return;
    }
    if (std::regex_search(file, noCsp())) {
        resp->removeHeader("content-security-policy");
        resp->removeHeader("x-content-security-policy");
        resp->removeHeader("x-webkit-csp");
        return;
    }
    // "Header set": on the answers that succeed.
    if (status < 200 || status >= 300) {
        return;
    }
    auto c = loadCsp();
    std::string policy = c->policy;
    for (auto& [re, p] : c->byLocation) {
        if (std::regex_search(req->path(), re)) {
            policy = p;
        }
    }
    if (!policy.empty()) {
        // Apache's "Header set" does not replace a policy the script sent
        // (a script's headers are kept apart from the ones it sets), so both
        // go out and the browser enforces both: GetFileImpl's "sandbox" on
        // an uploaded file, say.  Two policies in one header, as a comma
        // list, are the same thing to a browser.
        std::string own = resp->getHeader("content-security-policy");
        resp->removeHeader("content-security-policy");
        resp->addHeader("Content-Security-Policy", own.empty() || own == policy ? policy : policy + ", " + own);
    }
}

namespace {

std::mutex accessLock;
std::string media = "/home/fpp/media";
int64_t confStamp = -2;
int64_t pwStamp = -2;
std::string pwFile;
bool havePasswordConfig = false;
bool passwordOn = false;
std::unordered_map<std::string, std::string> users;
// Authorization headers verified lately: bcrypt is slow by design, and Apache
// checked it again for each of the dozens of requests a page makes.
std::unordered_map<std::string, std::chrono::steady_clock::time_point> verified;
constexpr auto VERIFIED_FOR = std::chrono::minutes(5);

void loadAccessLocked() {
    std::string conf = media + "/config/ui-password-config.conf";
    int64_t c = stamp(conf);
    if (c == confStamp && (pwFile.empty() || stamp(pwFile) == pwStamp)) {
        return;
    }
    confStamp = c;
    verified.clear();
    havePasswordConfig = c >= 0;
    passwordOn = false;
    // The password file is the one the config names (AuthUserFile).
    std::string pw = media + "/config/.htpasswd";
    std::ifstream in(conf);
    std::string line;
    while (std::getline(in, line)) {
        passwordOn |= line.find("valid-user") != std::string::npos;
        size_t a = line.find("AuthUserFile");
        if (a != std::string::npos) {
            std::string v = line.substr(a + 12);
            v.erase(0, v.find_first_not_of(" \t\""));
            v.erase(v.find_last_not_of(" \t\r\"") + 1);
            if (!v.empty()) {
                pw = v;
            }
        }
    }
    pwFile = pw;
    pwStamp = stamp(pw);
    users.clear();
    std::ifstream pin(pw);
    while (std::getline(pin, line)) {
        size_t colon = line.find(':');
        if (colon != std::string::npos && colon > 0) {
            std::string hash = line.substr(colon + 1);
            while (!hash.empty() && (hash.back() == '\r' || hash.back() == ' ')) {
                hash.pop_back();
            }
            users[line.substr(0, colon)] = hash;
        }
    }
}

// An htpasswd hash, as Apache's mod_authn_file checks it: {SHA}, or
// crypt(3) -- bcrypt ($2y$) as FPP writes it now and since 2020, DES as
// "htpasswd -d" wrote it before.
bool passwordMatches(const std::string& password, const std::string& hash) {
    if (hash.rfind("{SHA}", 0) == 0) {
        auto h = trantor::utils::sha1(password);
        return drogon::utils::base64Encode((const unsigned char*)&h, sizeof(h)) == hash.substr(5);
    }
    if (hash.empty()) {
        return false;
    }
#ifdef __linux__
    struct crypt_data data;
    data.initialized = 0;
    const char* out = crypt_r(password.c_str(), hash.c_str(), &data);
    return out && hash == out;
#elif defined(PLATFORM_WINDOWS)
    return bcryptMatches(password, hash);
#else
    if (hash[0] == '$') {
        return bcryptMatches(password, hash);
    }
    // macOS's crypt() has DES only.
    static std::mutex cryptLock;
    std::lock_guard<std::mutex> l(cryptLock);
    const char* out = crypt(password.c_str(), hash.c_str());
    return out && hash == out;
#endif
}

bool startsWithPath(const std::string& path, const std::string& dir) {
    return path == dir || path.rfind(dir + "/", 0) == 0;
}

} // namespace

void setMediaDir(const std::string& m) {
    std::lock_guard<std::mutex> l(accessLock);
    media = m;
    confStamp = pwStamp = -2;
}

Access checkAccess(const drogon::HttpRequestPtr& req, const std::string& path) {
    // Their own <Directory> sections: "Require all granted".
    if (startsWithPath(path, "/proxy") || startsWithPath(path, "/git")) {
        return Access::Granted;
    }
    // Apache's "Require local": loopback, or the client is on the address it
    // reached the server at.  Not by way of /proxy/: proxied back to this
    // player's own address, a request arrives from that address too.
    std::string peer = req->getPeerAddr().toIp();
    bool local = (peer.rfind("127.", 0) == 0 || peer == "::1" || peer == "::ffff:127.0.0.1" || peer == req->getLocalAddr().toIp()) &&
                 req->getHeader("x-fpp-proxied").empty();
    if (startsWithPath(path, "/localonly")) {
        return local ? Access::Granted : Access::Forbidden;
    }
    if (local) {
        return Access::Granted;
    }
    std::lock_guard<std::mutex> l(accessLock);
    loadAccessLocked();
    if (!havePasswordConfig) {
        // fppinit writes it at boot; without it Apache lets local clients in
        // and no one else.
        return Access::Forbidden;
    }
    if (!passwordOn) {
        return Access::Granted;
    }
    size_t slash = path.rfind('/');
    if (path.substr(slash == std::string::npos ? 0 : slash + 1) == "favicon.ico") {
        return Access::Granted;
    }
    const std::string& auth = req->getHeader("authorization");
    if (auth.size() < 7 || strncasecmp(auth.c_str(), "Basic ", 6) != 0) {
        return Access::NeedPassword;
    }
    auto now = std::chrono::steady_clock::now();
    auto it = verified.find(auth);
    if (it != verified.end() && now - it->second < VERIFIED_FOR) {
        return Access::Granted;
    }
    std::string cred = drogon::utils::base64Decode(auth.substr(6));
    size_t colon = cred.find(':');
    if (colon == std::string::npos) {
        return Access::NeedPassword;
    }
    auto u = users.find(cred.substr(0, colon));
    if (u == users.end() || !passwordMatches(cred.substr(colon + 1), u->second)) {
        return Access::NeedPassword;
    }
    if (verified.size() > 64) {
        verified.clear();
    }
    verified[auth] = now;
    return Access::Granted;
}

} // namespace frontdoor
