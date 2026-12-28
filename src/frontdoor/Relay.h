#pragma once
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

#include <drogon/HttpResponse.h>
#include <drogon/version.h>

// Streaming a response as it arrives needs drogon's async stream responses
// (1.9.2+).  Debian 13 has 1.9.0; FPP 11 takes a newer drogon from FPP's own
// apt component (fpp-apt pool/fpp11, built by FalconChristmas/drogon).
#if MAJOR < 1 || (MAJOR == 1 && MINOR < 9) || (MAJOR == 1 && MINOR == 9 && PATCH < 2)
#error "fpp-frontdoor needs drogon 1.9.2 or newer: on Debian, list FPP's apt component fpp11 (see SD/FPP_Install.sh)"
#endif

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace frontdoor {

class GzipStream;

using Callback = std::function<void(const drogon::HttpResponsePtr&)>;
using HeaderList = std::vector<std::pair<std::string, std::string>>;

// Carries a response read from a blocking upstream (php-fpm, fppd) out to the
// client.  The upstream runs on a worker thread and calls headers(), then
// body() as data arrives, then end(); or fail() if it never got as far as
// headers.
//
// A response that is over quickly goes out whole, with its Content-Length,
// as Apache sends it.  One that is still going after a short while (a page
// that streams a long job's output) or that grows large goes out as it
// arrives instead, chunked, so the browser sees it progress.
class Relay {
public:
    // extras: headers the front door adds to the response (CORS, caching).
    Relay(Callback cb, bool headRequest, HeaderList extras);
    ~Relay();

    void headers(int status, HeaderList hdrs);
    // False once the client has gone: the upstream should stop.
    bool body(const char* data, size_t len);
    // Called while the upstream is quiet, so a slow response is streamed.
    void tick();
    void end();
    // Before headers(): answer with this status instead.
    void fail(int status, const std::string& message);
    bool started() const { return haveHeaders; }
    // A response passed on from another device under /proxy/: a gzip body
    // is expanded for a client that did not ask for gzip, as Apache's
    // INFLATE filter there does, and passed on as it came otherwise.
    void passThrough(bool inflateGzip);
    // The client's Accept-Encoding: an answer of a type Apache compresses is
    // gzipped for a client that takes it (see Compress.h).
    void acceptEncoding(const std::string& ae);
    // The answer is a script's (FastCGI), not a proxied server's: Apache's
    // "Header unset" list does not reach a script's own headers, so they go
    // out as it sent them (PHP's own Expires, say).
    void fromScript();
    // Never streamed: the callback is given an answer that has its whole body.
    void whole() { neverStream = true; }

private:
    void applyHeaders(const drogon::HttpResponsePtr& resp);
    void headLength(const drogon::HttpResponsePtr& resp);
    bool startStreaming();

    Callback callback;
    bool head;
    HeaderList extras;
    bool haveHeaders = false;
    bool answered = false;
    int status = 200;
    HeaderList upstreamHeaders;
    std::string buffered;
    std::chrono::steady_clock::time_point headersAt;
    drogon::ResponseStreamPtr stream;
    bool clientGone = false;
    bool proxied = false;
    bool inflateGzip = false;
    struct Inflater;
    std::unique_ptr<Inflater> inflater;
    std::string clientAcceptEncoding;
    bool scriptAnswer = false;
    bool neverStream = false;
    bool compressing = false; // decided at the headers
    std::unique_ptr<GzipStream> gzip;
    bool compressible() const;
    bool deliver(const char* data, size_t len);
};

// The front door's own answer for a request it could not pass on.
drogon::HttpResponsePtr errorResponse(int status, const std::string& message);

} // namespace frontdoor
