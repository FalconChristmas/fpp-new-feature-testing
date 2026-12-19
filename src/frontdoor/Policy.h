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

#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

#include <string>

namespace frontdoor {

// The cross-site gate at the top of etc/apache2.site: true for a request
// another site's page started that it must not, which is refused (403) in
// front of every page, the API and the routes passed on to fppd.  path is
// the request's path decoded and normalized, as Apache's REQUEST_URI.
bool refusedCrossSite(const drogon::HttpRequestPtr& req, const std::string& path);

// The headers etc/apache2.site puts on answers: X-Content-Type-Options,
// X-XSS-Protection, and the Content-Security-Policy from the generated
// etc/apache2.csp (read again when ManageApacheContentPolicy.sh rewrites
// it).  For every response, just before it is sent.
void setCspFile(const std::string& path);
void addSecurityHeaders(const drogon::HttpRequestPtr& req, const drogon::HttpResponsePtr& resp);

// The file that answers a request: a static file, the PHP script, or the
// upstream path a request is passed on to.  Apache's <FilesMatch> sections
// test its name: the CSP is not put on scripts, stylesheets, data and the
// like.  Unset, the request's path.
void setAnswerFile(const drogon::HttpRequestPtr& req, const std::string& file);

// Who may have a page: etc/apache2.site's Require rules and the UI
// password (config/ui-password-config.conf, config/.htpasswd, both read
// again when they change).  A local client -- on loopback, or on the
// server's own address -- that did not come through /proxy/ needs no
// password; /proxy/ and /git/ need none at all; /localonly is for local
// clients only.  path is decoded and normalized.
enum class Access {
    Granted,
    Forbidden,   // 403
    NeedPassword // 401, with a Basic challenge
};
void setMediaDir(const std::string& media);
Access checkAccess(const drogon::HttpRequestPtr& req, const std::string& path);

// virtualdisplay_assets holds files anyone with the file API can write: an
// answer from there is sandboxed, so an uploaded page runs no script with
// this player's origin.
void setSandboxed(const drogon::HttpRequestPtr& req);

} // namespace frontdoor
