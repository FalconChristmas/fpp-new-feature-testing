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

#include "fpp-pch.h"

#include <sys/types.h>
#include <sys/wait.h>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include "SpawnProcess.h"
#include "common_mini.h"

#ifdef __APPLE__
#include <crt_externs.h>
#define SPAWN_ENVIRON (*_NSGetEnviron())
#elif !defined(PLATFORM_WINDOWS)
extern char** environ;
#define SPAWN_ENVIRON environ
#endif

static std::vector<char*> pointers(const std::vector<std::string>& v) {
    std::vector<char*> p;
    p.reserve(v.size() + 1);
    for (auto& s : v) {
        p.push_back(const_cast<char*>(s.c_str()));
    }
    p.push_back(nullptr);
    return p;
}

pid_t SpawnProcess(const SpawnOptions& o) {
    std::vector<char*> argv = pointers(o.args);
    std::vector<char*> envp = pointers(o.env);
#ifdef PLATFORM_WINDOWS
    // Children inherit no other files, and always get a group of their own.
    const int fds[3] = { o.in < 0 ? 0 : o.in, o.out < 0 ? 1 : o.out, o.err < 0 ? 2 : o.err };
    return fpp_spawn(o.program.c_str(), argv.data(), o.setEnv ? envp.data() : nullptr,
                     o.dir.empty() ? nullptr : o.dir.c_str(), fds);
#else
    static const char chdirFailed[] = "SpawnProcess: unable to change to the working directory\n";
    static const char execFailed[] = "SpawnProcess: unable to run the program\n";
    const char* program = o.program.c_str();
    const char* dir = o.dir.empty() ? nullptr : o.dir.c_str();
    char** env = o.setEnv ? envp.data() : SPAWN_ENVIRON;

    pid_t pid = fork();
    if (pid != 0) {
        return pid;
    }
    if (o.ownGroup) {
        setpgid(0, 0);
    }
    const int fds[3] = { o.in, o.out, o.err };
    for (int i = 0; i < 3; i++) {
        if (fds[i] >= 0 && fds[i] != i) {
            dup2(fds[i], i);
        }
    }
    for (int i = 0; i < 3; i++) {
        if (fds[i] > 2) {
            close(fds[i]);
        }
    }
    if (o.closeFiles) {
        CloseOpenFiles(0);
    }
    if (dir && chdir(dir)) {
        if (o.reportErrors) {
            (void)!write(2, chdirFailed, sizeof(chdirFailed) - 1);
        }
        _exit(EXIT_FAILURE);
    }
    execve(program, argv.data(), env);
    if (o.reportErrors) {
        (void)!write(2, execFailed, sizeof(execFailed) - 1);
    }
    _exit(EXIT_FAILURE);
#endif
}
