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

// /proxy/<host>/: the rules Apache applies there, read from where Apache
// reads them.
//
// The rules for /proxy are mod_rewrite rules: the fixed ones in
// etc/apache2.site's <Directory "/opt/fpp/www/proxy"> block, and the ones
// that block includes, which the Proxies page (config/proxy-config.conf) and
// fppinit's DHCP server (config/dhcp-proxy-config.conf) write.  Rather than
// a second copy of what they mean, this runs them: the small part of
// mod_rewrite they use (RewriteCond and RewriteRule; the variables HTTP:,
// REQUEST_URI and THE_REQUEST; the flags NC, OR, P, R, F, L and NE).  So a
// file written by an older FPP, or by a newer Proxies page, means here what
// it means to Apache.  The files are read again when they change, as Apache
// reads them again on the graceful reload PHP asks for.

#include "Proxy.h"

#include <sys/stat.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <vector>

namespace frontdoor {

std::string escapeUriPath(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    static const std::string keep = "/$-_.+!*'(),:@&=~";
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || keep.find((char)c) != std::string::npos) {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

namespace {

struct Cond {
    std::string test;
    std::regex re;
    bool negate = false;
    bool orNext = false;
};

struct Rule {
    std::vector<Cond> conds;
    std::regex re;
    bool negate = false;
    std::string subst;
    bool proxy = false;
    bool forbidden = false;
    int redirect = 0;
    bool noEscape = false;
};

// Splits a directive line into words; a word in double quotes may hold
// spaces, as Apache's do.
std::vector<std::string> words(const std::string& line) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace((unsigned char)line[i])) {
            ++i;
        }
        if (i >= line.size()) {
            break;
        }
        std::string w;
        if (line[i] == '"') {
            ++i;
            while (i < line.size() && line[i] != '"') {
                if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '"') {
                    ++i;
                }
                w.push_back(line[i++]);
            }
            ++i;
        } else {
            while (i < line.size() && !isspace((unsigned char)line[i])) {
                w.push_back(line[i++]);
            }
        }
        out.push_back(w);
    }
    return out;
}

std::vector<std::string> flagList(const std::string& w) {
    std::vector<std::string> out;
    if (w.size() < 2 || w.front() != '[' || w.back() != ']') {
        return out;
    }
    std::stringstream ss(w.substr(1, w.size() - 2));
    std::string f;
    while (std::getline(ss, f, ',')) {
        for (auto& c : f) {
            c = (char)toupper((unsigned char)c);
        }
        out.push_back(f);
    }
    return out;
}

struct RuleSet {
    std::vector<Rule> rules;
};

class Parser {
public:
    explicit Parser(std::string media) :
        media(std::move(media)) {}

    // One line of a rules file.  IncludeOptional names another file, read in
    // its place.
    void line(const std::string& raw, int depth, std::vector<std::string>& files) {
        auto w = words(raw);
        if (w.empty() || w[0][0] == '#') {
            return;
        }
        std::string d = w[0];
        if (d == "RewriteCond" && w.size() >= 3) {
            Cond c;
            c.test = w[1];
            std::string pat = w[2];
            if (!pat.empty() && pat[0] == '!') {
                c.negate = true;
                pat = pat.substr(1);
            }
            bool icase = false;
            if (w.size() >= 4) {
                for (auto& f : flagList(w[3])) {
                    icase |= f == "NC" || f == "NOCASE";
                    c.orNext |= f == "OR" || f == "ORNEXT";
                }
            }
            if (!compile(pat, icase, c.re)) {
                pendingBad = true;
                return;
            }
            pending.push_back(std::move(c));
        } else if (d == "RewriteRule" && w.size() >= 3) {
            Rule r;
            r.conds = std::move(pending);
            pending.clear();
            bool bad = pendingBad;
            pendingBad = false;
            std::string pat = w[1];
            if (!pat.empty() && pat[0] == '!') {
                r.negate = true;
                pat = pat.substr(1);
            }
            r.subst = w[2];
            bool icase = false;
            if (w.size() >= 4) {
                for (auto& f : flagList(w[3])) {
                    icase |= f == "NC" || f == "NOCASE";
                    r.proxy |= f == "P" || f == "PROXY";
                    r.forbidden |= f == "F" || f == "FORBIDDEN";
                    r.noEscape |= f == "NE" || f == "NOESCAPE";
                    if (f == "R" || f == "REDIRECT") {
                        r.redirect = 302;
                    } else if (f.rfind("R=", 0) == 0) {
                        r.redirect = std::atoi(f.c_str() + 2);
                    }
                }
            }
            if (bad || !compile(pat, icase, r.re)) {
                return; // a rule this cannot read is left out, as a whole
            }
            set.rules.push_back(std::move(r));
        } else if (d == "IncludeOptional" && w.size() >= 2 && depth < 4) {
            std::string path = w[1];
            // The site config names the media directory as installed.
            static const std::string installed = "/home/fpp/media/";
            if (path.rfind(installed, 0) == 0) {
                path = media + "/" + path.substr(installed.size());
            }
            file(path, depth + 1, files);
        }
    }

    void file(const std::string& path, int depth, std::vector<std::string>& files) {
        files.push_back(path);
        std::ifstream in(path);
        std::string l;
        while (std::getline(in, l)) {
            line(l, depth, files);
        }
    }

    RuleSet set;

private:
    static bool compile(const std::string& pat, bool icase, std::regex& out) {
        try {
            auto flags = std::regex::ECMAScript | std::regex::optimize;
            if (icase) {
                flags |= std::regex::icase;
            }
            out = std::regex(pat, flags);
            return true;
        } catch (const std::regex_error& e) {
            fprintf(stderr, "fpp-frontdoor: /proxy rule pattern not understood, left out: %s (%s)\n", pat.c_str(), e.what());
            return false;
        }
    }

    std::string media;
    std::vector<Cond> pending;
    bool pendingBad = false;
};

// The <Directory "/opt/fpp/www/proxy"> block of the site config: its
// rewrite rules and what they include.
RuleSet load(const std::string& site, const std::string& media, std::vector<std::string>& files) {
    Parser p(media);
    files.push_back(site);
    std::ifstream in(site);
    std::string l;
    bool inBlock = false;
    while (std::getline(in, l)) {
        auto w = words(l);
        if (w.empty()) {
            continue;
        }
        if (!inBlock) {
            inBlock = w[0] == "<Directory" && w.size() >= 2 && (w[1] == "/opt/fpp/www/proxy>" || w[1] == "/opt/fpp/www/proxy");
            continue;
        }
        if (w[0] == "</Directory>") {
            break;
        }
        // <If> sections in the block are output filters, not rewrites.
        p.line(l, 0, files);
    }
    return std::move(p.set);
}

std::string expand(const std::string& s, const ProxyRequest& req, const std::smatch& rule, const std::smatch* cond) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if ((c == '$' || c == '%') && i + 1 < s.size() && isdigit((unsigned char)s[i + 1])) {
            int n = s[i + 1] - '0';
            const std::smatch* m = c == '$' ? &rule : cond;
            if (m && n < (int)m->size()) {
                out += (*m)[n].str();
            }
            ++i;
        } else if (c == '%' && i + 1 < s.size() && s[i + 1] == '{') {
            size_t end = s.find('}', i);
            if (end == std::string::npos) {
                out += s.substr(i);
                break;
            }
            std::string var = s.substr(i + 2, end - i - 2);
            if (var.rfind("HTTP:", 0) == 0) {
                std::string name = var.substr(5);
                for (auto& ch : name) {
                    ch = (char)tolower((unsigned char)ch);
                }
                out += req.header(name);
            } else if (var == "REQUEST_URI") {
                out += req.path;
            } else if (var == "THE_REQUEST") {
                out += req.method + " " + req.rawPath + (req.query.empty() ? "" : "?" + req.query) + " HTTP/1.1";
            } else if (var == "QUERY_STRING") {
                out += req.query;
            }
            i = end;
        } else if (c == '\\' && i + 1 < s.size() && (s[i + 1] == '$' || s[i + 1] == '%')) {
            out.push_back(s[++i]);
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// "http://host:port/path" into its parts.
bool splitUrl(const std::string& url, ProxyRoute& r) {
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) {
        return false;
    }
    std::string rest = url.substr(scheme + 3);
    size_t slash = rest.find('/');
    std::string hostport = rest.substr(0, slash);
    r.target = slash == std::string::npos ? "/" : rest.substr(slash);
    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        r.host = hostport.substr(0, colon);
        r.port = colon + 1 < hostport.size() ? std::atoi(hostport.c_str() + colon + 1) : 80;
    } else {
        r.host = hostport;
        r.port = 80;
    }
    if (r.port <= 0 || r.port > 65535 || r.host.empty()) {
        return false;
    }
    return true;
}

struct Cache {
    std::mutex lock;
    std::string site;
    std::string media;
    std::vector<std::string> files;
    std::vector<int64_t> mtimes;
    std::shared_ptr<const RuleSet> rules;
};
Cache cache;

// In nanoseconds: the Proxies page can save twice within a second.  A file
// that is not there (yet) counts as changed when it appears.
int64_t mtimeOf(const std::string& f) {
    struct stat st;
    if (::stat(f.c_str(), &st) != 0) {
        return -1;
    }
#ifdef __APPLE__
    return (int64_t)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#else
    return (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
}

std::shared_ptr<const RuleSet> rulesFor(const std::string& site, const std::string& media) {
    std::lock_guard<std::mutex> l(cache.lock);
    bool fresh = cache.rules && cache.site == site && cache.media == media;
    for (size_t i = 0; fresh && i < cache.files.size(); ++i) {
        fresh = mtimeOf(cache.files[i]) == cache.mtimes[i];
    }
    if (!fresh) {
        std::vector<std::string> files;
        auto set = std::make_shared<RuleSet>(load(site, media, files));
        cache.files = files;
        cache.mtimes.clear();
        for (auto& f : files) {
            cache.mtimes.push_back(mtimeOf(f));
        }
        cache.site = site;
        cache.media = media;
        cache.rules = set;
    }
    return cache.rules;
}

} // namespace

namespace {
std::string g_siteConfig = "/opt/fpp/etc/apache2.site";
}

void setProxySiteConfig(const std::string& path) {
    g_siteConfig = path;
}

ProxyRoute routeProxy(const ProxyRequest& req, const std::string& mediaDir) {
    ProxyRoute out;
    auto rules = rulesFor(g_siteConfig, mediaDir);
    // Per-directory rules match the path below the directory.
    std::string rel = req.path.size() > 7 ? req.path.substr(7) : "";
    for (auto& r : rules->rules) {
        std::smatch rm;
        bool matched = std::regex_search(rel, rm, r.re);
        if (matched == r.negate) {
            continue;
        }
        std::smatch lastCond;
        std::string lastTest; // what lastCond refers into
        bool haveCond = false;
        bool ok = true;
        bool orChain = false; // the previous condition said OR and was true
        for (size_t i = 0; i < r.conds.size(); ++i) {
            auto& c = r.conds[i];
            if (orChain) {
                orChain = c.orNext;
                continue;
            }
            std::string test = expand(c.test, req, rm, haveCond ? &lastCond : nullptr);
            bool m = std::regex_search(test, c.re);
            bool pass = m != c.negate;
            if (m && !c.negate) {
                // %N refers to the last condition that matched.
                lastTest = std::move(test);
                std::regex_search(lastTest, lastCond, c.re);
                haveCond = true;
            }
            if (c.orNext) {
                if (pass) {
                    orChain = true;
                } else if (i + 1 == r.conds.size()) {
                    ok = false;
                }
                continue;
            }
            if (!pass) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            continue;
        }
        if (r.forbidden) {
            out.kind = ProxyRoute::Forbidden;
            out.status = 403;
            return out;
        }
        if (r.subst == "-") {
            continue;
        }
        std::string to = expand(r.subst, req, rm, haveCond ? &lastCond : nullptr);
        if (r.redirect) {
            out.kind = ProxyRoute::Redirect;
            out.status = r.redirect;
            // A relative substitution is below the directory.
            out.location = (to.find("://") != std::string::npos || (!to.empty() && to[0] == '/')) ? to : "/proxy/" + to;
            if (!r.noEscape) {
                out.location = escapeUriPath(out.location);
            }
            if (!req.query.empty() && out.location.find('?') == std::string::npos) {
                out.location += "?" + req.query;
            }
            return out;
        }
        if (r.proxy) {
            if (!r.noEscape) {
                to = escapeUriPath(to);
            }
            if (!splitUrl(to, out)) {
                out.kind = ProxyRoute::Forbidden;
                out.status = 403;
                return out;
            }
            out.kind = to.rfind("ws://", 0) == 0 ? ProxyRoute::WebSocket : ProxyRoute::Http;
            if (to.rfind("ws://", 0) != 0 && to.rfind("http://", 0) != 0) {
                out.kind = ProxyRoute::Forbidden; // https:// and the like: not ours
                out.status = 403;
                return out;
            }
            if (!req.query.empty() && out.target.find('?') == std::string::npos) {
                out.target += "?" + req.query;
            }
            return out;
        }
        // A substitution that is neither: Apache would map it to a file and
        // go on; none of FPP's rules do this.
    }
    return out;
}

} // namespace frontdoor
