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

#include "Relay.h"
#include "Compress.h"

#include <drogon/utils/Utilities.h>

#include <drogon/Cookie.h>

#include <algorithm>
#include <cctype>
#include <future>
#include <memory>

#include <zlib.h>

namespace frontdoor {

// A response still going after this long, or holding this much, is streamed.
static constexpr auto STREAM_AFTER = std::chrono::milliseconds(300);
static constexpr size_t STREAM_ABOVE = 1024 * 1024;

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

static std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) {
        return "";
    }
    size_t e = s.find_last_not_of(" \t\r");
    return s.substr(b, e - b + 1);
}

// "name=value; Path=/; Max-Age=60; HttpOnly" as PHP writes it.  drogon keeps
// one value per header name, so each Set-Cookie becomes one of its cookies.
static void addSetCookie(const drogon::HttpResponsePtr& resp, const std::string& header) {
    size_t semi = header.find(';');
    std::string pair = header.substr(0, semi);
    size_t eq = pair.find('=');
    if (eq == std::string::npos) {
        return;
    }
    drogon::Cookie cookie(trim(pair.substr(0, eq)), trim(pair.substr(eq + 1)));
    cookie.setHttpOnly(false); // drogon's default is on: only as PHP says
    while (semi != std::string::npos) {
        size_t next = header.find(';', semi + 1);
        std::string attr = trim(header.substr(semi + 1, next == std::string::npos ? std::string::npos : next - semi - 1));
        semi = next;
        size_t aeq = attr.find('=');
        std::string name = lower(trim(attr.substr(0, aeq)));
        std::string value = aeq == std::string::npos ? "" : trim(attr.substr(aeq + 1));
        if (name == "path") {
            cookie.setPath(value);
        } else if (name == "domain") {
            cookie.setDomain(value);
        } else if (name == "max-age") {
            cookie.setMaxAge(std::atoi(value.c_str()));
        } else if (name == "httponly") {
            cookie.setHttpOnly(true);
        } else if (name == "secure") {
            cookie.setSecure(true);
        } else if (name == "samesite") {
            std::string v = lower(value);
            cookie.setSameSite(v == "strict" ? drogon::Cookie::SameSite::kStrict : v == "none" ? drogon::Cookie::SameSite::kNone
                                                                                                : drogon::Cookie::SameSite::kLax);
        }
        // Expires: PHP sends Max-Age with it, which a browser prefers.
    }
    resp->addCookie(cookie);
}

Relay::Relay(Callback cb, bool headRequest, HeaderList extras) :
    callback(std::move(cb)),
    head(headRequest),
    extras(std::move(extras)) {
}

struct Relay::Inflater {
    z_stream z{};
    bool ok = false;
    Inflater() { ok = inflateInit2(&z, 16 + MAX_WBITS) == Z_OK; }
    ~Inflater() {
        if (ok) {
            inflateEnd(&z);
        }
    }
};

void Relay::fromScript() {
    scriptAnswer = true;
}

void Relay::acceptEncoding(const std::string& ae) {
    clientAcceptEncoding = ae;
}

// An answer mod_deflate would take: one of its types, not encoded already,
// with a body.
bool Relay::compressible() const {
    if (status < 200 || status == 204 || status == 304 || inflater) {
        return false;
    }
    std::string type;
    for (auto& [name, value] : upstreamHeaders) {
        std::string n = lower(name);
        if (n == "content-encoding" && !trim(value).empty() && lower(trim(value)) != "identity") {
            return false;
        }
        if (n == "content-type") {
            type = value;
        }
    }
    return compressibleType(type);
}

void Relay::passThrough(bool inflate) {
    proxied = true;
    inflateGzip = inflate;
}

Relay::~Relay() {
    if (!answered) {
        fail(502, "The upstream ended without answering");
    }
    if (stream) {
        stream->close();
    }
}

void Relay::applyHeaders(const drogon::HttpResponsePtr& resp) {
    resp->setStatusCode((drogon::HttpStatusCode)status);
    bool haveType = false;
    for (auto& [name, value] : upstreamHeaders) {
        std::string n = lower(name);
        if (n == "content-length" || n == "transfer-encoding" || n == "connection" || n == "keep-alive" ||
            n == "server" || n == "date" || n == "status") {
            continue;
        }
        if (n == "content-encoding" && inflater) {
            continue;
        }
        // The headers the site config unsets on every answer ("Header
        // unset" in etc/apache2.site): what a server and its stack are, and
        // old caching and framing headers that ExpiresDefault and the CSP
        // replace.
        static const char* unset[] = { "expires", "host", "p3p", "pragma", "public-key-pins", "public-key-pins-report-only",
                                       "via", "x-aspnet-version", "x-aspnetmvc-version", "x-frame-options", "x-powered-by",
                                       "x-runtime", "x-version" };
        bool drop = false;
        for (const char* u : unset) {
            drop |= n == u;
        }
        if (drop && status < 300 && !scriptAnswer) {
            continue;
        }
        if (n == "content-type") {
            // AddDefaultCharset utf-8: Apache names the charset of a
            // text/plain or text/html answer that does not.
            std::string t = lower(value);
            bool needsCharset = (t.rfind("text/plain", 0) == 0 || t.rfind("text/html", 0) == 0) && t.find("charset") == std::string::npos;
            resp->setContentTypeString(needsCharset ? value + "; charset=utf-8" : value);
            haveType = true;
        } else if (n == "set-cookie") {
            addSetCookie(resp, value);
        } else {
            std::string have = resp->getHeader(name);
            resp->addHeader(name, have.empty() ? value : have + ", " + value);
        }
    }
    if (!haveType) {
        // drogon's default is text/html; an upstream that named no type gets none.
        resp->setContentTypeString("");
    }
    for (auto& [name, value] : extras) {
        if (resp->getHeader(name).empty()) {
            resp->addHeader(name, value);
        }
    }
    if (compressible()) {
        std::string vary = resp->getHeader("vary");
        if (lower(vary).find("accept-encoding") == std::string::npos) {
            resp->removeHeader("vary");
            resp->addHeader("Vary", vary.empty() ? "Accept-Encoding" : vary + ",Accept-Encoding");
        }
        if (compressing) {
            resp->addHeader("Content-Encoding", "gzip");
        }
    }
    // The front door compresses; drogon's own would decide differently.
    resp->setAllowCompression(false);
    // A script's or fppd's answer that gives no lifetime of its own is
    // revalidated each time, as Apache's ExpiresDefault "access plus 0
    // seconds" makes it (mod_expires leaves errors alone).
    if (status < 400 && resp->getHeader("expires").empty()) {
        if (resp->getHeader("cache-control").empty()) {
            resp->addHeader("Cache-Control", "max-age=0");
        }
        resp->addHeader("Expires", drogon::utils::getHttpFullDate());
    }
}

void Relay::headers(int s, HeaderList hdrs) {
    status = s;
    upstreamHeaders = std::move(hdrs);
    if (inflateGzip) {
        for (auto& [name, value] : upstreamHeaders) {
            if (lower(name) == "content-encoding" && lower(trim(value)) == "gzip") {
                inflater = std::make_unique<Inflater>();
            }
        }
    }
    haveHeaders = true;
    headersAt = std::chrono::steady_clock::now();
}

bool Relay::startStreaming() {
    compressing = !head && compressible() && acceptsGzip(clientAcceptEncoding);
    if (compressing) {
        gzip = std::make_unique<GzipStream>();
    }
    auto promise = std::make_shared<std::promise<drogon::ResponseStreamPtr>>();
    auto future = promise->get_future();
    auto resp = drogon::HttpResponse::newAsyncStreamResponse(
        [promise](drogon::ResponseStreamPtr s) { promise->set_value(std::move(s)); }, true);
    applyHeaders(resp);
    answered = true;
    callback(resp);
    // The loop hands the stream over once the headers are out; a client that
    // has gone by then never takes it.
    if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        clientGone = true;
        return false;
    }
    stream = future.get();
    if (!stream) {
        clientGone = true;
        return false;
    }
    if (!buffered.empty()) {
        if (!stream->send(gzip ? gzip->add(buffered.data(), buffered.size()) : buffered)) {
            clientGone = true;
        }
        buffered.clear();
    }
    return !clientGone;
}

bool Relay::body(const char* data, size_t len) {
    if (clientGone) {
        return false;
    }
    if (head || len == 0) {
        return true;
    }
    if (inflater) {
        if (!inflater->ok) {
            return true; // passed on as it came would be a lie; send nothing
        }
        char out[16384];
        inflater->z.next_in = (Bytef*)data;
        inflater->z.avail_in = (uInt)len;
        while (inflater->z.avail_in > 0) {
            inflater->z.next_out = (Bytef*)out;
            inflater->z.avail_out = sizeof(out);
            int rc = inflate(&inflater->z, Z_NO_FLUSH);
            size_t got = sizeof(out) - inflater->z.avail_out;
            if (got && !deliver(out, got)) {
                return false;
            }
            if (rc == Z_STREAM_END) {
                // Another gzip member may follow, as gzip allows.
                if (inflater->z.avail_in == 0 || inflateReset(&inflater->z) != Z_OK) {
                    break;
                }
            } else if (rc != Z_OK) {
                inflater->ok = false;
                break;
            }
        }
        return true;
    }
    return deliver(data, len);
}

bool Relay::deliver(const char* data, size_t len) {
    if (stream) {
        if (!stream->send(gzip ? gzip->add(data, len) : std::string(data, len))) {
            clientGone = true;
        }
        return !clientGone;
    }
    buffered.append(data, len);
    if (buffered.size() > STREAM_ABOVE && !neverStream) {
        return startStreaming();
    }
    return true;
}

void Relay::tick() {
    if (haveHeaders && !answered && !head && !neverStream && std::chrono::steady_clock::now() - headersAt > STREAM_AFTER) {
        startStreaming();
    }
}

void Relay::end() {
    if (stream) {
        if (gzip) {
            stream->send(gzip->finish());
        }
        stream->close();
        stream.reset();
        return;
    }
    if (answered) {
        return;
    }
    if (!haveHeaders) {
        fail(502, "The upstream sent no response");
        return;
    }
    auto resp = drogon::HttpResponse::newHttpResponse();
    compressing = !head && compressible() && acceptsGzip(clientAcceptEncoding);
    applyHeaders(resp);
    if (!head) {
        if (compressing) {
            GzipStream gz;
            std::string out = gz.add(buffered.data(), buffered.size());
            out += gz.finish();
            resp->setBody(std::move(out));
        } else {
            resp->setBody(std::move(buffered));
        }
    }
    if (head) {
        headLength(resp);
    }
    answered = true;
    callback(resp);
}

// drogon answers a HEAD as the GET it turned it into, writing Content-Length
// from the body it holds, which for a relayed HEAD is empty: every HEAD said
// 0.  Apache passes on the length the upstream gave (clients size a download,
// or decide whether to fetch it at all, from it), and leaves it out when
// there was none.  drogon only skips its own when the answer is marked
// pass-through, which also drops the Content-Type and Date it would write, so
// those go in as plain headers.
void Relay::headLength(const drogon::HttpResponsePtr& resp) {
    std::string length;
    for (auto& [name, value] : upstreamHeaders) {
        if (lower(name) == "content-length") {
            length = trim(value);
        }
    }
    if (length.empty() || length.find_first_not_of("0123456789") != std::string::npos) {
        length.clear();
    }
    std::string type = resp->contentTypeString();
    resp->setPassThrough(true);
    if (!type.empty()) {
        resp->addHeader("Content-Type", type);
    }
    if (!length.empty()) {
        resp->addHeader("Content-Length", length);
    }
    resp->addHeader("Date", drogon::utils::getHttpFullDate());
}

void Relay::fail(int s, const std::string& message) {
    if (answered) {
        return;
    }
    answered = true;
    auto resp = errorResponse(s, message);
    for (auto& [name, value] : extras) {
        if (resp->getHeader(name).empty()) {
            resp->addHeader(name, value);
        }
    }
    callback(resp);
}

drogon::HttpResponsePtr errorResponse(int status, const std::string& message) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode((drogon::HttpStatusCode)status);
    resp->setContentTypeString("text/plain; charset=utf-8");
    resp->setBody(message + "\n");
    return resp;
}

} // namespace frontdoor
