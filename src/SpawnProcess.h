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

#include <sys/types.h>

#include <string>
#include <vector>

// Starts a program without waiting for it.  On POSIX systems this is fork() and
// exec: everything the child needs is built first and it makes only
// async-signal-safe calls, since fppd is threaded and a child that allocates or
// logs can block forever on a lock another thread held at the fork.  Windows
// has no fork(), so it goes through CreateProcess there.
struct SpawnOptions {
    std::string program;           // a path, not searched for
    std::vector<std::string> args; // args[0] is what the program sees as its name
    // The whole environment ("NAME=value"); used only when setEnv is true.
    std::vector<std::string> env;
    bool setEnv = false;
    std::string dir; // working directory, "" for ours
    // Descriptors for the child's stdin, stdout and stderr, -1 for ours.
    int in = -1;
    int out = -1;
    int err = -1;
    // In a process group of its own: kill(-pid) reaches what it started too.
    bool ownGroup = false;
    // Without our other open files (CloseOpenFiles()).
    bool closeFiles = false;
    // Report a failed chdir() or exec on the child's stderr.
    bool reportErrors = false;
};

// The pid, for waitpid(), or -1 with errno set.  A program that can't be run
// is a child that exits with status 1 on POSIX systems and -1 on Windows.
pid_t SpawnProcess(const SpawnOptions& o);
