#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <string>
#include <utility>
#include <vector>

pid_t RunScript(std::string script, std::string scriptArgs);
pid_t RunScript(std::string script, std::string scriptArgs, std::vector<std::pair<std::string, std::string>> envVars);

struct SpawnOptions;
// base with whichever script extension there is a file for, or with none; ""
// when there is no such file.
std::string FindScript(const std::string& base);
// Sets o up to run args, a script's path and its arguments, with the
// environment user and plugin scripts get.
void UseEventScript(SpawnOptions& o, const std::vector<std::string>& args);
