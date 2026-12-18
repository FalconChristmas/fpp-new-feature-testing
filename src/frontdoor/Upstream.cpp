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

#include "Upstream.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

// macOS has no MSG_NOSIGNAL; it gets SO_NOSIGPIPE on the socket instead.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace frontdoor {

Endpoint Endpoint::parse(const std::string& spec) {
    Endpoint e;
    if (spec.rfind("unix:", 0) == 0) {
        e.unixSocket = true;
        e.path = spec.substr(5);
    } else {
        size_t colon = spec.rfind(':');
        e.host = spec.substr(0, colon);
        e.port = colon == std::string::npos ? 80 : std::atoi(spec.c_str() + colon + 1);
    }
    return e;
}

std::string Endpoint::describe() const {
    return unixSocket ? "unix:" + path : host + ":" + std::to_string(port);
}

namespace {

class Socket {
public:
    ~Socket() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    int fd = -1;
};

using Clock = std::chrono::steady_clock;

// -1 and errno ECONNREFUSED/ETIMEDOUT/... on failure.
int connectTo(const Endpoint& ep, int timeoutMs) {
    int fd = -1;
    int rc;
    if (ep.unixSocket) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            return -1;
        }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, ep.path.c_str(), sizeof(addr.sun_path) - 1);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        rc = ::connect(fd, (sockaddr*)&addr, sizeof(addr));
    } else {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        std::string port = std::to_string(ep.port);
        if (getaddrinfo(ep.host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
            errno = EHOSTUNREACH;
            return -1;
        }
        fd = socket(res->ai_family, SOCK_STREAM, 0);
        if (fd < 0) {
            freeaddrinfo(res);
            return -1;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);
    }
#ifdef SO_NOSIGPIPE
    if (fd >= 0) {
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    }
#endif
    if (rc < 0 && errno != EINPROGRESS) {
        int e = errno;
        ::close(fd);
        errno = e;
        return -1;
    }
    if (rc < 0) {
        pollfd p{ fd, POLLOUT, 0 };
        if (poll(&p, 1, timeoutMs) <= 0) {
            ::close(fd);
            errno = ETIMEDOUT;
            return -1;
        }
        int err = 0;
        socklen_t len = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
        if (err) {
            ::close(fd);
            errno = err;
            return -1;
        }
    }
    return fd;
}

bool writeAll(int fd, const char* data, size_t len, int timeoutMs) {
    while (len) {
        ssize_t n = ::send(fd, data, len, MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            len -= n;
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            pollfd p{ fd, POLLOUT, 0 };
            if (poll(&p, 1, timeoutMs) <= 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

enum class ReadResult { Data,
                        Eof,
                        Error,
                        Timeout };

// Waits for data, ticking the relay while it waits, so a slow response
// starts streaming; gives up when nothing has come for idleMs.
ReadResult readSome(int fd, std::string& into, int idleMs, Relay& relay) {
    auto deadline = Clock::now() + std::chrono::milliseconds(idleMs);
    while (true) {
        int wait = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (wait <= 0) {
            return ReadResult::Timeout;
        }
        pollfd p{ fd, POLLIN, 0 };
        int r = poll(&p, 1, std::min(wait, 100));
        if (r < 0 && errno != EINTR) {
            return ReadResult::Error;
        }
        // Every pass, not only a quiet one: an upstream that sends more often
        // than the poll's 100 ms (an SSE frame stream) must still go out as a
        // stream once the answer has waited long enough.
        relay.tick();
        if (r <= 0) {
            continue;
        }
        char buf[65536];
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            into.append(buf, n);
            return ReadResult::Data;
        }
        if (n == 0) {
            return ReadResult::Eof;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            return ReadResult::Error;
        }
    }
}

void failConnect(const Endpoint& ep, Relay& relay) {
    int e = errno;
    fprintf(stderr, "fpp-frontdoor: cannot connect to %s: %s\n", ep.describe().c_str(), strerror(e));
    relay.fail(503, "Service Unavailable: " + ep.describe() + " is not answering");
}

// Splits "Name: value" lines; false if malformed.
void parseHeaderLines(const std::string& block, size_t from, HeaderList& out) {
    size_t pos = from;
    while (pos < block.size()) {
        size_t eol = block.find('\n', pos);
        std::string line = block.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? block.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        size_t v = line.find_first_not_of(" \t", colon + 1);
        out.emplace_back(line.substr(0, colon), v == std::string::npos ? "" : line.substr(v));
    }
}

// The end of a header block ("\r\n\r\n" or "\n\n"), and how long its
// terminator is; npos if not there yet.
size_t headerEnd(const std::string& s, size_t& termLen) {
    size_t crlf = s.find("\r\n\r\n");
    size_t lf = s.find("\n\n");
    if (crlf != std::string::npos && (lf == std::string::npos || crlf < lf)) {
        termLen = 4;
        return crlf;
    }
    termLen = 2;
    return lf;
}

} // namespace

/////////////////////////////////////////////////////////////////////////////
// HTTP

void relayHttp(const Endpoint& ep, const Timeouts& t, const std::string& method, const std::string& target,
               const HeaderList& headers, std::string_view body, Relay& relay) {
    Socket s;
    s.fd = connectTo(ep, t.connectMs);
    if (s.fd < 0) {
        failConnect(ep, relay);
        return;
    }
    // HTTP/1.0 and Connection: close, so the answer ends where the
    // connection does and needs no de-chunking (it is handled if it comes).
    std::string req = method + " " + target + " HTTP/1.0\r\n";
    for (auto& [name, value] : headers) {
        req += name + ": " + value + "\r\n";
    }
    req += "Connection: close\r\n";
    if (!body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n";
    if (!writeAll(s.fd, req.data(), req.size(), t.idleMs) || !writeAll(s.fd, body.data(), body.size(), t.idleMs)) {
        relay.fail(502, "Bad Gateway: could not send the request to " + ep.describe());
        return;
    }

    std::string in;
    size_t termLen = 0;
    size_t end;
    while ((end = headerEnd(in, termLen)) == std::string::npos) {
        ReadResult r = readSome(s.fd, in, t.idleMs, relay);
        if (r == ReadResult::Timeout) {
            relay.fail(504, "Gateway Timeout: " + ep.describe() + " did not answer");
            return;
        }
        if (r != ReadResult::Data) {
            relay.fail(502, "Bad Gateway: " + ep.describe() + " closed the connection");
            return;
        }
    }
    std::string head = in.substr(0, end);
    in.erase(0, end + termLen);
    size_t sp = head.find(' ');
    int status = sp == std::string::npos ? 502 : std::atoi(head.c_str() + sp + 1);
    size_t firstEol = head.find('\n');
    HeaderList hdrs;
    parseHeaderLines(head, firstEol == std::string::npos ? head.size() : firstEol + 1, hdrs);
    long long length = -1;
    bool chunked = false;
    for (auto& [n, v] : hdrs) {
        if (strcasecmp(n.c_str(), "content-length") == 0) {
            length = std::atoll(v.c_str());
        } else if (strcasecmp(n.c_str(), "transfer-encoding") == 0 && strcasestr(v.c_str(), "chunked")) {
            chunked = true;
        }
    }
    relay.headers(status, std::move(hdrs));
    if (method == "HEAD" || status == 204 || status == 304) {
        relay.end();
        return;
    }

    if (chunked) {
        // size line, data, CRLF; 0 ends it.
        while (true) {
            size_t eol;
            while ((eol = in.find("\r\n")) == std::string::npos) {
                if (readSome(s.fd, in, t.idleMs, relay) != ReadResult::Data) {
                    relay.end();
                    return;
                }
            }
            size_t size = strtoul(in.c_str(), nullptr, 16);
            in.erase(0, eol + 2);
            if (size == 0) {
                relay.end();
                return;
            }
            while (in.size() < size + 2) {
                if (readSome(s.fd, in, t.idleMs, relay) != ReadResult::Data) {
                    relay.end();
                    return;
                }
            }
            if (!relay.body(in.data(), size)) {
                return;
            }
            in.erase(0, size + 2);
        }
    }

    long long sent = 0;
    while (true) {
        if (!in.empty()) {
            size_t n = in.size();
            if (length >= 0 && sent + (long long)n > length) {
                n = (size_t)(length - sent);
            }
            if (!relay.body(in.data(), n)) {
                return;
            }
            sent += n;
            in.clear();
        }
        if (length >= 0 && sent >= length) {
            break;
        }
        if (readSome(s.fd, in, t.idleMs, relay) != ReadResult::Data) {
            break;
        }
    }
    relay.end();
}

/////////////////////////////////////////////////////////////////////////////
// FastCGI (the responder role, one request per connection)

namespace {

enum : uint8_t {
    FCGI_BEGIN_REQUEST = 1,
    FCGI_END_REQUEST = 3,
    FCGI_PARAMS = 4,
    FCGI_STDIN = 5,
    FCGI_STDOUT = 6,
    FCGI_STDERR = 7,
};

void appendRecord(std::string& out, uint8_t type, const char* data, size_t len) {
    // A record holds at most 65535 bytes.
    do {
        size_t n = std::min(len, (size_t)65535);
        uint8_t h[8] = { 1, type, 0, 1, (uint8_t)(n >> 8), (uint8_t)(n & 0xff), 0, 0 };
        out.append((const char*)h, 8);
        out.append(data, n);
        data += n;
        len -= n;
    } while (len);
}

void appendLength(std::string& out, size_t len) {
    if (len < 128) {
        out.push_back((char)len);
    } else {
        out.push_back((char)(0x80 | ((len >> 24) & 0x7f)));
        out.push_back((char)((len >> 16) & 0xff));
        out.push_back((char)((len >> 8) & 0xff));
        out.push_back((char)(len & 0xff));
    }
}

} // namespace

void relayFastCGI(const Endpoint& ep, const Timeouts& t, const HeaderList& params, std::string_view body, Relay& relay) {
    Socket s;
    s.fd = connectTo(ep, t.connectMs);
    if (s.fd < 0) {
        failConnect(ep, relay);
        return;
    }
    std::string out;
    const uint8_t begin[8] = { 0, 1, 0, 0, 0, 0, 0, 0 }; // role RESPONDER, no keep-alive
    appendRecord(out, FCGI_BEGIN_REQUEST, (const char*)begin, 8);
    std::string pairs;
    for (auto& [name, value] : params) {
        appendLength(pairs, name.size());
        appendLength(pairs, value.size());
        pairs += name;
        pairs += value;
    }
    appendRecord(out, FCGI_PARAMS, pairs.data(), pairs.size());
    appendRecord(out, FCGI_PARAMS, "", 0);
    if (!writeAll(s.fd, out.data(), out.size(), t.idleMs)) {
        relay.fail(502, "Bad Gateway: could not send the request to " + ep.describe());
        return;
    }
    // The body in records of its own, so it is never copied whole.
    for (size_t off = 0; off < body.size(); off += 65535) {
        std::string rec;
        size_t n = std::min(body.size() - off, (size_t)65535);
        appendRecord(rec, FCGI_STDIN, body.data() + off, n);
        if (!writeAll(s.fd, rec.data(), rec.size(), t.idleMs)) {
            relay.fail(502, "Bad Gateway: could not send the request body to " + ep.describe());
            return;
        }
    }
    std::string last;
    appendRecord(last, FCGI_STDIN, "", 0);
    if (!writeAll(s.fd, last.data(), last.size(), t.idleMs)) {
        relay.fail(502, "Bad Gateway: could not send the request to " + ep.describe());
        return;
    }

    std::string in;        // raw records
    std::string stdoutBuf; // STDOUT until the CGI headers are parsed
    bool headersDone = false;
    while (true) {
        // A whole record?
        while (in.size() >= 8) {
            const uint8_t* h = (const uint8_t*)in.data();
            size_t len = (h[4] << 8) | h[5];
            size_t pad = h[6];
            if (in.size() < 8 + len + pad) {
                break;
            }
            uint8_t type = h[1];
            const char* data = in.data() + 8;
            if (type == FCGI_STDOUT && len) {
                if (headersDone) {
                    if (!relay.body(data, len)) {
                        return;
                    }
                } else {
                    stdoutBuf.append(data, len);
                    size_t termLen;
                    size_t end = headerEnd(stdoutBuf, termLen);
                    if (end != std::string::npos) {
                        HeaderList hdrs;
                        parseHeaderLines(stdoutBuf.substr(0, end), 0, hdrs);
                        int status = 200;
                        bool haveStatus = false;
                        bool haveLocation = false;
                        HeaderList keep;
                        for (auto& [n, v] : hdrs) {
                            if (strcasecmp(n.c_str(), "status") == 0) {
                                status = std::atoi(v.c_str());
                                haveStatus = true;
                                continue;
                            }
                            if (strcasecmp(n.c_str(), "location") == 0) {
                                haveLocation = true;
                            }
                            keep.emplace_back(n, v);
                        }
                        if (haveLocation && !haveStatus) {
                            status = 302;
                        }
                        relay.headers(status, std::move(keep));
                        headersDone = true;
                        std::string rest = stdoutBuf.substr(end + termLen);
                        stdoutBuf.clear();
                        if (!rest.empty() && !relay.body(rest.data(), rest.size())) {
                            return;
                        }
                    }
                }
            } else if (type == FCGI_STDERR && len) {
                fprintf(stderr, "fpp-frontdoor: php: %.*s\n", (int)len, data);
            } else if (type == FCGI_END_REQUEST) {
                if (!headersDone) {
                    relay.fail(502, "Bad Gateway: PHP sent no headers");
                    return;
                }
                relay.end();
                return;
            }
            in.erase(0, 8 + len + pad);
        }
        ReadResult r = readSome(s.fd, in, t.idleMs, relay);
        if (r == ReadResult::Timeout) {
            if (!headersDone) {
                relay.fail(504, "Gateway Timeout: PHP did not answer");
            } else {
                relay.end();
            }
            return;
        }
        if (r != ReadResult::Data) {
            if (!headersDone) {
                relay.fail(502, "Bad Gateway: PHP closed the connection");
            } else {
                relay.end();
            }
            return;
        }
    }
}

} // namespace frontdoor
