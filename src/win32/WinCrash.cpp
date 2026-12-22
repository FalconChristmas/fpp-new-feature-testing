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

#include <csignal>
#include <cstdlib>
#include <string>

namespace {
constexpr DWORD ABORTED = 0xE0465050;
constexpr DWORD HEAP_CORRUPTION = 0xC0000374;

WindowsCrashInfo* shared = nullptr;
HANDLE crashEvent = nullptr;
HANDLE capturedEvent = nullptr;
HANDLE reporter = nullptr;
int contextFd = -1;
int ringFd = -1;
void (*crashed)(int, int, unsigned long, const void*) = nullptr;
volatile LONG handling = 0; // the thread that is

// waitpid() takes the system's own codes (0xC...) for a crash; an uncaught C++
// exception or an abort is not one of them.
[[noreturn]] void end(DWORD code) {
    TerminateProcess(GetCurrentProcess(), (code & 0xF0000000) == 0xC0000000 ? code : 0xC0000409);
    Sleep(INFINITE);
    abort();
}

void callCrashed(DWORD code, const void* address) {
    __try {
        crashed(contextFd, ringFd, code, address);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Nothing here allocates: the heap may be what is broken, or locked.
LONG WINAPI onException(EXCEPTION_POINTERS* e) {
    const LONG me = (LONG)GetCurrentThreadId();
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    const LONG first = InterlockedCompareExchange(&handling, me, 0);
    if (first == me) {
        end(code); // the handler itself crashed
    } else if (first) {
        Sleep(INFINITE); // another thread is at it
    }
    if (shared && reporter) {
        shared->exception = e;
        shared->thread = (DWORD)me;
        SetEvent(crashEvent);
        HANDLE h[2] = { capturedEvent, reporter };
        WaitForMultipleObjects(2, h, FALSE, 90000);
    }
    if (crashed) {
        callCrashed(code, e->ExceptionRecord->ExceptionAddress);
    }
    end(code);
}
// For two that may never get as far as the filter above: the heap ends the
// process by itself after raising its own, and with no stack left the search
// for a handler can fail.  Nothing recovers from either.
LONG CALLBACK onAnyException(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    return code == HEAP_CORRUPTION || code == EXCEPTION_STACK_OVERFLOW ? onException(e) : EXCEPTION_CONTINUE_SEARCH;
}
void aborted() {
    RaiseException(ABORTED, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}

void copyTo(char* to, size_t size, const std::string& s) {
    if (s.size() < size) {
        memcpy(to, s.c_str(), s.size() + 1);
    }
}

void startReporter() {
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), nullptr, TRUE };
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(WindowsCrashInfo), nullptr);
    shared = map ? (WindowsCrashInfo*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(WindowsCrashInfo)) : nullptr;
    crashEvent = CreateEventW(&inherit, TRUE, FALSE, nullptr);
    capturedEvent = CreateEventW(&inherit, TRUE, FALSE, nullptr);
    HANDLE self = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, 0, TRUE, DUPLICATE_SAME_ACCESS);
    if (!shared || !crashEvent || !capturedEvent || !self) {
        return;
    }
    std::wstring exe(32768, L'\0');
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), (DWORD)exe.size()));
    exe.resize(exe.find_last_of(L'\\') + 1);
    exe += L"fpp-crashreport.exe";
    HANDLE give[4] = { map, crashEvent, capturedEvent, self };
    std::wstring cmd = L"\"" + exe + L"\"";
    for (HANDLE h : give) {
        cmd += L" " + std::to_wstring((uintptr_t)h);
    }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::string attributes(size, '\0');
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attributes.data();
    PROCESS_INFORMATION pi = {};
    if (InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) &&
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, give, sizeof(give), nullptr, nullptr) &&
        CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                       nullptr, nullptr, &si.StartupInfo, &pi)) {
        CloseHandle(pi.hThread);
        reporter = pi.hProcess;
    } else {
        fprintf(stderr, "Could not start fpp-crashreport.exe (error %lu): crashes will not be reported\n", GetLastError());
    }
    // Only for the reporter: nothing else fppd starts may hold on to these.
    CloseHandle(self);
    for (HANDLE h : { map, crashEvent, capturedEvent }) {
        SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
    }
}
} // namespace

void InstallWindowsCrashHandler(const std::string& mediaDir, void (*onCrash)(int, int, unsigned long, const void*)) {
    crashed = onCrash;
    if (!shared) {
        startReporter();
        AddVectoredExceptionHandler(1, onAnyException);
    }
    if (shared) {
        copyTo(shared->media, sizeof(shared->media), mediaDir);
    }
    // No message boxes: nobody may be there to close one.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    // Room for the handler after a stack overflow, on the main thread.
    ULONG stack = 65536;
    SetThreadStackGuarantee(&stack);
    KeepWindowsCrashHandler();
    signal(SIGABRT, [](int) { aborted(); });
    _set_purecall_handler(aborted);
}

void KeepWindowsCrashHandler() {
    SetUnhandledExceptionFilter(onException);
}

void SetCrashReportName(const std::string& mediaDir, const std::string& name) {
    if (!shared) {
        return;
    }
    copyTo(shared->media, sizeof(shared->media), mediaDir);
    copyTo(shared->name, sizeof(shared->name), name);
    if (contextFd < 0) {
        // Opened now, as opening a file allocates.  The reporter removes them.
        std::string dir = mediaDir + "/tmp/crash-" + std::to_string(GetCurrentProcessId());
        mkdir((mediaDir + "/tmp").c_str(), 0775);
        mkdir(dir.c_str(), 0775);
        contextFd = open((dir + "/fppd_crash_context.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ringFd = open((dir + "/fppd_crash_log_ring.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
}
