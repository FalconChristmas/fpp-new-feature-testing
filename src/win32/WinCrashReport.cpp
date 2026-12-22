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

// fpp-crashreport.exe: see WinCrash.h.

#include "WinCrash.h"
#include "include/fpp_posix.h"

#include <dbghelp.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
constexpr int REPORT_SECONDS = 300;
constexpr int UPLOAD_SECONDS = 90;
constexpr int MAX_FRAMES = 128;
constexpr int MAX_THREADS = 256;

HANDLE fppd = nullptr;

template<typename... A>
std::string format(const char* f, A... a) {
    std::string s(snprintf(nullptr, 0, f, a...), '\0');
    snprintf(s.data(), s.size() + 1, f, a...);
    return s;
}

bool readMemory(const void* from, void* to, size_t size) {
    SIZE_T got = 0;
    return ReadProcessMemory(fppd, from, to, size, &got) && got == size;
}
template<typename T>
bool readMemory(const void* from, T& to) {
    return readMemory(from, &to, sizeof(T));
}

std::string utf8(const wchar_t* w) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), (int)s.size(), nullptr, nullptr);
    s.resize(strlen(s.c_str()));
    return s;
}

// The user's name is in the path of whatever is installed in their profile, and
// these files go into reports of stack traces only: just the file's name.
std::string fileName(const std::string& path) {
    return path.substr(path.find_last_of("/\\") + 1);
}
// And of a source file, from FPP's src down.
std::string sourceName(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    size_t src = path.rfind("/src/");
    return src == std::string::npos ? fileName(path) : path.substr(src + 1);
}

struct Module {
    DWORD64 base;
    DWORD size;
    std::string name;
    std::string line;
};
std::vector<Module> modules;

std::string fileVersion(const wchar_t* path) {
    DWORD size = GetFileVersionInfoSizeW(path, nullptr);
    std::string data(size, '\0');
    VS_FIXEDFILEINFO* v = nullptr;
    UINT len = 0;
    if (!size || !GetFileVersionInfoW(path, 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", (void**)&v, &len) || !len) {
        return "-";
    }
    return format("%u.%u.%u.%u", HIWORD(v->dwFileVersionMS), LOWORD(v->dwFileVersionMS), HIWORD(v->dwFileVersionLS), LOWORD(v->dwFileVersionLS));
}

void loadModules() {
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    std::wstring dir(32768, L'\0');
    dir.resize(GetModuleFileNameW(nullptr, dir.data(), (DWORD)dir.size()));
    dir.resize(dir.find_last_of(L'\\'));
    // Only what FPP came with: never a symbol server.
    SymInitializeW(fppd, dir.c_str(), FALSE);
    std::vector<HMODULE> h(2048);
    DWORD bytes = 0;
    if (!EnumProcessModulesEx(fppd, h.data(), (DWORD)(h.size() * sizeof(HMODULE)), &bytes, LIST_MODULES_ALL)) {
        return;
    }
    h.resize(std::min<size_t>(h.size(), bytes / sizeof(HMODULE)));
    for (HMODULE m : h) {
        MODULEINFO info = {};
        wchar_t path[4096] = L"";
        GetModuleInformation(fppd, m, &info, sizeof(info));
        GetModuleFileNameExW(fppd, m, path, 4096);
        SymLoadModuleExW(fppd, nullptr, path, nullptr, (DWORD64)m, info.SizeOfImage, nullptr, 0);
        // The time stamp and size are what a symbol server finds a file by.
        IMAGE_DOS_HEADER dos = {};
        IMAGE_NT_HEADERS nt = {};
        if (readMemory(m, dos)) {
            readMemory((const char*)m + dos.e_lfanew, nt);
        }
        Module mod = { (DWORD64)m, info.SizeOfImage, fileName(utf8(path)), "" };
        mod.line = format("%012llx-%012llx %s %s %08lX%lx\n", mod.base, mod.base + mod.size, mod.name.c_str(), fileVersion(path).c_str(),
                          nt.FileHeader.TimeDateStamp, nt.OptionalHeader.SizeOfImage);
        modules.push_back(mod);
    }
    std::sort(modules.begin(), modules.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
}

std::string where(DWORD64 pc) {
    for (auto& m : modules) {
        if (pc >= m.base && pc < m.base + m.size) {
            return format("%s+0x%llx", m.name.c_str(), pc - m.base);
        }
    }
    return "unknown";
}

// Without a module's symbols a name is that of the nearest export before the
// address, however far: right only if the function there starts at it.
bool isFunctionAt(DWORD64 symbol, DWORD64 pc) {
    IMAGEHLP_MODULEW64 m = { sizeof(m) };
    if (!SymGetModuleInfoW64(fppd, pc, &m) || m.SymType != SymExport) {
        return true;
    }
    auto* f = (IMAGE_RUNTIME_FUNCTION_ENTRY*)SymFunctionTableAccess64(fppd, pc);
    return f ? m.BaseOfImage + f->BeginAddress == symbol : symbol == pc;
}

// As gdb writes a frame, which is what reads these reports.
std::string frame(int n, DWORD64 pc, DWORD inlined, bool call) {
    // A return address is the next line's as often as not.
    DWORD64 at = call && pc ? pc - 1 : pc;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 2048] = {};
    SYMBOL_INFO* sym = (SYMBOL_INFO*)buf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 2047;
    DWORD64 off = 0;
    std::string s = format("#%-2d 0x%016llx in ", n, pc);
    if (SymFromInlineContext(fppd, at, inlined, &off, sym) && sym->Name[0] && isFunctionAt(sym->Address, at)) {
        s += std::string(sym->Name) + " ()";
    } else {
        s += "?? ()";
    }
    IMAGEHLP_LINE64 line = { sizeof(line) };
    DWORD lineOff = 0;
    if (SymGetLineFromInlineContext(fppd, at, inlined, 0, &lineOff, &line) && line.FileName) {
        s += " at " + sourceName(line.FileName) + ":" + std::to_string(line.LineNumber);
    }
    return s + " from " + where(pc) + "\n";
}

std::string stack(HANDLE thread, CONTEXT context) {
    STACKFRAME_EX f = {};
    f.StackFrameSize = sizeof(f);
    f.InlineFrameContext = INLINE_FRAME_CONTEXT_INIT;
    f.AddrPC = { context.Rip, 0, AddrModeFlat };
    f.AddrFrame = { context.Rbp, 0, AddrModeFlat };
    f.AddrStack = { context.Rsp, 0, AddrModeFlat };
    // A call through a bad pointer: there is nothing to unwind from, but the
    // return address is on the top of the stack.
    std::string s;
    int n = 0;
    char probe;
    if (!readMemory((const void*)context.Rip, probe)) {
        s += frame(n++, context.Rip, 0, false);
        DWORD64 ret = 0;
        if (readMemory((const void*)context.Rsp, ret)) {
            context.Rip = f.AddrPC.Offset = ret;
            context.Rsp += 8;
            f.AddrStack.Offset += 8;
        }
    }
    bool call = n > 0;
    for (; n < MAX_FRAMES; n++) {
        if (!StackWalkEx(IMAGE_FILE_MACHINE_AMD64, fppd, thread, &f, &context, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr, SYM_STKWALK_DEFAULT) ||
            !f.AddrPC.Offset) {
            break;
        }
        s += frame(n, f.AddrPC.Offset, f.InlineFrameContext, call);
        // An inlined function's frame has the address of the one it is in.
        // Its second byte is the type, which has 2 set for one of those.
        if (!(f.InlineFrameContext >> 8 & 2)) {
            call = true;
        }
    }
    return s + "\n";
}

std::string threadTitle(int n, DWORD id, HANDLE thread) {
    PWSTR name = nullptr;
    std::string title;
    if (SUCCEEDED(GetThreadDescription(thread, &name)) && name) {
        title = utf8(name);
        LocalFree(name);
    }
    return format("Thread %d (Thread 0x%lx (LWP %lu) \"%s\"):\n", n, id, id, title.c_str());
}

std::string allStacks(DWORD crashedThread, const CONTEXT* context) {
    std::string s;
    int n = 1;
    DWORD access = THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION;
    if (crashedThread && context) {
        HANDLE t = OpenThread(access, FALSE, crashedThread);
        s += threadTitle(n++, crashedThread, t) + stack(t, *context);
        CloseHandle(t);
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 e = { sizeof(e) };
    DWORD pid = GetProcessId(fppd);
    for (BOOL more = Thread32First(snap, &e); more && n <= MAX_THREADS; more = Thread32Next(snap, &e)) {
        HANDLE t = e.th32OwnerProcessID == pid && e.th32ThreadID != crashedThread ? OpenThread(access, FALSE, e.th32ThreadID) : nullptr;
        if (!t) {
            continue;
        }
        if (SuspendThread(t) != (DWORD)-1) {
            alignas(16) CONTEXT c = {};
            c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(t, &c)) {
                s += threadTitle(n++, e.th32ThreadID, t) + stack(t, c);
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return s;
}

// The type of a C++ exception, from the compiler's own record of it.  Not its
// what(), which can hold anything.
std::string thrownType(const EXCEPTION_RECORD& r) {
    if (r.ExceptionCode != 0xE06D7363 || r.NumberParameters < 4) {
        return "";
    }
    const char* base = (const char*)r.ExceptionInformation[3];
    int info[4] = {}, types[2] = {}, type[2] = {};
    char name[512] = "";
    if (!readMemory((const void*)r.ExceptionInformation[2], info) || !readMemory(base + info[3], types) || !readMemory(base + types[1], type)) {
        return "";
    }
    const char* at = base + type[1] + 2 * sizeof(void*); // a TypeDescriptor's name
    for (size_t i = 0; i < sizeof(name) - 1 && readMemory(at + i, name[i]) && name[i]; i++) {
    }
    char plain[512] = "";
    // ".?AVruntime_error@std@@", with the flag for a name with no type
    if (name[0] != '.' || !UnDecorateSymbolName(name + 1, plain, sizeof(plain), UNDNAME_NO_ARGUMENTS | 0x2000)) {
        return name;
    }
    return plain;
}

std::string describe(const EXCEPTION_RECORD& r) {
    switch (r.ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
        return format("%s, %s address 0x%llx", r.ExceptionCode == EXCEPTION_IN_PAGE_ERROR ? "a page could not be read from disk" : "access violation",
                      r.ExceptionInformation[0] == 8 ? "running code at" : r.ExceptionInformation[0] ? "writing" : "reading",
                      (unsigned long long)r.ExceptionInformation[1]);
    case EXCEPTION_STACK_OVERFLOW:
        return "stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "illegal instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "integer division by zero";
    case 0xC0000374:
        return "heap corruption";
    case 0xE0465050:
        return "abort";
    case 0xE06D7363:
        return "uncaught C++ exception " + thrownType(r);
    default:
        return "exception";
    }
}

std::string registers(const CONTEXT& c) {
    std::string s = format("\n=== registers at fault ===\nrip=0x%llx rsp=0x%llx rbp=0x%llx \nrcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx \n"
                           "rax=0x%llx rbx=0x%llx rsi=0x%llx rdi=0x%llx \n",
                           c.Rip, c.Rsp, c.Rbp, c.Rcx, c.Rdx, c.R8, c.R9, c.Rax, c.Rbx, c.Rsi, c.Rdi);
    s += "\n=== code at pc (memory order, pc-16 to pc+16) ===\n";
    for (DWORD64 at : { c.Rip - 16, c.Rip }) {
        unsigned char b[16];
        s += format("0x%llx:", at);
        if (readMemory((const void*)at, b)) {
            for (unsigned char x : b) {
                s += format(" %02x", x);
            }
            s += "\n";
        } else {
            s += " unreadable\n";
        }
    }
    return s;
}

std::string systemState() {
    OSVERSIONINFOW v = { sizeof(v) };
    auto get = (LONG(WINAPI*)(OSVERSIONINFOW*))GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (get) {
        get(&v);
    }
    PROCESS_MEMORY_COUNTERS_EX m = { sizeof(m) };
    GetProcessMemoryInfo(fppd, (PROCESS_MEMORY_COUNTERS*)&m, sizeof(m));
    MEMORYSTATUSEX all = { sizeof(all) };
    GlobalMemoryStatusEx(&all);
    DWORD handles = 0;
    GetProcessHandleCount(fppd, &handles);
    return format("\n=== process ===\nWindows %lu.%lu.%lu\nhandles: %lu\nprivate memory: %llu MB, peak working set: %llu MB\nsystem memory: %llu MB, %llu MB free\n",
                  v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber, handles, (unsigned long long)m.PrivateUsage >> 20,
                  (unsigned long long)m.PeakWorkingSetSize >> 20, all.ullTotalPhys >> 20, all.ullAvailPhys >> 20);
}

int shareLevel(const std::string& media) {
    // As fppd's own default, for the short time before the setup wizard has
    // asked: stack traces only.
    int level = 1;
    std::ifstream f(media + "/settings");
    for (std::string line; std::getline(f, line);) {
        size_t eq = line.find('=');
        size_t from = line.find_first_not_of(" \t");
        if (eq == std::string::npos || from == std::string::npos || line.substr(from, line.find_last_not_of(" \t", eq - 1) + 1 - from) != "ShareCrashData") {
            continue;
        }
        size_t at = line.find_first_of("-0123456789", eq);
        level = at == std::string::npos ? 1 : atoi(line.c_str() + at);
    }
    return level;
}

// The newest `keep` files that end so; false if one of them is under a minute old.
bool prune(const std::string& dir, const std::string& ending, size_t keep) {
    std::vector<std::pair<fs::file_time_type, fs::path>> files;
    bool recent = false;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), last; !ec && it != last; it.increment(ec)) {
        std::string name = it->path().filename().string();
        std::error_code tec;
        auto t = it->last_write_time(tec);
        if (tec || !name.ends_with(ending)) {
            continue;
        }
        files.emplace_back(t, it->path());
        // One the user asked for is not a crash.
        recent = recent || (!name.ends_with("-manual.zip") && fs::file_time_type::clock::now() - t < std::chrono::seconds(60));
    }
    std::sort(files.begin(), files.end());
    for (size_t i = 0; i + keep < files.size(); i++) {
        fs::remove(files[i].second, ec);
    }
    return !recent;
}

int run(std::vector<std::string> args, const std::string& cwd, int log, int seconds) {
    std::vector<char*> argv;
    for (auto& a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    int fds[3] = { open("/dev/null", O_RDONLY), log, log };
    pid_t pid = fpp_spawn(argv[0], argv.data(), nullptr, cwd.c_str(), fds);
    close(fds[0]);
    if (pid <= 0) {
        std::string s = "could not run " + args[0] + ": " + strerror(errno) + "\n";
        (void)!write(log, s.data(), s.size());
        return -1;
    }
    int st = 0;
    for (int waited = 0; waitpid(pid, &st, WNOHANG) == 0; waited++) {
        if (waited == seconds * 10) {
            kill(-pid, SIGKILL);
        }
        Sleep(100);
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

void makeReport(const std::string& media, const std::string& work, const std::string& name, int level) {
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), (DWORD)self.size()));
    std::string script = (fs::path(self).parent_path().parent_path() / "scripts" / "generate_crash_report").string();
    std::string zip = "crashes/" + name + ".zip"; // in media, where this runs
    mkdir((media + "/crashes").c_str(), 0775);
    mkdir((media + "/logs").c_str(), 0775);
    int log = open((media + "/logs/crash_report.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    setenv("FPP_MEDIA_DIR", media.c_str(), 1);
    setenv("FPPD_CRASH_DIR", work.c_str(), 1);
    // "Keep locally" is for the user to look at, and has everything.
    run({ script, std::to_string(level == 0 ? 3 : level), zip }, media, log, REPORT_SECONDS);
    std::error_code ec;
    if (fs::file_size(media + "/" + zip, ec) == 0 || ec) {
        // Without the script, what needs no redacting.
        char sys[MAX_PATH] = "";
        GetSystemDirectoryA(sys, MAX_PATH);
        run({ std::string(sys) + "\\tar.exe", "-a", "-cf", zip, "-C", work, "fppd_crash.log", "fppd_crash_context.log" }, media, log, 60);
    }
    if (level >= 1 && fs::exists(media + "/" + zip, ec)) {
        run({ "curl", "--connect-timeout", "15", "--max-time", std::to_string(UPLOAD_SECONDS - 5),
              "https://crashes.falconplayer.com/crashUpload/index.php", "-F", "userfile=@" + zip },
            media, log, UPLOAD_SECONDS);
    }
    close(log);
}

bool crashCode(DWORD code) {
    return (code & 0xF0000000) == 0xC0000000 && code != STATUS_CONTROL_C_EXIT;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        fprintf(stderr, "fppd starts this\n");
        return 1;
    }
    auto handle = [&](int i) { return (HANDLE)(uintptr_t)strtoull(argv[i], nullptr, 10); };
    auto* info = (WindowsCrashInfo*)MapViewOfFile(handle(1), FILE_MAP_READ, 0, 0, sizeof(WindowsCrashInfo));
    HANDLE crashEvent = handle(2), captured = handle(3);
    fppd = handle(4);
    if (!info) {
        return 1;
    }
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    HANDLE either[2] = { crashEvent, fppd };
    WaitForMultipleObjects(2, either, FALSE, INFINITE);
    DWORD code = STILL_ACTIVE;
    const bool handled = WaitForSingleObject(crashEvent, 0) == WAIT_OBJECT_0;
    if (!handled) {
        GetExitCodeProcess(fppd, &code);
    }
    const std::string media = info->media;
    const std::string work = media + "/tmp/crash-" + std::to_string(GetProcessId(fppd));
    const int level = media.empty() ? -1 : shareLevel(media);
    const bool wanted = (handled || crashCode(code)) && level >= 0 && prune(media + "/crashes", ".zip", 9);

    std::string stacks, before, after;
    char stamp[32];
    time_t now = time(nullptr);
    struct tm t = {};
    localtime_s(&t, &now);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &t);
    const std::string name = std::string(info->name[0] ? info->name : "fpp-Windows-unknown-unknown") + "-" + stamp;

    if (wanted && handled) {
        EXCEPTION_POINTERS p = {};
        EXCEPTION_RECORD r = {};
        alignas(16) CONTEXT c = {};
        readMemory(info->exception, p);
        readMemory(p.ExceptionRecord, r);
        const bool context = readMemory(p.ContextRecord, c);
        loadModules();
        stacks = format("fppd crashed: exception 0x%08lx (%s) at 0x%llx in %s\n\n", r.ExceptionCode, describe(r).c_str(),
                        (unsigned long long)r.ExceptionAddress, where((DWORD64)r.ExceptionAddress).c_str());
        stacks += allStacks(info->thread, context ? &c : nullptr);
        after = registers(c) + systemState() + "\n=== module map (address range, file, version, time stamp and size) ===\n";
        for (auto& m : modules) {
            after += m.line;
        }
        if (level == 0 || level == 3) {
            // For a debugger.  It holds parts of fppd's memory, which nothing
            // can redact: it stays on this PC.
            std::string dumps = media + "/tmp/crash-dumps";
            mkdir(dumps.c_str(), 0775);
            prune(dumps, ".dmp", 1);
            HANDLE f = CreateFileA((dumps + "/" + name + ".dmp").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION x = { info->thread, (EXCEPTION_POINTERS*)info->exception, TRUE };
                MiniDumpWriteDump(fppd, GetProcessId(fppd), f,
                                  (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory), &x, nullptr, nullptr);
                CloseHandle(f);
            }
        }
        SymCleanup(fppd);
    } else if (wanted) {
        stacks = format("fppd ended by itself with status 0x%08lx, without calling its crash handler: no stack\n", code);
    }
    // fppd now writes its part and ends, and is started again while the report
    // is made.  If it can't, it is ended.
    SetEvent(captured);
    if (WaitForSingleObject(fppd, 10000) != WAIT_OBJECT_0) {
        TerminateProcess(fppd, 0xC0000409);
        WaitForSingleObject(fppd, 5000);
    }
    CloseHandle(fppd);
    std::error_code ec;
    if (wanted) {
        mkdir((media + "/tmp").c_str(), 0775);
        mkdir(work.c_str(), 0775);
        std::ofstream(work + "/fppd_crash.log", std::ios::binary) << stacks;
        std::ofstream(work + "/fppd_crash_context.log", std::ios::binary | std::ios::app) << after;
        makeReport(media, work, name, level);
    }
    if (!media.empty()) {
        fs::remove_all(work, ec);
    }
    return 0;
}
