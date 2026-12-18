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

#include <drogon/Cookie.h>

#include <algorithm>
#include <cctype>
#include <future>
#include <memory>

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
    // A script's or fppd's answer that gives no lifetime of its own is
    // revalidated each time, as Apache's ExpiresDefault "access plus 0
    // seconds" makes it (mod_expires leaves errors alone).
    if (status < 400 && resp->getHeader("cache-control").empty() && resp->getHeader("expires").empty()) {
        resp->addHeader("Cache-Control", "max-age=0");
    }
}

void Relay::headers(int s, HeaderList hdrs) {
    status = s;
    upstreamHeaders = std::move(hdrs);
    haveHeaders = true;
    headersAt = std::chrono::steady_clock::now();
}

bool Relay::startStreaming() {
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
        if (!stream->send(buffered)) {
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
    if (stream) {
        if (!stream->send(std::string(data, len))) {
            clientGone = true;
        }
        return !clientGone;
    }
    buffered.append(data, len);
    if (buffered.size() > STREAM_ABOVE) {
        return startStreaming();
    }
    return true;
}

void Relay::tick() {
    if (haveHeaders && !answered && !head && std::chrono::steady_clock::now() - headersAt > STREAM_AFTER) {
        startStreaming();
    }
}

void Relay::end() {
    if (stream) {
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
    applyHeaders(resp);
    if (!head) {
        resp->setBody(std::move(buffered));
    }
    answered = true;
    callback(resp);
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
