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

#include <sys/stat.h>

#include <memory>
#include <string>

namespace frontdoor {

// Compression as Apache's mod_deflate does it for FPP: the types Debian's
// deflate.conf lists plus the JSON ones etc/apache2.site adds, gzip only,
// "Vary: Accept-Encoding" on every answer of those types, and the answer's
// ETag unchanged (DeflateAlterETag NoChange), so a compressed file still
// revalidates to a 304.

// contentType as sent, parameters and all.
bool compressibleType(const std::string& contentType);
bool acceptsGzip(const std::string& acceptEncoding);

// A file's gzipped bytes, made once and kept while the file is unchanged
// (by its size and mtime): a BeagleBone should not compress fpp.js again for
// every page.  A few megabytes at most; nullptr when it cannot.
std::shared_ptr<const std::string> gzippedFile(const std::string& path, const struct stat& st);

// gzip as a stream, flushed at each piece so a page that streams its
// progress is seen to progress.
class GzipStream {
public:
    GzipStream();
    ~GzipStream();
    std::string add(const char* data, size_t len);
    std::string finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace frontdoor
