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

#include "Relay.h"

#include <string>
#include <string_view>

namespace frontdoor {

// Where an upstream listens: "unix:/run/php/php8.4-fpm.sock" or "host:port".
struct Endpoint {
    bool unixSocket = false;
    std::string path;
    std::string host;
    int port = 0;

    static Endpoint parse(const std::string& spec);
    std::string describe() const;
};

// Whether ep accepts a connection within totalMs, trying every 50 ms: for a
// helper just started, which takes a moment to listen.
bool waitUntilAccepting(const Endpoint& ep, int totalMs);

// How long to wait: to connect, and for each read of the answer (between
// packets, as Apache's proxy timeout is).
struct Timeouts {
    int connectMs = 5000;
    int idleMs = 60000;
};

// Both of these block, so they run on a worker thread, and report what they
// read to the relay.  A refused or failed connection is a 503, as Apache's
// proxy answers; no answer in time is a 504.

// An HTTP request to an upstream server (fppd and its helpers).  target is
// the path and query as the client sent them, still encoded.
void relayHttp(const Endpoint& ep, const Timeouts& t, const std::string& method, const std::string& target,
               const HeaderList& headers, std::string_view body, Relay& relay);

// Where PHP's own messages go (a script's error_log(), its warnings): the
// file Apache's ErrorLog names, as Apache puts them there.  Unset, stderr.
void setErrorLog(const std::string& path);
void logError(const std::string& message);

// A CGI program run for one request, as Apache's ScriptAlias does: env is
// its environment, body its stdin; its headers and output go to the relay,
// its stderr to the error log.  Killed when nothing has come for t.idleMs.
void relayCgi(const std::string& program, const Timeouts& t, const HeaderList& env, std::string_view body, Relay& relay);

// A FastCGI request (php-fpm, php-cgi -b) with the given CGI parameters.
void relayFastCGI(const Endpoint& ep, const Timeouts& t, const HeaderList& params, std::string_view body, Relay& relay);

} // namespace frontdoor
