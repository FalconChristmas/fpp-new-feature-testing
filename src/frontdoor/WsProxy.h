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

#include <string>

namespace frontdoor {

// Passes the WebSockets Apache passes on: /fppdws and everything under it
// to fppd, /ws to fppd's WLED-compatible listener (etc/apache2.site's
// ProxyPass lines), and /proxy/<host>/ to the hosts the /proxy rules pass
// WebSockets to (see Proxy.h).  Call before drogon's app().run().
void registerWebSocketProxy(const std::string& fppdHost, int fppdPort, const std::string& mediaDir);

// Sockets passed on now, for the status page.
int openWebSockets();

} // namespace frontdoor
