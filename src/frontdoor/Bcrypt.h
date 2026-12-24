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

// Whether hash, a bcrypt one ($2a$, $2b$ or $2y$, as PHP's password_hash() and
// htpasswd -B write), is password's.  For where the system's crypt() has none:
// macOS and Windows.
bool bcryptMatches(const std::string& password, const std::string& hash);

} // namespace frontdoor
