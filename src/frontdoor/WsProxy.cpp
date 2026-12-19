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

// The WebSocket half of the front door.
//
// Apache's mod_proxy_wstunnel connects to the upstream first and hands the
// browser the upstream's answer, so a browser whose fppd is stopped gets an
// error, not a socket that opens and closes at once.  drogon answers an
// upgrade with 101 as soon as its route is found, so the upstream is opened
// in the route's filter, which runs first: the browser's upgrade goes on to
// the 101 only once the upstream has accepted, and is refused otherwise.
//
// Everything for one socket -- the filter, the upstream client and both
// sides' callbacks -- runs on the browser connection's own event loop, which
// is the loop the filter runs on.  drogon's client objects are not thread
// safe, so that is what keeps this free of locks.

#include "WsProxy.h"
#include "Proxy.h"

#include <drogon/HttpFilter.h>
#include <drogon/WebSocketClient.h>
#include <drogon/WebSocketController.h>
#include <drogon/drogon.h>

#include <arpa/inet.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

using namespace drogon;

namespace frontdoor {
namespace {

std::string g_fppdHost = "127.0.0.1";
int g_fppdPort = 32322;
std::string g_media = "/home/fpp/media";
constexpr int WLED_PORT = 32327;
// How long the upstream has to accept.  Apache waits as long as its
// ProxyTimeout (20 minutes) on a wedged fppd; the page's own reconnect loop
// is the better place to wait.
constexpr double CONNECT_TIMEOUT_S = 10.0;
const char* ATTR = "frontdoor.ws";
std::atomic<int> openSockets{ 0 };

bool startsWith(const std::string& s, const std::string& p) {
    return s.compare(0, p.size(), p) == 0;
}

// One browser socket and its upstream.
struct Session {
    trantor::EventLoop* loop = nullptr;
    WebSocketClientPtr upstream;
    std::weak_ptr<WebSocketConnection> browser;
    // Upstream frames that arrived before the browser's socket was ready.
    std::vector<std::pair<std::string, WebSocketMessageType>> early;
    std::function<void()> accept;
    std::function<void(const HttpResponsePtr&)> refuse;
    bool settled = false;
    bool attached = false;
    bool upstreamGone = false;

    void stopUpstream() {
        if (!upstream) {
            return;
        }
        // stop() also ends the client's own reconnect-every-second loop.
        auto c = std::move(upstream);
        upstream.reset();
        if (loop->isInLoopThread()) {
            c->stop();
        } else {
            loop->queueInLoop([c] { c->stop(); });
        }
    }
    void fail(HttpStatusCode code) {
        if (settled) {
            return;
        }
        settled = true;
        stopUpstream();
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(code);
        resp->setContentTypeCode(CT_TEXT_PLAIN);
        resp->setBody(code == k504GatewayTimeout ? "Gateway Timeout" : code == k503ServiceUnavailable ? "Service Unavailable" : "Bad Gateway");
        auto r = std::move(refuse);
        accept = nullptr;
        r(resp);
    }
    ~Session() {
        stopUpstream();
    }
};
using SessionPtr = std::shared_ptr<Session>;

bool isHopHeader(const std::string& k) {
    return k == "connection" || k == "upgrade" || k == "host" || k == "content-length" || k == "transfer-encoding" ||
           k == "keep-alive" || k == "te" || k == "trailer" || k == "proxy-authorization" || k == "proxy-connection" ||
           startsWith(k, "sec-websocket-");
}

class WsProxyFilter : public HttpFilter<WsProxyFilter> {
public:
    void doFilter(const HttpRequestPtr& req, FilterCallback&& fcb, FilterChainCallback&& fccb) override {
        const std::string& path = req->path();
        int port = (path == "/ws" || startsWith(path, "/ws/")) ? WLED_PORT : g_fppdPort;
        std::string host = port == WLED_PORT ? std::string("127.0.0.1") : g_fppdHost;
        std::string target = req->getOriginalPath();
        if (!req->query().empty()) {
            target += "?" + req->query();
        }
        bool proxied = startsWith(path, "/proxy/");
        if (proxied) {
            ProxyRequest pr;
            pr.rawPath = req->getOriginalPath();
            pr.path = path;
            pr.query = req->query();
            pr.method = req->methodString();
            pr.header = [req](const std::string& n) { return req->getHeader(n); };
            ProxyRoute r = routeProxy(pr, g_media);
            if (r.kind != ProxyRoute::WebSocket) {
                // Apache hands such an upgrade on as a plain request, which
                // the device answers with no 101: the browser's socket
                // fails the same way.
                auto resp = HttpResponse::newHttpResponse();
                resp->setStatusCode(r.kind == ProxyRoute::Forbidden ? k403Forbidden : k404NotFound);
                resp->setContentTypeCode(CT_TEXT_PLAIN);
                resp->setBody(r.kind == ProxyRoute::Forbidden ? "Forbidden" : "Not Found");
                fcb(resp);
                return;
            }
            host = r.host;
            port = r.port;
            target = r.target;
        }

        auto s = std::make_shared<Session>();
        s->loop = trantor::EventLoop::getEventLoopOfCurrentThread();
        s->accept = std::move(fccb);
        s->refuse = std::move(fcb);
        // An address as it is; a saved name, as "ws://name:port", which
        // drogon resolves (the address form takes only an address).
        unsigned char addr[16];
        bool isAddr = inet_pton(AF_INET, host.c_str(), addr) == 1 || inet_pton(AF_INET6, host.c_str(), addr) == 1;
        s->upstream = isAddr ? WebSocketClient::newWebSocketClient(host, (uint16_t)port, false, s->loop)
                             : WebSocketClient::newWebSocketClient("ws://" + host + ":" + std::to_string(port), s->loop);

        // The request as the browser sent it, less what belongs to this hop.
        auto up = HttpRequest::newHttpRequest();
        up->setMethod(Get);
        up->setPathEncode(false);
        up->setPath(target);
        for (auto& [k, v] : req->headers()) {
            if (isHopHeader(k) || k == "x-forwarded-for" || k == "x-forwarded-host" || k == "x-forwarded-server") {
                continue;
            }
            if (proxied && (k == "origin" || k == "x-fpp-proxied")) {
                continue;
            }
            up->addHeader(k, v);
        }
        std::string peer = req->getPeerAddr().toIp();
        if (proxied) {
            // As runHttp() does for /proxy/: no Origin; marked as proxied
            // unless the client is on loopback.
            if (!startsWith(peer, "127.") && peer != "::1") {
                up->addHeader("X-FPP-Proxied", "1");
            } else if (!req->getHeader("x-fpp-proxied").empty()) {
                up->addHeader("X-FPP-Proxied", req->getHeader("x-fpp-proxied"));
            }
        }
        std::string xff = req->getHeader("x-forwarded-for");
        up->addHeader("X-Forwarded-For", (xff.empty() ? "" : xff + ", ") + peer);
        if (!req->getHeader("host").empty()) {
            up->addHeader("X-Forwarded-Host", req->getHeader("host"));
        }

        std::weak_ptr<Session> weak = s;
        s->upstream->setMessageHandler([weak](std::string&& msg, const WebSocketClientPtr&, const WebSocketMessageType& type) {
            auto s = weak.lock();
            if (!s || (type != WebSocketMessageType::Text && type != WebSocketMessageType::Binary)) {
                return;
            }
            if (!s->attached) {
                s->early.emplace_back(std::move(msg), type);
            } else if (auto b = s->browser.lock()) {
                b->send(msg, type);
            }
        });
        s->upstream->setConnectionClosedHandler([weak](const WebSocketClientPtr&) {
            auto s = weak.lock();
            if (!s) {
                return;
            }
            s->upstreamGone = true;
            if (!s->settled) {
                s->fail(k502BadGateway);
                return;
            }
            s->stopUpstream();
            if (auto b = s->browser.lock()) {
                b->shutdown(CloseCode::kNormalClosure);
            }
        });
        // Weak: the client keeps this callback, and the request keeps the
        // session (and so the client) until the browser's socket takes it.
        std::weak_ptr<HttpRequest> weakReq = req;
        s->upstream->connectToServer(up, [weak, weakReq](ReqResult r, const HttpResponsePtr&, const WebSocketClientPtr&) {
            auto s = weak.lock();
            auto req = weakReq.lock();
            if (!s || !req || s->settled) {
                return;
            }
            if (r != ReqResult::Ok) {
                // Refused outright is 503, as Apache answers; anything else
                // (the upstream turned the upgrade down) is 502.
                s->fail(r == ReqResult::NetworkFailure ? k503ServiceUnavailable : k502BadGateway);
                return;
            }
            s->settled = true;
            req->attributes()->insert(ATTR, s);
            auto a = std::move(s->accept);
            s->refuse = nullptr;
            a();
        });
        // The timer also keeps the session alive until it settles: every
        // other callback holds it weakly.  It does nothing once settled.
        s->loop->runAfter(CONNECT_TIMEOUT_S, [s] { s->fail(k504GatewayTimeout); });
    }
};

class WsProxy : public WebSocketController<WsProxy> {
public:
    void handleNewConnection(const HttpRequestPtr& req, const WebSocketConnectionPtr& conn) override {
        SessionPtr s;
        if (req->attributes()->find(ATTR)) {
            s = req->attributes()->get<SessionPtr>(ATTR);
            req->attributes()->erase(ATTR);
        }
        if (!s) {
            conn->forceClose();
            return;
        }
        conn->setContext(s);
        ++openSockets;
        s->browser = conn;
        s->attached = true;
        for (auto& [msg, type] : s->early) {
            conn->send(msg, type);
        }
        s->early.clear();
        if (s->upstreamGone) {
            conn->shutdown(CloseCode::kNormalClosure);
        }
    }
    void handleNewMessage(const WebSocketConnectionPtr& conn, std::string&& msg, const WebSocketMessageType& type) override {
        if (type != WebSocketMessageType::Text && type != WebSocketMessageType::Binary) {
            return;
        }
        auto s = conn->getContext<Session>();
        if (s && s->upstream) {
            if (auto c = s->upstream->getConnection(); c && c->connected()) {
                c->send(msg, type);
            }
        }
    }
    void handleConnectionClosed(const WebSocketConnectionPtr& conn) override {
        if (auto s = conn->getContext<Session>()) {
            s->stopUpstream();
            conn->clearContext();
            --openSockets;
        }
    }
    // Routed by registerWebSocketProxy(), not by a path list.
    static void initPathRouting() {}
};

} // namespace

int openWebSockets() {
    return openSockets.load();
}

void registerWebSocketProxy(const std::string& fppdHost, int fppdPort, const std::string& mediaDir) {
    g_fppdHost = fppdHost;
    g_fppdPort = fppdPort;
    g_media = mediaDir;
    // fppd's status frames carry the audio meters; drogon's default limit is
    // 128 KB, for each side.
    app().setClientMaxWebSocketMessageSize(16 * 1024 * 1024);
    app().registerWebSocketControllerRegex("^/(fppdws.*|ws(/.*)?|proxy/.*)$", WsProxy::classTypeName(),
                                           { WsProxyFilter::classTypeName() });
}

} // namespace frontdoor
