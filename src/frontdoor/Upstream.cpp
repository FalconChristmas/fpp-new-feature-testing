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
#include "../SysSocket.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>
#include <sys/time.h>

// macOS has no MSG_NOSIGNAL; it gets SO_NOSIGPIPE on the socket instead.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace frontdoor {

static std::mutex errorLogLock;
static std::string errorLogPath;

void setErrorLog(const std::string& path) {
    std::lock_guard<std::mutex> l(errorLogLock);
    errorLogPath = path;
}

void logError(const std::string& message) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm tm;
    time_t now = tv.tv_sec;
    localtime_r(&now, &tm);
    char when[64];
    strftime(when, sizeof(when), "%a %b %d %H:%M:%S", &tm);
    char year[8];
    strftime(year, sizeof(year), "%Y", &tm);
    char line[96];
    snprintf(line, sizeof(line), "[%s.%06ld %s] [fpp-frontdoor:error] [pid %d] ", when, (long)tv.tv_usec, year, (int)getpid());
    std::lock_guard<std::mutex> l(errorLogLock);
    // Opened for each message, so a log rotated away is started again.
    FILE* f = errorLogPath.empty() ? nullptr : fopen(errorLogPath.c_str(), "a");
    fprintf(f ? f : stderr, "%s%s\n", line, message.c_str());
    if (f) {
        fclose(f);
    }
}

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
        fd = OpenSocket(AF_UNIX, SOCK_STREAM, 0);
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
        fd = OpenSocket(res->ai_family, SOCK_STREAM, 0);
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

// A CGI script's header block (FastCGI's and a CGI program's alike): its
// Status line, or 302 for a Location without one.
int cgiHeaders(const std::string& block, HeaderList& keep) {
    HeaderList hdrs;
    parseHeaderLines(block, 0, hdrs);
    int status = 200;
    bool haveStatus = false;
    bool haveLocation = false;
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
    return status;
}

void logLines(std::string& pending, const char* data, size_t len, bool flush) {
    pending.append(data, len);
    size_t nl;
    while ((nl = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, nl);
        pending.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            logError(line);
        }
    }
    if (flush && !pending.empty()) {
        logError(pending);
        pending.clear();
    }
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
                        HeaderList keep;
                        int status = cgiHeaders(stdoutBuf.substr(0, end), keep);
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
                std::string msg(data, len);
                while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) {
                    msg.pop_back();
                }
                if (!msg.empty()) {
                    logError(msg);
                }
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

/////////////////////////////////////////////////////////////////////////////
// CGI

void relayCgi(const std::string& program, const Timeouts& t, const HeaderList& env, std::string_view body, Relay& relay) {
    // Everything the child needs, made before fork: after it, in a threaded
    // process, only async-signal-safe calls until exec.
    std::vector<std::string> envStrings;
    for (auto& [k, v] : env) {
        envStrings.push_back(k + "=" + v);
    }
    std::vector<char*> envp;
    for (auto& e : envStrings) {
        envp.push_back(e.data());
    }
    envp.push_back(nullptr);
    std::string prog = program;
    char* argv[] = { prog.data(), nullptr };
    std::string dir = program.substr(0, program.rfind('/') + 1);
    if (dir.empty()) {
        dir = ".";
    }
    long maxFd = sysconf(_SC_OPEN_MAX);
    if (maxFd < 0 || maxFd > 65536) {
        maxFd = 65536;
    }

    int in[2], out[2], err[2];
    if (pipe(in) != 0) {
        relay.fail(500, "Internal Server Error: cannot run the script");
        return;
    }
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        relay.fail(500, "Internal Server Error: cannot run the script");
        return;
    }
    if (pipe(err) != 0) {
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        relay.fail(500, "Internal Server Error: cannot run the script");
        return;
    }
#ifdef PLATFORM_WINDOWS
    (void)maxFd;
    const int childFds[3] = { in[0], out[1], err[1] };
    pid_t pid = fpp_spawn(prog.c_str(), argv, envp.data(), dir.c_str(), childFds);
#else
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(err[1], 2);
        for (long fd = 3; fd < maxFd; fd++) {
            close((int)fd);
        }
        if (chdir(dir.c_str()) != 0) {
            _exit(127);
        }
        execve(prog.c_str(), argv, envp.data());
        _exit(127);
    }
#endif
    close(in[0]);
    close(out[1]);
    close(err[1]);
    if (pid < 0) {
        close(in[1]);
        close(out[0]);
        close(err[0]);
        relay.fail(500, "Internal Server Error: cannot run the script");
        return;
    }
    for (int fd : { in[1], out[0], err[0] }) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }

    int toChild = in[1];
    size_t written = 0;
    if (body.empty()) {
        close(toChild);
        toChild = -1;
    }
    std::string stdoutBuf, errPending;
    bool headersDone = false;
    bool outOpen = true, errOpen = true;
    bool gone = false;
    auto deadline = Clock::now() + std::chrono::milliseconds(t.idleMs);
    while ((outOpen || errOpen) && !gone) {
        pollfd p[3];
        int n = 0;
        int outIx = -1, errIx = -1, inIx = -1;
        if (outOpen) {
            p[n] = { out[0], POLLIN, 0 };
            outIx = n++;
        }
        if (errOpen) {
            p[n] = { err[0], POLLIN, 0 };
            errIx = n++;
        }
        if (toChild >= 0) {
            p[n] = { toChild, POLLOUT, 0 };
            inIx = n++;
        }
        int r = poll(p, n, 100);
        relay.tick();
        if (r < 0 && errno != EINTR) {
            break;
        }
        if (r <= 0) {
            if (Clock::now() > deadline) {
                break;
            }
            continue;
        }
        deadline = Clock::now() + std::chrono::milliseconds(t.idleMs);
        if (inIx >= 0 && p[inIx].revents) {
            ssize_t w = write(toChild, body.data() + written, body.size() - written);
            if (w > 0) {
                written += (size_t)w;
            }
            if ((w < 0 && errno != EAGAIN && errno != EINTR) || written == body.size()) {
                close(toChild); // done, or it stopped reading
                toChild = -1;
            }
        }
        if (errIx >= 0 && p[errIx].revents) {
            char buf[4096];
            ssize_t got = read(err[0], buf, sizeof(buf));
            if (got > 0) {
                logLines(errPending, buf, (size_t)got, false);
            } else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                errOpen = false;
            }
        }
        if (outIx >= 0 && p[outIx].revents) {
            char buf[65536];
            ssize_t got = read(out[0], buf, sizeof(buf));
            if (got > 0) {
                if (headersDone) {
                    gone = !relay.body(buf, (size_t)got);
                } else {
                    stdoutBuf.append(buf, (size_t)got);
                    size_t termLen;
                    size_t end = headerEnd(stdoutBuf, termLen);
                    if (end != std::string::npos) {
                        HeaderList keep;
                        int status = cgiHeaders(stdoutBuf.substr(0, end), keep);
                        relay.headers(status, std::move(keep));
                        headersDone = true;
                        std::string rest = stdoutBuf.substr(end + termLen);
                        stdoutBuf.clear();
                        gone = !rest.empty() && !relay.body(rest.data(), rest.size());
                    }
                }
            } else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
                outOpen = false;
            }
        }
    }
    logLines(errPending, "", 0, true);
    if (toChild >= 0) {
        close(toChild);
    }
    close(out[0]);
    close(err[0]);
    bool finished = !outOpen && !errOpen;
    if (!finished) {
        kill(pid, SIGTERM);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (gone) {
        relay.end();
        return;
    }
    if (!headersDone) {
        if (!finished) {
            relay.fail(504, "Gateway Timeout: the script did not answer");
        } else {
            logError("CGI script " + program + " sent no headers");
            relay.fail(500, "Internal Server Error: the script sent no headers");
        }
        return;
    }
    relay.end();
}

bool waitUntilAccepting(const Endpoint& ep, int totalMs) {
    auto deadline = Clock::now() + std::chrono::milliseconds(totalMs);
    while (true) {
        int fd = connectTo(ep, 1000);
        if (fd >= 0) {
            ::close(fd);
            return true;
        }
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

} // namespace frontdoor
