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

// GET /api/system/status: fppd's own status with what the UI shows about the
// computer (interfaces, utilization, restart flags, a running update...).
//
// Much of the second half is still worked out by PHP, and starting PHP is most
// of what an answer costs on a small board.  So its answer is kept, and PHP is
// asked again only when a file it reads or a network address has changed, or,
// behind an answer already given, when it is a minute old.  What changes with
// nothing to tell of it (CPU, memory, uptime, disk space, the WiFi signal) is
// read here, and the plugins' icons are asked for on their own.

#include "Relay.h"
#include "Upstream.h"

#include <drogon/HttpRequest.h>

#include <functional>
#include <string>

namespace frontdoor {

struct HostStatusConfig {
    std::string www;
    std::string media;
    Endpoint fppd;
    // Asks PHP for /api/system/status with this query, for the given request;
    // the answer whole.
    std::function<drogon::HttpResponsePtr(const drogon::HttpRequestPtr&, const std::string& query)> php;
};

// Before drogon's app().run().
void setUpHostStatus(HostStatusConfig config);

// Whether a request with this query is one answered here: not one that asks
// for other players' status (?ip=).
bool hostStatusAnswers(const std::string& query);

// The answer, on a worker thread.  False when PHP is to answer as a whole:
// fppd is down (its answer then says why), or PHP gave no usable half.
bool answerHostStatus(const drogon::HttpRequestPtr& req, const std::string& query, const Callback& cb, const HeaderList& extras);

} // namespace frontdoor
