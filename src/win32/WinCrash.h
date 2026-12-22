#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <string>

// Writes a minidump into dumpDir when this process crashes, calls onCrash and
// ends the process with a crash's exit status.  Also for abort(), an uncaught
// C++ exception and the C runtime's own fatal errors.
void InstallWindowsCrashHandler(const std::string& dumpDir, void (*onCrash)());
