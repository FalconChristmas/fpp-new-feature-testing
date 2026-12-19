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

#include "Compress.h"

#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <list>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace frontdoor {

bool compressibleType(const std::string& contentType) {
    std::string t = contentType.substr(0, contentType.find(';'));
    while (!t.empty() && isspace((unsigned char)t.back())) {
        t.pop_back();
    }
    std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    static const char* types[] = { "text/html", "text/plain", "text/xml", "text/css", "text/javascript",
                                   "application/x-javascript", "application/javascript", "application/ecmascript",
                                   "application/rss+xml", "application/wasm", "application/xml",
                                   // etc/apache2.site
                                   "application/json", "application/json+ld", "application/manifest+json", "text/csv" };
    for (const char* x : types) {
        if (t == x) {
            return true;
        }
    }
    return false;
}

bool acceptsGzip(const std::string& ae) {
    // "gzip" as a token, unless it is refused with q=0.
    std::string s = ae;
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        size_t b = item.find_first_not_of(" \t");
        if (b == std::string::npos) {
            continue;
        }
        item = item.substr(b);
        std::string coding = item.substr(0, item.find_first_of("; \t"));
        if (coding != "gzip" && coding != "x-gzip") {
            continue;
        }
        size_t q = item.find("q=");
        return q == std::string::npos || std::atof(item.c_str() + q + 2) > 0;
    }
    return false;
}

namespace {

std::string gzipAll(const std::string& in) {
    z_stream z{};
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return "";
    }
    std::string out;
    out.resize(deflateBound(&z, (uLong)in.size()));
    z.next_in = (Bytef*)in.data();
    z.avail_in = (uInt)in.size();
    z.next_out = (Bytef*)out.data();
    z.avail_out = (uInt)out.size();
    int rc = deflate(&z, Z_FINISH);
    out.resize(out.size() - z.avail_out);
    deflateEnd(&z);
    return rc == Z_STREAM_END ? out : "";
}

struct Entry {
    std::string path;
    long long size;
    long long mtime;
    std::shared_ptr<const std::string> gz;
};
std::mutex cacheLock;
std::list<Entry> lru; // most recent first
size_t cachedBytes = 0;
constexpr size_t CACHE_MAX = 4 * 1024 * 1024;
constexpr long long FILE_MAX = 2 * 1024 * 1024;

} // namespace

std::shared_ptr<const std::string> gzippedFile(const std::string& path, const struct stat& st) {
#ifdef __APPLE__
    long long mtime = (long long)st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
#else
    long long mtime = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
#endif
    {
        std::lock_guard<std::mutex> l(cacheLock);
        for (auto it = lru.begin(); it != lru.end(); ++it) {
            if (it->path == path) {
                if (it->size == (long long)st.st_size && it->mtime == mtime) {
                    lru.splice(lru.begin(), lru, it);
                    return it->gz;
                }
                cachedBytes -= it->gz->size();
                lru.erase(it);
                break;
            }
        }
    }
    if (st.st_size > FILE_MAX) {
        // Large ones are compressed for each request, as Apache does.
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        auto gz = std::make_shared<const std::string>(gzipAll(ss.str()));
        return gz->empty() ? nullptr : gz;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return nullptr;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::string data = ss.str();
    if ((long long)data.size() != (long long)st.st_size) {
        return nullptr; // changed while read: the caller's headers no longer fit
    }
    auto gz = std::make_shared<const std::string>(gzipAll(data));
    if (gz->empty()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> l(cacheLock);
    lru.push_front({ path, (long long)st.st_size, mtime, gz });
    cachedBytes += gz->size();
    while (cachedBytes > CACHE_MAX && lru.size() > 1) {
        cachedBytes -= lru.back().gz->size();
        lru.pop_back();
    }
    return gz;
}

struct GzipStream::Impl {
    z_stream z{};
    bool ok = false;
};

GzipStream::GzipStream() :
    impl(std::make_unique<Impl>()) {
    impl->ok = deflateInit2(&impl->z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK;
}

GzipStream::~GzipStream() {
    if (impl->ok) {
        deflateEnd(&impl->z);
    }
}

static std::string run(z_stream& z, const char* data, size_t len, int flush) {
    std::string out;
    char buf[16384];
    z.next_in = (Bytef*)data;
    z.avail_in = (uInt)len;
    do {
        z.next_out = (Bytef*)buf;
        z.avail_out = sizeof(buf);
        int rc = deflate(&z, flush);
        out.append(buf, sizeof(buf) - z.avail_out);
        if (rc == Z_STREAM_END || rc == Z_STREAM_ERROR) {
            break;
        }
    } while (z.avail_out == 0 || z.avail_in > 0);
    return out;
}

std::string GzipStream::add(const char* data, size_t len) {
    return impl->ok ? run(impl->z, data, len, Z_SYNC_FLUSH) : std::string();
}

std::string GzipStream::finish() {
    return impl->ok ? run(impl->z, nullptr, 0, Z_FINISH) : std::string();
}

} // namespace frontdoor
