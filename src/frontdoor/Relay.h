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

#include <chrono>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace frontdoor {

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

private:
    void applyHeaders(const drogon::HttpResponsePtr& resp);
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
};

// The front door's own answer for a request it could not pass on.
drogon::HttpResponsePtr errorResponse(int status, const std::string& message);

} // namespace frontdoor
