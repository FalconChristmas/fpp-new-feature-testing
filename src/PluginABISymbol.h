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

// A function defined in a header that every module including it gets a copy of,
// exported so loadSHLIBPlugin() can ask the plugin for its own.
#ifdef PLATFORM_WINDOWS
// MSVC's linker refuses two objects that define the same weak symbol.
#define FPP_ABI_SYMBOL __declspec(dllexport) inline
#else
#define FPP_ABI_SYMBOL __attribute__((weak, visibility("default")))
#endif
