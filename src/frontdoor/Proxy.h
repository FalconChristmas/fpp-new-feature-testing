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

#include <functional>
#include <string>

namespace frontdoor {

// Where a request under /proxy/ goes, by the rules Apache's <Directory
// "/opt/fpp/www/proxy"> applies: its own, then the saved proxies'
// (config/proxy-config.conf) and the DHCP subnets' (config/dhcp-proxy-
// config.conf), which PHP and fppinit write in mod_rewrite's syntax.
struct ProxyRoute {
    enum Kind {
        None,      // no rule took it: the file under www, as Apache maps it
        Forbidden, // 403
        Redirect,  // status, location
        Http,      // host, port, target
        WebSocket  // host, port, target
    } kind = None;
    int status = 0;
    std::string location;
    std::string host;
    int port = 80;
    // The path and query to ask the upstream for, escaped.
    std::string target;
};

struct ProxyRequest {
    // As the request line has it: escaped, dot segments and all.
    std::string rawPath;
    // Decoded and normalized, as Apache's REQUEST_URI.
    std::string path;
    std::string query;
    std::string method;
    std::function<std::string(const std::string&)> header; // lower-case name
};

// mediaDir holds config/; its two files are read again when they change.
ProxyRoute routeProxy(const ProxyRequest& req, const std::string& mediaDir);

// The site config whose /proxy block holds the rules (etc/apache2.site,
// beside www).
void setProxySiteConfig(const std::string& path);

// Escapes as mod_rewrite escapes a substitution (ap_escape_uri).
std::string escapeUriPath(const std::string& s);

} // namespace frontdoor
