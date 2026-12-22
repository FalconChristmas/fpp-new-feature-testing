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

#include "WinPlugins.h"

#include <algorithm>
#include <map>

// CMakeLists.txt gives the list as X(name) X(name) ...
#define X(name) extern "C" FPPPlugins::Plugin* createPlugin_##name();
FPP_BUILTIN_PLUGINS
#undef X

CreatePluginFunction FindBuiltinPlugin(const std::string& shlibName) {
#define X(name) { #name, createPlugin_##name },
    static const std::map<std::string, CreatePluginFunction> plugins = { FPP_BUILTIN_PLUGINS };
#undef X
    static const std::string prefix = "libfpp-co-";
    static const std::string suffix = ".dll";
    if (shlibName.size() <= prefix.size() + suffix.size() || !shlibName.starts_with(prefix) || !shlibName.ends_with(suffix)) {
        return nullptr;
    }
    std::string name = shlibName.substr(prefix.size(), shlibName.size() - prefix.size() - suffix.size());
    // CMakeLists.txt's names have _ where the libraries' have -
    std::replace(name.begin(), name.end(), '-', '_');
    auto it = plugins.find(name);
    return it == plugins.end() ? nullptr : it->second;
}
