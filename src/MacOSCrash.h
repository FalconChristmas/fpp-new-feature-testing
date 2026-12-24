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

// What fppd's crash handler records on macOS, where there is no gdb to attach
// and no /proc to read.  Both can be called from a signal handler.

// Every thread's stack, written to `path` as gdb writes them, the calling
// thread's first.  `ctx` is the ucontext of the signal that thread took, or
// null for the stack it is on now.  Returns false if there is nothing in it.
bool MacOSWriteStacks(const char* path, void* ctx);

// The registers and code at the fault, the code addresses on the stack, and
// the loaded libraries.
void MacOSWriteCrashContext(int fd, void* ctx);
