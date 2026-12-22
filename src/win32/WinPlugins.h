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

namespace FPPPlugins {
    class Plugin;
}

// On Windows FPP's own output plugins are linked into fppd rather than loaded
// from libraries of their own (see win32/CMakeLists.txt).  Returns the
// createPlugin() of the one whose library would have this file name
// ("libfpp-co-UDMX.dll"), or nullptr if there is none.
typedef FPPPlugins::Plugin* (*CreatePluginFunction)();
CreatePluginFunction FindBuiltinPlugin(const std::string& shlibName);
