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

#include "WinCrash.h"
#include "include/fpp_posix.h"

#include <dbghelp.h>
#include <csignal>
#include <cstdlib>
#include <ctime>

namespace {
std::string directory;
void (*crashed)() = nullptr;
volatile LONG handling = 0;
constexpr DWORD ABORTED = 0xE0465050;

LONG WINAPI onException(EXCEPTION_POINTERS* e) {
    if (InterlockedExchange(&handling, 1)) {
        Sleep(INFINITE); // another thread is at it, or the handler itself crashed
    }
    // Everything on this stack is fixed size: the heap may be what is broken.
    char file[1024];
    time_t now = time(nullptr);
    struct tm t = {};
    localtime_s(&t, &now);
    snprintf(file, sizeof(file), "%s/fpp-Windows-%04d-%02d-%02d_%02d-%02d-%02d.dmp", directory.c_str(),
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    HANDLE f = CreateFileA(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION x = { GetCurrentThreadId(), e, FALSE };
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                          (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory),
                          &x, nullptr, nullptr);
        CloseHandle(f);
    }
    char msg[1200];
    int n = snprintf(msg, sizeof(msg), "Crashed: exception 0x%08lx at %p, dump in %s\n",
                     e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress, file);
    DWORD done;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, (DWORD)n, &done, nullptr);
    if (crashed) {
        crashed();
    }
    DWORD code = e->ExceptionRecord->ExceptionCode;
    // waitpid() takes the system's own codes (0xC...) for a crash; an uncaught
    // C++ exception or an abort is not one of them.
    TerminateProcess(GetCurrentProcess(), (code & 0xF0000000) == 0xC0000000 ? code : 0xC0000409);
    return EXCEPTION_EXECUTE_HANDLER;
}
void aborted() {
    RaiseException(ABORTED, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}
} // namespace

void InstallWindowsCrashHandler(const std::string& dumpDir, void (*onCrash)()) {
    directory = dumpDir;
    crashed = onCrash;
    CreateDirectoryA(directory.c_str(), nullptr);
    // No message boxes: nobody may be there to close one.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    SetUnhandledExceptionFilter(onException);
    signal(SIGABRT, [](int) { aborted(); });
    _set_purecall_handler(aborted);
}
