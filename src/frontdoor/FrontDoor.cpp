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

// fpp-frontdoor: the web front door of an FPP player, in place of Apache.
//
// It serves the UI's files, hands PHP pages and the PHP API to php-fpm (or
// php-cgi) over FastCGI, and passes fppd's own API routes to fppd, as
// etc/apache2.site does.  It links none of the player (no libfpp, no output
// plugins), so a player whose fppd is stopped, wedged or crashing still has
// its UI.  See the FPP 11 plan for where this is going.
//
// Not yet here (Apache still does them): directory listings.

#include "Compress.h"
#include "Desktop.h"
#include "HostStatus.h"
#include "Policy.h"
#include "Proxy.h"
#include "Relay.h"
#include "Supervisor.h"
#include "Upstream.h"
#include "WsProxy.h"

#include <drogon/drogon.h>

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <regex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <thread>

using namespace drogon;
using namespace frontdoor;

namespace {

struct Config {
    std::string www = "/opt/fpp/www";
    std::string media = "/home/fpp/media";
    std::string listen = "0.0.0.0";
    int port = 0; // 0: the HTTPPort setting (see main)
    Endpoint php = Endpoint::parse("unix:/run/php/php8.4-fpm.sock");
    std::string phpKey;
    std::string fppdHost = "127.0.0.1";
    int fppdPort = 32322;
    int threads = 4;
    std::string errorLog; // default: <media>/logs/apache2-error.log
    SupervisorConfig runFppd; // program empty: fppd is someone else's (systemd's)
};
Config cfg;

// Requests waiting on PHP or fppd, each on a thread of its own.
std::atomic<int> upstreamThreads{ 0 };
std::atomic<unsigned long long> requestsServed{ 0 };
const time_t startedAt = time(nullptr);
constexpr int MAX_UPSTREAM_THREADS = 256;

/////////////////////////////////////////////////////////////////////////////
// Small helpers

std::string lower(std::string s) {
    for (auto& c : s) {
        c = (char)std::tolower((unsigned char)c);
    }
    return s;
}

bool startsWith(const std::string& s, const std::string& p) {
    return s.compare(0, p.size(), p) == 0;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            out.push_back((char)std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// Runs of slashes merged and "." and ".." segments resolved, as Apache's
// ap_normalize_path does with MergeSlashes on.  False when ".." climbs above
// the root.
bool normalizeSegments(const std::string& p, std::string& out) {
    if (p.empty() || p[0] != '/') {
        return false;
    }
    std::vector<std::string> segs;
    size_t start = 1;
    bool trailing = false;
    while (start <= p.size()) {
        size_t end = p.find('/', start);
        std::string seg = p.substr(start, end == std::string::npos ? std::string::npos : end - start);
        bool last = end == std::string::npos;
        if (seg == "..") {
            if (segs.empty()) {
                return false;
            }
            segs.pop_back();
            trailing = true;
        } else if (seg == "." || seg.empty()) {
            trailing = true;
        } else {
            segs.push_back(seg);
            trailing = false;
        }
        if (last) {
            break;
        }
        start = end + 1;
    }
    out = "/";
    for (size_t i = 0; i < segs.size(); ++i) {
        out += segs[i];
        if (i + 1 < segs.size() || trailing) {
            out += "/";
        }
    }
    return true;
}

// The path as Apache maps it.  The raw path is normalized with its
// unreserved characters decoded (so %2e is a dot); then, with
// AllowEncodedSlashes on, %2F decodes to a separator and the decoded path is
// normalized again: "/a/..%2Fb" is "/b" and "/Logs/%2Fvar" is "/Logs/var",
// as Apache hands them on.  rawOut keeps the rest of the escapes, for fppd.
bool normalizePath(const std::string& raw, std::string& rawOut, std::string& decodedOut) {
    std::string p;
    p.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size() && isxdigit((unsigned char)raw[i + 1]) && isxdigit((unsigned char)raw[i + 2])) {
            unsigned char c = (unsigned char)std::stoi(raw.substr(i + 1, 2), nullptr, 16);
            if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') {
                p.push_back((char)c);
                i += 2;
                continue;
            }
        }
        p.push_back(raw[i]);
    }
    return normalizeSegments(p, rawOut) && normalizeSegments(urlDecode(rawOut), decodedOut);
}

// True when a decoded path has a ".." segment (normalizePath leaves none).
bool hasDotDot(const std::string& decoded) {
    return decoded.find("/../") != std::string::npos || (decoded.size() >= 3 && decoded.compare(decoded.size() - 3, 3, "/..") == 0);
}

// Every byte but [A-Za-z0-9_.~-] escaped, as mod_rewrite's [B] escapes a
// back-reference: the page reads back exactly the path it was given.
std::string escapeAll(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '_' || c == '.' || c == '~' || c == '-') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// A decoded path escaped again for a Location, its slashes kept.
std::string escapePath(const std::string& s) {
    std::string out;
    size_t start = 0;
    for (size_t slash; (slash = s.find('/', start)) != std::string::npos; start = slash + 1) {
        out += escapeAll(s.substr(start, slash - start)) + "/";
    }
    return out + escapeAll(s.substr(start));
}

std::string extensionOf(const std::string& path) {
    size_t slash = path.rfind('/');
    size_t dot = path.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return "";
    }
    return lower(path.substr(dot + 1));
}

bool isFile(const std::string& p, struct stat* st = nullptr) {
    struct stat s;
    if (::stat(p.c_str(), &s) != 0) {
        return false;
    }
    if (st) {
        *st = s;
    }
    return S_ISREG(s.st_mode);
}

bool isDir(const std::string& p) {
    struct stat s;
    return ::stat(p.c_str(), &s) == 0 && S_ISDIR(s.st_mode);
}

std::string httpDate(time_t t) {
    char buf[64];
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return buf;
}

time_t parseHttpDate(const std::string& s) {
    struct tm tm{};
    if (!strptime(s.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &tm)) {
        return -1;
    }
    return timegm(&tm);
}

HttpResponsePtr withHeaders(HttpResponsePtr r, const HeaderList& extras) {
    for (auto& [n, v] : extras) {
        if (r->getHeader(n).empty()) {
            r->addHeader(n, v);
        }
    }
    return r;
}

HttpResponsePtr status(int code, const HeaderList& extras, const std::string& message = "") {
    auto r = errorResponse(code, message.empty() ? std::to_string(code) : message);
    return withHeaders(r, extras);
}

/////////////////////////////////////////////////////////////////////////////
// Static files, cached as etc/apache2.site caches them: a file asked for
// with ?ref= (its own version) for a year as immutable; another script,
// stylesheet, image or font for ten minutes; anything else revalidated.

bool hasRef(const std::string& query) {
    static const std::regex ref("(^|&)ref=[^&]");
    return std::regex_search(query, ref);
}

bool isStaticAsset(const std::string& ext) {
    static const std::regex assets("^(m?js|css|png|gif|jpe?g|svg|ico|webp|woff2?|ttf|otf|eot)$");
    return std::regex_match(ext, assets);
}

// The types etc/apache2.site gives by extension (AddType), with utf-8 named
// where it adds that (AddCharset); drogon's own table differs for some
// (image/vnd.microsoft.icon for .ico).  Empty for the rest.
std::string siteType(const std::string& ext) {
    static const std::unordered_map<std::string, std::string> types = {
        { "xml", "text/xml" }, { "json", "application/json" }, { "rss", "application/rss+xml" }, { "map", "application/json" },
        { "js", "text/javascript" }, { "mjs", "text/javascript" }, { "webmanifest", "application/manifest+json" },
        { "appcache", "text/cache-manifest" }, { "f4a", "audio/mp4" }, { "f4b", "audio/mp4" }, { "m4a", "audio/mp4" },
        { "oga", "audio/ogg" }, { "ogg", "audio/ogg" }, { "spx", "audio/ogg" }, { "mp4", "video/mp4" }, { "mp4v", "video/mp4" },
        { "mpg4", "video/mp4" }, { "ogv", "video/ogg" }, { "webm", "video/webm" }, { "flv", "video/x-flv" }, { "png", "image/png" },
        { "svg", "image/svg+xml" }, { "svgz", "image/svg+xml" }, { "cur", "image/x-icon" }, { "ico", "image/x-icon" },
        { "webp", "image/webp" }, { "eot", "application/vnd.ms-fontobject" }, { "woff", "font/woff" }, { "woff2", "font/woff2" },
        { "ttf", "font/ttf" }, { "ttc", "font/collection" }, { "otf", "font/otf" }, { "vtt", "text/vtt" },
    };
    static const std::unordered_set<std::string> utf8 = { "appcache", "atom", "css", "js", "json", "manifest", "map",
                                                           "mjs", "rdf", "rss", "svg", "vtt", "webmanifest", "xml" };
    auto it = types.find(ext);
    std::string t = it == types.end() ? "" : it->second;
    if (!t.empty() && utf8.count(ext)) {
        t += "; charset=utf-8";
    }
    return t;
}

void serveFile(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>& cb, const std::string& path,
               const std::string& query, const struct stat& st, HeaderList extras) {
    setAnswerFile(req, path);
    std::string ext = extensionOf(path);
    if (hasRef(query)) {
        extras.emplace_back("Cache-Control", "max-age=31536000, immutable");
    } else if (isStaticAsset(ext)) {
        extras.emplace_back("Cache-Control", "max-age=600");
    } else {
        extras.emplace_back("Cache-Control", "max-age=0");
        extras.emplace_back("Expires", httpDate(time(nullptr)));
    }
#ifdef __APPLE__
    long long usec = (long long)st.st_mtimespec.tv_sec * 1000000 + st.st_mtimespec.tv_nsec / 1000;
#else
    long long usec = (long long)st.st_mtim.tv_sec * 1000000 + st.st_mtim.tv_nsec / 1000;
#endif
    char etag[64];
    snprintf(etag, sizeof(etag), "\"%llx-%llx\"", (long long)st.st_size, usec);
    extras.emplace_back("ETag", etag);
    extras.emplace_back("Last-Modified", httpDate(st.st_mtime));
    extras.emplace_back("Accept-Ranges", "bytes");

    // Revalidation: the ETag, or failing that the date.
    std::string inm = req->getHeader("if-none-match");
    bool notModified = false;
    if (!inm.empty()) {
        // A compressed response's ETag comes back with "-gzip".
        std::string bare = etag;
        notModified = inm == "*" || inm.find(bare) != std::string::npos ||
                      inm.find(bare.substr(0, bare.size() - 1) + "-gzip\"") != std::string::npos;
    } else {
        std::string ims = req->getHeader("if-modified-since");
        time_t t = ims.empty() ? -1 : parseHttpDate(ims);
        notModified = t >= 0 && t >= st.st_mtime;
    }
    if (notModified) {
        auto r = HttpResponse::newHttpResponse();
        r->setStatusCode(k304NotModified);
        r->setContentTypeString("");
        cb(withHeaders(r, extras));
        return;
    }

    // One byte range, as a player seeks; anything else gets the whole file.
    std::string range = req->getHeader("range");
    size_t size = (size_t)st.st_size;
    if (startsWith(range, "bytes=") && range.find(',') == std::string::npos) {
        std::string spec = range.substr(6);
        size_t dash = spec.find('-');
        if (dash != std::string::npos) {
            long long first, last;
            if (dash == 0) {
                long long n = std::atoll(spec.c_str() + 1);
                first = std::max(0LL, (long long)size - n);
                last = (long long)size - 1;
            } else {
                first = std::atoll(spec.substr(0, dash).c_str());
                last = dash + 1 < spec.size() ? std::atoll(spec.c_str() + dash + 1) : (long long)size - 1;
            }
            if (first >= (long long)size || first > last) {
                auto r = status(416, extras, "Range Not Satisfiable");
                r->addHeader("Content-Range", "bytes */" + std::to_string(size));
                cb(r);
                return;
            }
            last = std::min(last, (long long)size - 1);
            auto r = HttpResponse::newFileResponse(path, (size_t)first, (size_t)(last - first + 1), true);
            if (std::string t = siteType(ext); !t.empty()) {
                r->setContentTypeString(t);
            }
            cb(withHeaders(r, extras));
            return;
        }
    }
    auto r = HttpResponse::newFileResponse(path);
    if (std::string t = siteType(ext); !t.empty()) {
        r->setContentTypeString(t);
    }
    // mod_deflate's types go out gzipped to a client that takes it, with
    // the file's own ETag.  Not a range: that is of the file as it is.
    if (compressibleType(r->contentTypeString())) {
        extras.emplace_back("Vary", "Accept-Encoding");
        if (!req->isHead() && acceptsGzip(req->getHeader("accept-encoding"))) {
            if (auto gz = gzippedFile(path, st)) {
                auto c = HttpResponse::newHttpResponse();
                c->setContentTypeString(r->contentTypeString());
                c->setBody(*gz);
                c->addHeader("Content-Encoding", "gzip");
                c->setAllowCompression(false);
                cb(withHeaders(c, extras));
                return;
            }
        }
    }
    r->setAllowCompression(false);
    cb(withHeaders(r, extras));
}

/////////////////////////////////////////////////////////////////////////////
// Upstreams, each request on a worker thread of its own

bool startWorker(std::function<void(const HttpResponsePtr&)>& cb, const HeaderList& extras, std::function<void()> work) {
    if (upstreamThreads.fetch_add(1) >= MAX_UPSTREAM_THREADS) {
        upstreamThreads.fetch_sub(1);
        cb(status(503, extras, "Service Unavailable: too many requests in progress"));
        return false;
    }
    std::thread([work = std::move(work)]() {
        work();
        upstreamThreads.fetch_sub(1);
    }).detach();
    return true;
}

std::string hostOnly(const std::string& host) {
    if (!host.empty() && host[0] == '[') {
        size_t close = host.find(']');
        return host.substr(0, close == std::string::npos ? std::string::npos : close + 1);
    }
    size_t colon = host.find(':');
    return host.substr(0, colon);
}

// A .php script, as Apache's proxy_fcgi hands it to php-fpm.
// A request's CGI environment, as Apache gives a script one.
HeaderList cgiParams(const HttpRequestPtr& req, const std::string& script, const std::string& scriptName,
                     const std::string& pathInfo, const std::string& queryString) {
    HeaderList params;
    std::string raw = req->getOriginalPath();
    std::string q = req->query();
    params.emplace_back("GATEWAY_INTERFACE", "CGI/1.1");
    params.emplace_back("SERVER_SOFTWARE", "fpp-frontdoor");
    params.emplace_back("SERVER_PROTOCOL", req->versionString());
    params.emplace_back("REQUEST_METHOD", req->isHead() ? std::string("HEAD") : std::string(req->methodString()));
    params.emplace_back("REQUEST_URI", raw + (q.empty() ? "" : "?" + q));
    params.emplace_back("QUERY_STRING", queryString);
    params.emplace_back("SCRIPT_FILENAME", script);
    params.emplace_back("SCRIPT_NAME", scriptName);
    if (!pathInfo.empty()) {
        params.emplace_back("PATH_INFO", pathInfo);
        params.emplace_back("PATH_TRANSLATED", cfg.www + pathInfo);
    }
    params.emplace_back("DOCUMENT_ROOT", cfg.www);
    params.emplace_back("CONTEXT_DOCUMENT_ROOT", cfg.www);
    params.emplace_back("REQUEST_SCHEME", "http");
    params.emplace_back("REDIRECT_STATUS", "200");
    params.emplace_back("SERVER_NAME", hostOnly(req->getHeader("host")));
    params.emplace_back("SERVER_ADDR", req->localAddr().toIp());
    params.emplace_back("SERVER_PORT", std::to_string(req->localAddr().toPort()));
    params.emplace_back("REMOTE_ADDR", req->peerAddr().toIp());
    params.emplace_back("REMOTE_PORT", std::to_string(req->peerAddr().toPort()));
    auto body = req->body();
    std::string ct = req->getHeader("content-type");
    if (!ct.empty()) {
        params.emplace_back("CONTENT_TYPE", ct);
    }
    if (!body.empty() || req->method() == Post || req->method() == Put || req->method() == Patch) {
        params.emplace_back("CONTENT_LENGTH", std::to_string(body.size()));
    }
    for (auto& [name, value] : req->headers()) {
        if (name == "content-type" || name == "content-length" || name == "proxy") {
            continue; // Proxy: httpoxy
        }
        std::string n = "HTTP_";
        for (char c : name) {
            n.push_back(c == '-' ? '_' : (char)std::toupper((unsigned char)c));
        }
        params.emplace_back(n, value);
    }
    // Cookie is parsed apart by drogon; PHP wants the header.
    if (!req->cookies().empty() && req->getHeader("cookie").empty()) {
        std::string c;
        for (auto& [k, v] : req->cookies()) {
            c += (c.empty() ? "" : "; ") + k + "=" + v;
        }
        params.emplace_back("HTTP_COOKIE", c);
    }
    return params;
}

void runPhp(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& script,
            const std::string& scriptName, const std::string& pathInfo, const std::string& queryString, HeaderList extras) {
    setAnswerFile(req, script);
    HeaderList params = cgiParams(req, script, scriptName, pathInfo, queryString);
    if (!cfg.phpKey.empty()) {
        params.emplace_back("FPP_FRONTDOOR_KEY", cfg.phpKey);
    }
    bool head = req->isHead();
    // Relay gives an answer with no lifetime of its own max-age=0, as
    // ExpiresDefault does.
    startWorker(cb, extras, [req, cb, params = std::move(params), head, extras = std::move(extras)]() mutable {
        Relay relay(cb, head, extras);
        relay.acceptEncoding(req->getHeader("accept-encoding"));
        relay.fromScript();
        Timeouts t;
        t.connectMs = 5000;
        t.idleMs = 1200 * 1000; // ProxyTimeout 1200, for long-running scripts
        relayFastCGI(cfg.php, t, params, req->body(), relay);
    });
}

// PHP's whole answer to a GET of its API, with this query, for the front door
// itself.  Blocks.
HttpResponsePtr askPhpApi(const HttpRequestPtr& req, const std::string& queryString) {
    HeaderList params = cgiParams(req, cfg.www + "/api/index.php", "/api/index.php", "", queryString);
    if (!cfg.phpKey.empty()) {
        params.emplace_back("FPP_FRONTDOOR_KEY", cfg.phpKey);
    }
    HttpResponsePtr answer;
    {
        Relay relay([&answer](const HttpResponsePtr& r) { answer = r; }, false, {});
        relay.whole();
        relay.fromScript();
        Timeouts t;
        t.idleMs = 60000;
        relayFastCGI(cfg.php, t, params, "", relay);
    }
    return answer;
}

// /git/: the player's own fpp checkout over git's smart HTTP, read-only, by
// git-http-backend run through scripts/git-http-backend-wrapper (as root:
// the checkout is root's), as Apache's ScriptAlias /git/ runs it.
void runGit(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& pathInfo,
            const std::string& query, HeaderList extras) {
    std::string tree = cfg.www.substr(0, cfg.www.rfind('/'));
    std::string wrapper = tree + "/scripts/git-http-backend-wrapper";
    HeaderList env = cgiParams(req, wrapper, "/git", pathInfo, query);
    env.emplace_back("GIT_PROJECT_ROOT", tree + "/.git");
    env.emplace_back("GIT_HTTP_EXPORT_ALL", "1");
    env.emplace_back("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
    bool head = req->isHead();
    startWorker(cb, extras, [req, cb, env = std::move(env), wrapper, head, extras = std::move(extras)]() mutable {
        Relay relay(cb, head, extras);
        relay.acceptEncoding(req->getHeader("accept-encoding"));
        relay.fromScript();
        Timeouts t;
        t.idleMs = 1200 * 1000;
        relayCgi(wrapper, t, env, req->body(), relay);
    });
}

// One of fppd's routes (or another local HTTP helper), passed as asked.
// proxied: a request /proxy/ passes on to another device, with the headers
// Apache's <Directory "/opt/fpp/www/proxy"> changes.
void runHttp(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& host, int port,
             const std::string& target, Timeouts t, HeaderList extras, bool proxied = false) {
    setAnswerFile(req, target);
    HeaderList headers;
    for (auto& [name, value] : req->headers()) {
        if (name == "connection" || name == "keep-alive" || name == "transfer-encoding" || name == "te" ||
            name == "upgrade" || name == "proxy-connection" || name == "content-length" || name == "host" ||
            name == "x-forwarded-for" || name == "x-forwarded-host") {
            continue;
        }
        if (proxied && (name == "origin" || name == "x-fpp-proxied")) {
            continue;
        }
        headers.emplace_back(name, value);
    }
    std::string peer = req->peerAddr().toIp();
    bool loopback = startsWith(peer, "127.") || peer == "::1";
    if (proxied) {
        // The cross-site gate has judged this request already; its Origin
        // (this player) would not match the next player's Host, whose gate
        // would refuse it.  X-FPP-Proxied takes the local exemptions away
        // from a request proxied back to this player's own address, except
        // for a client that is itself on loopback (a kiosk browser), whose
        // own mark, if it sent one, is passed on.
        if (!loopback) {
            headers.emplace_back("X-FPP-Proxied", "1");
        } else if (!req->getHeader("x-fpp-proxied").empty()) {
            headers.emplace_back("X-FPP-Proxied", req->getHeader("x-fpp-proxied"));
        }
    }
    std::string cookies;
    for (auto& [k, v] : req->cookies()) {
        cookies += (cookies.empty() ? "" : "; ") + k + "=" + v;
    }
    if (!cookies.empty() && req->getHeader("cookie").empty()) {
        headers.emplace_back("Cookie", cookies);
    }
    headers.emplace_back("Host", port == 80 && proxied ? host : host + ":" + std::to_string(port));
    std::string xff = req->getHeader("x-forwarded-for");
    headers.emplace_back("X-Forwarded-For", xff.empty() ? peer : xff + ", " + peer);
    if (!req->getHeader("host").empty()) {
        headers.emplace_back("X-Forwarded-Host", req->getHeader("host"));
    }
    Endpoint ep;
    ep.host = host;
    ep.port = port;
    // drogon routes a HEAD as a GET; the upstream is asked for a HEAD.
    bool head = req->isHead();
    std::string method = head ? std::string("HEAD") : std::string(req->methodString());
    bool inflate = proxied && req->getHeader("accept-encoding").find("gzip") == std::string::npos;
    startWorker(cb, extras, [req, cb, ep, t, method, target, headers = std::move(headers), head, extras = std::move(extras), proxied, inflate]() mutable {
        Relay relay(cb, head, extras);
        relay.acceptEncoding(req->getHeader("accept-encoding"));
        if (proxied) {
            relay.passThrough(inflate);
        }
        relayHttp(ep, t, method, target, headers, req->body(), relay);
    });
}

/////////////////////////////////////////////////////////////////////////////
// Mapping a path to the files under www

// The file a request names: itself, a directory's index, or a .php script
// with PATH_INFO after it.
void serveFromWww(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& urlPath,
                  const std::string& query, HeaderList extras) {
    // A ".." made of %2F never names a file: no climbing out of www.
    if (hasDotDot(urlPath)) {
        cb(status(404, extras, "Not Found"));
        return;
    }
    std::string fs = cfg.www + urlPath;
    // www/virtualdisplay_assets is a link to /home/fpp/media/... in git,
    // which only the appliance has: the folder is the media folder's.
    if (urlPath == "/virtualdisplay_assets" || startsWith(urlPath, "/virtualdisplay_assets/")) {
        fs = cfg.media + urlPath;
    }
    struct stat st;
    if (isDir(fs)) {
        if (urlPath.empty() || urlPath.back() != '/') {
            // DirectorySlash
            auto r = HttpResponse::newRedirectionResponse(escapePath(urlPath) + "/" + (query.empty() ? "" : "?" + query),
                                                          k301MovedPermanently);
            cb(withHeaders(r, extras));
            return;
        }
        for (const char* index : { "index.html", "index.php", "index.htm" }) {
            std::string f = fs + index;
            if (isFile(f, &st)) {
                if (extensionOf(f) == "php") {
                    runPhp(req, std::move(cb), f, urlPath + index, "", query, std::move(extras));
                } else {
                    serveFile(req, cb, f, query, st, std::move(extras));
                }
                return;
            }
        }
        cb(status(403, extras, "Forbidden"));
        return;
    }
    if (isFile(fs, &st)) {
        if (extensionOf(fs) == "php") {
            runPhp(req, std::move(cb), fs, urlPath, "", query, std::move(extras));
        } else {
            serveFile(req, cb, fs, query, st, std::move(extras));
        }
        return;
    }
    // /page.php/more: the script, with PATH_INFO.
    for (size_t pos = urlPath.find(".php/"); pos != std::string::npos; pos = urlPath.find(".php/", pos + 1)) {
        std::string script = urlPath.substr(0, pos + 4);
        if (isFile(cfg.www + script)) {
            runPhp(req, std::move(cb), cfg.www + script, script, urlPath.substr(pos + 4), query, std::move(extras));
            return;
        }
    }
    cb(status(404, extras, "Not Found"));
}

HeaderList corsAll() {
    return { { "Access-Control-Allow-Origin", "*" },
             { "Access-Control-Allow-Methods", "GET,POST,OPTIONS,DELETE,PUT" },
             { "Access-Control-Allow-Headers", "Content-Type" } };
}

// /api: what is a file is served as one; fppd's routes go to fppd; the rest
// is the PHP API's router (api/index.php?uri=...).
void routeApi(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& decoded,
              const std::string& raw, const std::string& query, HeaderList extras) {
    if (isFile(cfg.media + "/config/api-cross-origin")) {
        for (auto& h : corsAll()) {
            extras.push_back(h);
        }
    }
    // A CORS preflight is answered here, with no body.
    if (req->method() == Options && !req->getHeader("access-control-request-method").empty()) {
        auto r = HttpResponse::newHttpResponse();
        r->setStatusCode(k204NoContent);
        r->setContentTypeString("");
        cb(withHeaders(r, extras));
        return;
    }
    if (decoded == "/api") {
        cb(withHeaders(HttpResponse::newRedirectionResponse("/api/" + (query.empty() ? "" : "?" + query), k301MovedPermanently), extras));
        return;
    }
    // As in etc/apache2.site, the files under www/api are not served as
    // such: all but the four named below go to the router, so its
    // controllers cannot be run directly.
    std::string rel = decoded.substr(5);
    std::string rawRel = raw.size() > 5 ? raw.substr(5) : "";
    // What fppd is sent.  Apache's rules hand on their match, the decoded
    // path escaped again as mod_rewrite escapes it, so what is routed is what
    // fppd gets.  Only overlays and models are passed as the client escaped
    // them (a "%2B" in a model name stays one, not a "+" fppd reads as a
    // space); their raw path can only differ by escapes that stay inside
    // overlays/ or models.
    std::string fppdRel = escapeUriPath(rel);
    std::string q = query.empty() ? "" : "?" + query;

    // fppd's own routes, as they were asked (still encoded).  /fppd/ is the
    // status polled every second or two: a short limit, so a wedged fppd
    // does not hold the UI (Apache gives it 10 s too).  (Apache checks that
    // no file has the name before fppd/plugin/; www/api has no fppd/.)
    Timeouts fppd;
    fppd.connectMs = 5000;
    fppd.idleMs = 60000;
    if (startsWith(rel, "fppd/") && !startsWith(rel, "fppd/plugin/")) {
        fppd.idleMs = 10000;
        runHttp(req, std::move(cb), cfg.fppdHost, cfg.fppdPort, "/" + fppdRel + q, fppd, std::move(extras));
        return;
    }
    for (const char* prefix : { "fppd/plugin/", "overlays/", "models", "command", "player", "gpio", "variables", "aes67", "opusrtp" }) {
        if (startsWith(rel, prefix)) {
            bool asSent = startsWith(rel, "overlays/") || startsWith(rel, "models");
            runHttp(req, std::move(cb), cfg.fppdHost, cfg.fppdPort, "/" + (asSent ? rawRel : fppdRel) + q, fppd, std::move(extras));
            return;
        }
    }
    // fppd's internal routes are refused whatever their case ([NC] in
    // Apache): fppd's router ignores case, so /Internal/ reaches them too.
    std::string relLower = lower(rel);
    if (relLower == "plugin-apis/internal" || startsWith(relLower, "plugin-apis/internal/")) {
        cb(status(403, extras, "Forbidden"));
        return;
    }
    if (startsWith(rel, "plugin-apis/")) {
        runHttp(req, std::move(cb), cfg.fppdHost, cfg.fppdPort, "/" + fppdRel.substr(12) + q, fppd, std::move(extras));
        return;
    }
    if (relLower == "help" || startsWith(relLower, "help/")) {
        cb(withHeaders(HttpResponse::newRedirectionResponse("/api/", k301MovedPermanently), extras));
        return;
    }
    if (relLower == "index.php" || relLower == "api.php" || relLower == "api.html" || relLower == "endpoints.json") {
        serveFromWww(req, std::move(cb), decoded, query, std::move(extras));
        return;
    }
    std::string script = cfg.www + "/api/index.php";
    // ^$ -> index.php?uri=/ replaces the query; the rest keeps it (QSA).
    std::string qs = rel.empty() ? "uri=/" : "uri=" + escapeAll("/" + rel) + (query.empty() ? "" : "&" + query);
    if (rel == "system/status" && req->method() == Get && !req->isHead() && hostStatusAnswers(query)) {
        auto first = cb;
        startWorker(first, extras, [req, cb = std::move(cb), script, query, qs, extras]() mutable {
            if (!answerHostStatus(req, query, cb, extras)) {
                runPhp(req, std::move(cb), script, "/api/index.php", "", qs, std::move(extras));
            }
        });
        return;
    }
    runPhp(req, std::move(cb), script, "/api/index.php", "", qs, std::move(extras));
}

// Another device's pages and API, under /proxy/<host>/.  A WebSocket is
// passed on by WsProxy, which asks routeProxy() the same way.
void routeProxied(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, const std::string& decoded,
                  const std::string& query, HeaderList extras) {
    ProxyRequest pr;
    pr.rawPath = req->getOriginalPath();
    pr.path = decoded;
    pr.query = query;
    pr.method = req->isHead() ? std::string("HEAD") : std::string(req->methodString());
    pr.header = [req](const std::string& n) { return req->getHeader(n); };
    ProxyRoute r = routeProxy(pr, cfg.media);
    switch (r.kind) {
    case ProxyRoute::Forbidden:
        cb(status(403, extras, "Forbidden"));
        return;
    case ProxyRoute::Redirect: {
        // Apache sends the whole URL.
        std::string loc = r.location;
        if (!loc.empty() && loc[0] == '/' && !req->getHeader("host").empty()) {
            loc = "http://" + req->getHeader("host") + loc;
        }
        cb(withHeaders(HttpResponse::newRedirectionResponse(loc, (HttpStatusCode)r.status), extras));
        return;
    }
    case ProxyRoute::Http: {
        Timeouts t;
        // Another device: one that is off the network says so in seconds,
        // not after Apache's 20 minutes.  A slow answer may still take
        // as long as ProxyTimeout.
        t.connectMs = 10000;
        t.idleMs = 1200 * 1000;
        runHttp(req, std::move(cb), r.host, r.port, r.target, t, std::move(extras), true);
        return;
    }
    case ProxyRoute::WebSocket:
        // Upgrade headers drogon did not take as a WebSocket (HTTP/1.0).
        cb(status(400, extras, "Bad Request"));
        return;
    case ProxyRoute::None:
        break;
    }
    serveFromWww(req, std::move(cb), decoded, query, std::move(extras));
}

// /server-status, where Apache's mod_status page was (the Troubleshooting
// page's Webserver tab fetches it from the player itself): local clients
// only.  ?auto is the machine-readable form.
void serverStatus(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb, HeaderList extras) {
    long up = (long)(time(nullptr) - startedAt);
    std::string host = req->getHeader("host").substr(0, req->getHeader("host").find(':'));
    std::vector<std::pair<std::string, std::string>> rows = {
        { "Server", "fpp-frontdoor" },
        { "Uptime", std::to_string(up) },
        { "Total Accesses", std::to_string(requestsServed.load()) },
        { "Upstream Requests", std::to_string(upstreamThreads.load()) },
        { "Upstream Limit", std::to_string(MAX_UPSTREAM_THREADS) },
        { "WebSockets", std::to_string(openWebSockets()) },
        { "HTTP Threads", std::to_string(cfg.threads) },
        { "PHP", cfg.php.describe() },
        { "fppd", cfg.fppdHost + ":" + std::to_string(cfg.fppdPort) },
    };
    if (supervising()) {
        rows.push_back({ "fppd State", supervisorState() });
        rows.push_back({ "fppd Restarts", std::to_string(fppdRestarts()) });
    }
    auto r = HttpResponse::newHttpResponse();
    std::string body;
    if (req->query().find("auto") != std::string::npos) {
        for (auto& [k, v] : rows) {
            body += k + ": " + v + "\n";
        }
        r->setContentTypeString("text/plain; charset=utf-8");
    } else {
        auto esc = [](const std::string& s) {
            std::string o;
            for (char c : s) {
                o += c == '<' ? "&lt;" : c == '>' ? "&gt;" : c == '&' ? "&amp;" : std::string(1, c);
            }
            return o;
        };
        body = "<!DOCTYPE html>\n<html><head><title>Front Door Status</title></head><body>\n<h1>fpp-frontdoor Status for " + esc(host) +
               "</h1>\n<dl>\n";
        for (auto& [k, v] : rows) {
            body += "<dt>" + esc(k) + "</dt><dd>" + esc(v) + "</dd>\n";
        }
        body += "</dl>\n</body></html>\n";
        r->setContentTypeString("text/html; charset=utf-8");
    }
    r->setBody(body);
    r->addHeader("Cache-Control", "no-cache");
    cb(withHeaders(r, extras));
}

void route(const HttpRequestPtr& req, std::function<void(const HttpResponsePtr&)>&& cb) {
    ++requestsServed;
    std::string raw;
    std::string decoded;
    std::string query = req->query();
    HeaderList extras{ { "X-Content-Type-Options", "nosniff" } };
    // Climbing above the root is refused, as Apache does.
    if (!normalizePath(req->getOriginalPath(), raw, decoded) || decoded.find('\0') != std::string::npos) {
        cb(status(400, extras, "Bad Request"));
        return;
    }
    if (refusedCrossSite(req, decoded)) {
        cb(status(403, extras, "Forbidden"));
        return;
    }

    if (decoded == "/server-status") {
        std::string peer = req->getPeerAddr().toIp();
        bool local = (startsWith(peer, "127.") || peer == "::1") && req->getHeader("x-fpp-proxied").empty();
        if (!local) {
            cb(status(403, extras, "Forbidden"));
            return;
        }
        serverStatus(req, std::move(cb), std::move(extras));
        return;
    }

    switch (checkAccess(req, decoded)) {
    case Access::Granted:
        break;
    case Access::Forbidden:
        cb(status(403, extras, "Forbidden"));
        return;
    case Access::NeedPassword: {
        auto r = status(401, extras, "Unauthorized");
        r->addHeader("WWW-Authenticate", "Basic realm=\"Falcon Player\"");
        cb(r);
        return;
    }
    }

    // When the front door runs fppd (--run-fppd), it starts and stops it; PHP
    // would ask systemd or launchd, which do not.  A quick restart is fppd
    // restarting itself, which PHP asks it for as before.
    if (supervising() && (req->method() == Get || req->method() == Post) && startsWith(decoded, "/api/system/fppd/")) {
        std::string what = decoded.substr(strlen("/api/system/fppd/"));
        bool quick = false;
        for (auto& [k, v] : req->getParameters()) {
            if (k == "quick") {
                std::string q = lower(v);
                quick = q == "1" || q == "true" || q == "on" || q == "yes";
            }
        }
        if (what == "start" || what == "stop" || (what == "restart" && !quick)) {
            startWorker(cb, extras, [what, cb, extras]() {
                std::string result = "OK";
                if (what == "start") {
                    result = fppdStart() ? "OK" : "Already Running";
                } else if (what == "stop") {
                    fppdStop();
                } else {
                    fppdRestart();
                }
                auto r = HttpResponse::newHttpResponse();
                r->setContentTypeString("application/json");
                r->setBody("{\"status\":\"" + result + "\"}");
                r->addHeader("Cache-Control", "max-age=0");
                cb(withHeaders(r, extras));
            });
            return;
        }
    }

    // Files anyone with the file API can write (linked in from the media
    // directory): never run as PHP, and sandboxed in the browser.
    if (startsWith(decoded, "/virtualdisplay_assets/")) {
        static const std::regex script("\\.(ph(ar|p[0-9]?|t|tml)|phps)$");
        setSandboxed(req);
        if (std::regex_search(decoded, script)) {
            cb(status(403, extras, "Forbidden"));
            return;
        }
    }

    // The HTTP virtual displays stream to the page (SSE) from helpers of
    // their own.
    for (auto& [prefix, port] : std::initializer_list<std::pair<const char*, int>>{ { "/api/http-virtual-display-3d/", 32329 },
                                                                                     { "/api/http-virtual-display/", 32328 } }) {
        if (startsWith(decoded, prefix)) {
            Timeouts t;
            t.idleMs = 1200 * 1000;
            size_t cut = strlen(prefix) - 1;
            runHttp(req, std::move(cb), "127.0.0.1", port, escapeUriPath(decoded.substr(cut)) + (query.empty() ? "" : "?" + query), t, std::move(extras));
            return;
        }
    }

    if (startsWith(decoded, "/proxy/")) {
        routeProxied(req, std::move(cb), decoded, query, std::move(extras));
        return;
    }

    if (startsWith(decoded, "/git/")) {
        runGit(req, std::move(cb), decoded.substr(4), query, std::move(extras));
        return;
    }

    // A plugin's scripts, stylesheets and images, from its own directory.
    static const std::regex pluginAsset("^/(js|css|images)/plugin/([^/]+)/(.+)$", std::regex::icase);
    std::smatch m;
    if (std::regex_match(decoded, m, pluginAsset)) {
        extras.emplace_back("Access-Control-Allow-Origin", "*");
        extras.emplace_back("Access-Control-Allow-Methods", "GET,POST,OPTIONS,DELETE,PUT");
        std::string qs = "plugin=" + escapeAll(m[2].str()) + "&file=" + escapeAll(m[3].str()) + "&nopage=1" +
                         (query.empty() ? "" : "&" + query);
        runPhp(req, std::move(cb), cfg.www + "/plugin.php", "/plugin.php", "", qs, std::move(extras));
        return;
    }

    // The WLED-compatible JSON API and its Windows sibling.
    static const std::regex jsonAlias("^/json/(info|state|eff|pal|palx|nodes|live)/?$");
    if (startsWith(decoded, "/json")) {
        for (auto& h : corsAll()) {
            extras.push_back(h);
        }
        if (std::regex_match(decoded, m, jsonAlias)) {
            std::string sn = "/json/" + m[1].str() + "/index.php";
            runPhp(req, std::move(cb), cfg.www + sn, sn, "", query, std::move(extras));
            return;
        }
        if (decoded == "/json" || decoded == "/json/") {
            runPhp(req, std::move(cb), cfg.www + "/json/index.php", "/json/index.php", "", query, std::move(extras));
            return;
        }
    }
    if (decoded == "/win" || decoded == "/win/") {
        extras.emplace_back("Access-Control-Allow-Origin", "*");
        runPhp(req, std::move(cb), cfg.www + "/win/index.php", "/win/index.php", "", query, std::move(extras));
        return;
    }

    if (decoded == "/api" || startsWith(decoded, "/api/")) {
        routeApi(req, std::move(cb), decoded, raw, query, std::move(extras));
        return;
    }
    // The WLED app's web view (User-Agent wled-native/<n>), or ?wled=1, gets
    // the WLED-styled overlay page instead of the FPP UI.
    if (decoded == "/" || decoded == "/index.php") {
        static const std::regex wledParam("(^|&)wled=1(&|$)");
        if (lower(req->getHeader("user-agent")).find("wled-native") != std::string::npos || std::regex_search(query, wledParam)) {
            std::string host = req->getHeader("host");
            auto r = HttpResponse::newRedirectionResponse(host.empty() ? "/wled/" : "http://" + host + "/wled/", k302Found);
            cb(withHeaders(r, extras));
            return;
        }
    }
    serveFromWww(req, std::move(cb), decoded, query, std::move(extras));
}

void usage(const char* argv0) {
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --www DIR        the UI's files (default /opt/fpp/www)\n"
            "  --media DIR      the media directory (default /home/fpp/media)\n"
            "  --listen ADDR    address to listen on (default 0.0.0.0)\n"
            "  --port N         port to listen on (default: the HTTPPort setting, normally 80)\n"
            "  --php ENDPOINT   FastCGI PHP: unix:/path or host:port (default unix:/run/php/php8.4-fpm.sock)\n"
            "  --fppd HOST:PORT fppd's API (default 127.0.0.1:32322)\n"
            "  --threads N      HTTP threads (default 4)\n"
            "  --error-log FILE PHP's messages (default MEDIA/logs/apache2-error.log, where Apache puts them)\n"
            "  --run-fppd PATH  start fppd (PATH) and keep it running, as the desktop app does; the\n"
            "                   UI's Start/Stop/Restart FPPD then come here\n"
            "  --fppd-arg ARG   an argument for that fppd (repeat for more)\n"
            "\n"
            "  --desktop        FPP as this user's program, without Apache, systemd or root: FPP's\n"
            "                   files beside the front door, the media folder below (made if new),\n"
            "                   and its own php-fpm and fppd.  Other computers are refused unless\n"
            "                   --allow-remote.  The port is the one this media folder used last,\n"
            "                   else 80, else 8080 and up, and is saved as HTTPPort.  macOS lets a\n"
            "                   user listen on 80 only on all addresses, which is why they are.\n"
            "  --tree DIR       FPP's files (default: the directory above this program's)\n"
            "  --php-fpm PATH   php-fpm (default: found on the PATH or in Homebrew)\n"
            "  --no-fppd        do not run fppd (it is run some other way)\n"
            "  --allow-remote   answer other computers too\n"
            "  --open           open the UI in the browser once listening\n"
            "  --exit-with-parent  stop (and stop fppd) when the program that started this one\n"
            "                   ends, however it ends: for an app that runs the front door\n"
            "  (with --desktop, --media defaults to " "~/Library/Application Support/FPP on macOS, else\n"
            "   $XDG_DATA_HOME/fpp)\n",
            argv0);
}

} // namespace

int main(int argc, char** argv) {
    bool desktop = false;
    bool noFppd = false;
    bool allowRemote = false;
    bool openUi = false;
    pid_t parent = 0; // --exit-with-parent: the program that started us
    bool mediaGiven = false;
    bool phpGiven = false;
    bool listenGiven = false;
    DesktopOptions desktopOptions;
    desktopOptions.argv0 = argv[0];
    std::string cspFile; // the desktop's own; else the one beside the site config
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage(argv[0]);
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--www") {
            cfg.www = next();
        } else if (a == "--media") {
            cfg.media = next();
            mediaGiven = true;
        } else if (a == "--listen") {
            cfg.listen = next();
            listenGiven = true;
        } else if (a == "--port") {
            cfg.port = std::atoi(next().c_str());
        } else if (a == "--php") {
            cfg.php = Endpoint::parse(next());
            phpGiven = true;
        } else if (a == "--fppd") {
            Endpoint e = Endpoint::parse(next());
            cfg.fppdHost = e.host;
            cfg.fppdPort = e.port;
        } else if (a == "--threads") {
            cfg.threads = std::atoi(next().c_str());
        } else if (a == "--error-log") {
            cfg.errorLog = next();
        } else if (a == "--run-fppd") {
            cfg.runFppd.program = next();
        } else if (a == "--fppd-arg") {
            cfg.runFppd.args.push_back(next());
        } else if (a == "--desktop") {
            desktop = true;
        } else if (a == "--tree") {
            desktopOptions.tree = next();
        } else if (a == "--php-fpm") {
            desktopOptions.phpFpm = next();
        } else if (a == "--no-fppd") {
            noFppd = true;
        } else if (a == "--allow-remote") {
            allowRemote = true;
        } else if (a == "--open") {
            openUi = true;
        } else if (a == "--exit-with-parent") {
            parent = getppid();
        } else {
            usage(argv[0]);
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
    if (desktop) {
        desktopOptions.media = mediaGiven ? cfg.media : "";
        desktopOptions.port = cfg.port;
        desktopOptions.listen = listenGiven ? cfg.listen : "0.0.0.0";
        desktopOptions.alsoIPv6 = !listenGiven;
        DesktopSetup setup;
        std::string error;
        if (!setUpDesktop(desktopOptions, setup, error)) {
            fprintf(stderr, "fpp-frontdoor: %s\n", error.c_str());
            stopSupervisor();
            return 1;
        }
        cfg.www = setup.www;
        cfg.media = setup.media;
        if (!phpGiven) {
            cfg.php = Endpoint::parse(setup.phpEndpoint);
            cfg.phpKey = setup.phpKey;
        }
        cfg.port = setup.port;
        cspFile = setup.cspFile;
        if (!noFppd && cfg.runFppd.program.empty()) {
            cfg.runFppd.program = setup.fppd;
        }
        if (!listenGiven) {
            cfg.listen = "0.0.0.0";
        }
        // The UI is announced (FPP.app opens the browser on that line) and the
        // port opened only once the PHP just started answers: else the first
        // pages are a bare 503, which a first launch of a new copy, slowed by
        // macOS checking each new program, made last seconds.
        if (!phpGiven && !waitUntilAccepting(cfg.php, 30000)) {
            fprintf(stderr, "fpp-frontdoor: desktop: PHP at %s is not answering after 30 s; starting anyway\n", cfg.php.describe().c_str());
        }
        fprintf(stderr, "fpp-frontdoor: desktop: FPP in %s, media in %s\n", setup.tree.c_str(), setup.media.c_str());
        fprintf(stderr, "fpp-frontdoor: desktop: the UI is at http://localhost%s/%s%s\n",
                cfg.port == 80 ? "" : (":" + std::to_string(cfg.port)).c_str(),
                setup.portNote.empty() ? "" : " -- ", setup.portNote.c_str());
    } else if (cfg.port <= 0) {
        // Where Apache would be: the HTTPPort setting, which FPP's own calls
        // to its API and other players' (from fppd's pings) use too.
        cfg.port = httpPortSetting(cfg.media);
    }
    while (cfg.www.size() > 1 && cfg.www.back() == '/') {
        cfg.www.pop_back();
    }

    setErrorLog(cfg.errorLog.empty() ? cfg.media + "/logs/apache2-error.log" : cfg.errorLog);

    auto& a = app();
    a.addListener(cfg.listen, (uint16_t)cfg.port);
    if (desktop && !listenGiven) {
        // And IPv6: "localhost" is ::1 first in browsers.  (FPP's own calls to
        // its API go to 127.0.0.1.)  On the appliance Apache listens on both.
        a.addListener("::", (uint16_t)cfg.port);
    }
    a.setThreadNum(cfg.threads);
    // Every request comes to route(): drogon's own file serving is off.
    a.setFileTypes({});
    // Nor does it turn "/" into "/index.html" before route() sees it: the
    // directory's index is chosen there, as Apache's DirectoryIndex does.
    a.setHomePage("");
    a.setDefaultHandler(route);
    // The /proxy rules are Apache's own, from the site config beside www.
    setProxySiteConfig(cfg.www.substr(0, cfg.www.rfind('/') + 1) + "etc/apache2.site");
    registerWebSocketProxy(cfg.fppdHost, cfg.fppdPort, cfg.media);
    setCspFile(!cspFile.empty() ? cspFile : cfg.www.substr(0, cfg.www.rfind('/') + 1) + "etc/apache2.csp");
    setMediaDir(cfg.media);
    HostStatusConfig hostStatus;
    hostStatus.www = cfg.www;
    hostStatus.media = cfg.media;
    hostStatus.fppd.host = cfg.fppdHost;
    hostStatus.fppd.port = cfg.fppdPort;
    hostStatus.php = askPhpApi;
    setUpHostStatus(std::move(hostStatus));
    a.registerPreSendingAdvice([](const HttpRequestPtr& req, const HttpResponsePtr& resp) { addSecurityHeaders(req, resp); });
    // Uploads go to PHP whole (media files can be large); bodies above 1 MB
    // wait in a temporary file rather than in memory.
    a.setClientMaxBodySize((size_t)64 * 1024 * 1024 * 1024);
    a.setClientMaxMemoryBodySize(1024 * 1024);
    if (getenv("FPP_DESKTOP")) {
        // Else "uploads" in the current directory, wherever that is
        a.setUploadPath(cfg.media + "/tmp/frontdoor/http");
    }
    a.enableServerHeader(false);
    // Compression is the front door's own (Compress.h), as Apache's.
    a.enableGzip(false);
    a.setLogLevel(trantor::Logger::kWarn);
    fprintf(stderr, "fpp-frontdoor: serving %s on %s:%d, PHP at %s, fppd at %s:%d\n", cfg.www.c_str(), cfg.listen.c_str(),
            cfg.port, cfg.php.describe().c_str(), cfg.fppdHost.c_str(), cfg.fppdPort);
    if (desktop && !allowRemote) {
        // Listening on every address (see --desktop), but a laptop on a
        // public network is not a player on a show LAN: only this computer.
        a.registerSyncAdvice([](const HttpRequestPtr& req) -> HttpResponsePtr {
            std::string peer = req->getPeerAddr().toIp();
            if (startsWith(peer, "127.") || peer == "::1" || startsWith(peer, "::ffff:127.")) {
                return nullptr;
            }
            auto r = HttpResponse::newHttpResponse();
            r->setStatusCode(k403Forbidden);
            r->setContentTypeString("text/plain; charset=utf-8");
            r->setBody("This FPP answers only the computer it runs on.\n");
            return r;
        });
    }
    if (!cfg.runFppd.program.empty()) {
        cfg.runFppd.media = cfg.media;
        startSupervisor(cfg.runFppd);
    }
    if (openUi) {
        a.getLoop()->runAfter(0.5, []() {
            openBrowser("http://localhost" + (cfg.port == 80 ? std::string() : ":" + std::to_string(cfg.port)) + "/");
        });
    }
    if (parent > 1) {
        // The app (FPP.app's menu-bar item) normally stops us with SIGTERM when
        // it quits; if it is killed or crashes instead, we would be left
        // running fppd with nothing on screen to stop it.  An orphan's parent
        // becomes launchd (or init): when it changes, the app is gone.
        a.getLoop()->runEvery(1.0, [parent]() {
            if (getppid() != parent) {
                fprintf(stderr, "fpp-frontdoor: the program that started it has ended; stopping\n");
                app().quit();
            }
        });
    }
#ifdef PLATFORM_WINDOWS
    fpp_on_terminate([]() { app().quit(); });
#endif
    a.run();
    // drogon quits on SIGTERM and SIGINT; fppd goes with the front door.
    stopSupervisor();
    return 0;
}
