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

// Crash reports on Windows.
//
// Whatever is wrong with a process that crashed (its heap, its stack, a lock
// some thread holds) is also wrong for anything it does about it.  So fppd
// starts fpp-crashreport.exe (WinCrashReport.cpp) along with itself, which waits.
// At a crash fppd only says where the exception is: the other process reads the
// stacks out of it, ends it, then makes the report with
// scripts/generate_crash_report and sends it if the user's settings say so.  It
// also notices fppd ending in the ways no handler in it is called for, a stack
// buffer overrun for one.
//
// Also handles abort(), an uncaught C++ exception and the C runtime's own fatal
// errors.
//
// onCrash is called in fppd when its stacks have been read, on the thread that
// crashed, with the files for fppd_crash_context.log and fppd_crash_log_ring.log
// (-1 before SetCrashReportName()) and the exception.  It gets a few seconds.
void InstallWindowsCrashHandler(const std::string& mediaDir, void (*onCrash)(int contextFd, int ringFd, unsigned long exception, const void* address));

// There is one of these handlers to a process, and libraries put their own in
// its place (GraphicsMagick does, asked not to or not): call this after them.
void KeepWindowsCrashHandler();

// The report's file name up to the time ("fpp-Windows-<version>-<uuid>"), and
// the media directory, once the settings are loaded.
void SetCrashReportName(const std::string& mediaDir, const std::string& name);

// What the two processes share.  Both are built together, so this can change.
struct WindowsCrashInfo {
    volatile unsigned long thread; // 0 until there is a crash
    void* volatile exception;      // its EXCEPTION_POINTERS, in fppd
    char media[1024];
    char name[256];
};
