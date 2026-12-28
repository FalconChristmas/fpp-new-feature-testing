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

// The implementation of win32/include/fpp_posix.h.  Paths are UTF-8, as they
// are everywhere else in FPP; the programs' manifest also sets the process
// code page to UTF-8, so the CRT calls made directly agree.

#include "include/fpp_posix.h"

#undef if_nametoindex
#undef if_indextoname
#include <winternl.h>
#define PIO_APC_ROUTINE_DEFINED // the ICMP API's own check for it
#include <iphlpapi.h>
#include <icmpapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <iomanip>
#include <map>
#include <timeapi.h>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::wstring wide(const char* s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) {
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    }
    return w;
}
std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    }
    return s;
}

int fromWin32(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_BAD_NETPATH:
        return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD:
        return EACCES;
    case ERROR_LOCK_VIOLATION:
        return EWOULDBLOCK;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return EEXIST;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ENOMEM;
    case ERROR_DISK_FULL:
        return ENOSPC;
    case ERROR_INVALID_HANDLE:
        return EBADF;
    case ERROR_DIR_NOT_EMPTY:
        return ENOTEMPTY;
    case ERROR_BROKEN_PIPE:
        return EPIPE;
    default:
        return EINVAL;
    }
}
int failWin32() {
    errno = fromWin32(GetLastError());
    return -1;
}

int failWsa() {
    switch (WSAGetLastError()) {
    case WSAEWOULDBLOCK: errno = EWOULDBLOCK; break;
    // connect() on a non-blocking socket says WOULDBLOCK here; fpp_connect fixes it
    case WSAEINPROGRESS: errno = EINPROGRESS; break;
    case WSAEINTR: errno = EINTR; break;
    case WSAEBADF:
    case WSAENOTSOCK: errno = EBADF; break;
    case WSAEACCES: errno = EACCES; break;
    case WSAEINVAL: errno = EINVAL; break;
    case WSAEMFILE: errno = EMFILE; break;
    case WSAEADDRINUSE: errno = EADDRINUSE; break;
    case WSAEADDRNOTAVAIL: errno = EADDRNOTAVAIL; break;
    case WSAENETDOWN: errno = ENETDOWN; break;
    case WSAENETUNREACH: errno = ENETUNREACH; break;
    case WSAEHOSTUNREACH: errno = EHOSTUNREACH; break;
    case WSAECONNREFUSED: errno = ECONNREFUSED; break;
    case WSAECONNRESET: errno = ECONNRESET; break;
    case WSAECONNABORTED: errno = ECONNABORTED; break;
    case WSAENOTCONN: errno = ENOTCONN; break;
    case WSAETIMEDOUT: errno = ETIMEDOUT; break;
    case WSAEMSGSIZE: errno = EMSGSIZE; break;
    case WSAENOBUFS: errno = ENOBUFS; break;
    case WSAEALREADY: errno = EALREADY; break;
    case WSAEISCONN: errno = EISCONN; break;
    case WSAEPROTONOSUPPORT: errno = EPROTONOSUPPORT; break;
    case WSAEAFNOSUPPORT: errno = EAFNOSUPPORT; break;
    case WSAENOPROTOOPT: errno = ENOPROTOOPT; break;
    case WSAEOPNOTSUPP: errno = EOPNOTSUPP; break;
    default: errno = EIO; break;
    }
    return -1;
}

// Microsoft's runtime ends the program when a C function is passed something
// invalid (a closed descriptor, say), where POSIX returns an error.  It also
// opens files in text mode: "\n" is written as "\r\n" and a 0x1a byte ends the
// file.  Both are put right here, ahead of every other global's constructor.
void setUpRuntime() {
    _set_fmode(_O_BINARY);
    _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
        errno = EINVAL;
    });
}
#pragma section(".CRT$XCAA", read)
__declspec(allocate(".CRT$XCAA")) extern void (*const setUpRuntimeFirst)() = setUpRuntime;

void startWinsock() {
    static const bool started = [] {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    (void)started;
}

// Winsock cannot be asked whether a socket is non-blocking, and has no
// per-call MSG_DONTWAIT, so remember the mode here.
// Function-local, here and for the children: global objects in other files
// (EPollManager::INSTANCE) open sockets in their constructors, which can run
// before this file's own globals exist.
std::mutex& nonBlockingMutex() {
    static std::mutex m;
    return m;
}
std::set<int>& nonBlockingSet() {
    static std::set<int> s;
    return s;
}

bool isNonBlocking(int fd) {
    std::lock_guard<std::mutex> l(nonBlockingMutex());
    return nonBlockingSet().count(fd) != 0;
}
int setNonBlocking(int fd, bool on) {
    u_long v = on ? 1 : 0;
    if (ioctlsocket(FPPNativeSocket(fd), FIONBIO, &v) != 0) {
        return failWsa();
    }
    std::lock_guard<std::mutex> l(nonBlockingMutex());
    if (on) {
        nonBlockingSet().insert(fd);
    } else {
        nonBlockingSet().erase(fd);
    }
    return 0;
}

// For MSG_DONTWAIT on a blocking socket: false (EWOULDBLOCK) if the call would
// wait.  Another thread reading the same socket could still get in between;
// FPP has one reader per socket.
bool readyNow(int fd, int flags, short events) {
    if (!(flags & MSG_DONTWAIT) || isNonBlocking(fd)) {
        return true;
    }
    WSAPOLLFD p = { FPPNativeSocket(fd), events, 0 };
    if (WSAPoll(&p, 1, 0) > 0) {
        return true;
    }
    errno = EWOULDBLOCK;
    return false;
}
int nativeFlags(int flags) {
    return flags & ~MSG_DONTWAIT;
}

timespec toTimespec(const FILETIME& ft) {
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    long long t = (long long)u.QuadPart - 116444736000000000LL; // 1601 to 1970, 100ns
    timespec ts;
    ts.tv_sec = t / 10000000;
    ts.tv_nsec = (long)(t % 10000000) * 100;
    if (ts.tv_nsec < 0) {
        ts.tv_nsec += 1000000000;
        ts.tv_sec--;
    }
    return ts;
}

int statHandle(HANDLE h, struct stat* st, bool link) {
    memset(st, 0, sizeof(*st));
    DWORD type = GetFileType(h);
    if (type != FILE_TYPE_DISK) {
        st->st_mode = type == FILE_TYPE_CHAR ? _S_IFCHR : _S_IFIFO;
        st->st_nlink = 1;
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle(h, &i)) {
        return failWin32();
    }
    st->st_dev = i.dwVolumeSerialNumber;
    st->st_ino = ((uint64_t)i.nFileIndexHigh << 32) | i.nFileIndexLow;
    st->st_nlink = i.nNumberOfLinks;
    bool dir = (i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    st->st_mode = (dir ? _S_IFDIR | _S_IEXEC : _S_IFREG) | _S_IREAD;
    if (link && (i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO tag;
        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag)) &&
            (tag.ReparseTag == IO_REPARSE_TAG_SYMLINK || tag.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT)) {
            st->st_mode = S_IFLNK | _S_IREAD;
        }
    }
    if (!(i.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) {
        st->st_mode |= _S_IWRITE;
    }
    st->st_size = dir ? 0 : (long long)(((uint64_t)i.nFileSizeHigh << 32) | i.nFileSizeLow);
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_atim = toTimespec(i.ftLastAccessTime);
    st->st_mtim = toTimespec(i.ftLastWriteTime);
    st->st_ctim = st->st_mtim;
    return 0;
}

int statPath(const char* path, struct stat* st, bool link) {
    HANDLE h = CreateFileW(wide(path).c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | (link ? FILE_FLAG_OPEN_REPARSE_POINT : 0), nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return failWin32();
    }
    int rc = statHandle(h, st, link);
    CloseHandle(h);
    return rc;
}

// Children from fpp_spawn(), until waitpid() collects them.
std::mutex& childrenMutex() {
    static std::mutex m;
    return m;
}
// The pid it was started with stays its name here through fpp_exec_self().
struct Child {
    HANDLE process;
    HANDLE job; // it and everything it starts
};
std::map<pid_t, Child>& children() {
    static std::map<pid_t, Child> m;
    return m;
}

thread_local std::string dlErr;
thread_local bool dlErrSet = false;

void setDlError(const char* what) {
    char msg[512] = "";
    DWORD e = GetLastError();
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, msg, sizeof(msg), nullptr);
    dlErr = std::string(what) + ": " + msg + "(error " + std::to_string(e) + ")";
    dlErrSet = true;
}

} // namespace

extern "C" {

// ---------------------------------------------------------------- descriptors

int fpp_open(const char* path, int flags, ...) {
    // Shared for delete, so that a file held open (the log, a sequence) can be
    // renamed or replaced by name as on POSIX; _open() does not allow it.
    if (strcmp(path, "/dev/null") == 0) {
        path = "NUL";
    }
    DWORD access = (flags & (_O_WRONLY | _O_RDWR)) == _O_WRONLY ? GENERIC_WRITE
                   : (flags & _O_RDWR)                          ? GENERIC_READ | GENERIC_WRITE
                                                                : GENERIC_READ;
    if (flags & _O_APPEND) {
        access = (access & ~GENERIC_WRITE) | FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
    }
    DWORD how = OPEN_EXISTING;
    if (flags & _O_CREAT) {
        how = (flags & _O_EXCL) ? CREATE_NEW : (flags & _O_TRUNC) ? CREATE_ALWAYS : OPEN_ALWAYS;
    } else if (flags & _O_TRUNC) {
        how = TRUNCATE_EXISTING;
    }
    HANDLE h = CreateFileW(wide(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, how, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return failWin32();
    }
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY | _O_NOINHERIT | (flags & (_O_APPEND | _O_RDONLY)));
    if (fd < 0) {
        CloseHandle(h);
    }
    return fd;
}

static void forgetUnixDatagram(int fd);
int fpp_close(int fd) {
    if (FPP_IS_SOCKET_FD(fd)) {
        {
            std::lock_guard<std::mutex> l(nonBlockingMutex());
            nonBlockingSet().erase(fd);
        }
        forgetUnixDatagram(fd);
        return closesocket(FPPNativeSocket(fd)) == 0 ? 0 : failWsa();
    }
    return _close(fd);
}

ssize_t fpp_read(int fd, void* buf, size_t len) {
    if (FPP_IS_SOCKET_FD(fd)) {
        return fpp_recv(fd, buf, len, 0);
    }
    return _read(fd, buf, (unsigned)std::min<size_t>(len, INT_MAX));
}
ssize_t fpp_write(int fd, const void* buf, size_t len) {
    if (FPP_IS_SOCKET_FD(fd)) {
        return fpp_send(fd, buf, len, 0);
    }
    return _write(fd, buf, (unsigned)std::min<size_t>(len, INT_MAX));
}

static ssize_t positioned(int fd, void* buf, size_t len, long long off, bool write) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    // ReadFile/WriteFile with an offset still move the file position on a
    // synchronous handle, which pread/pwrite must not.
    LARGE_INTEGER zero = {}, was;
    bool restore = SetFilePointerEx(h, zero, &was, FILE_CURRENT);
    OVERLAPPED o = {};
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD done = 0;
    DWORD want = (DWORD)std::min<size_t>(len, INT_MAX);
    BOOL ok = write ? WriteFile(h, buf, want, &done, &o) : ReadFile(h, buf, want, &done, &o);
    DWORD e = GetLastError();
    if (restore) {
        SetFilePointerEx(h, was, nullptr, FILE_BEGIN);
    }
    if (!ok) {
        if (!write && e == ERROR_HANDLE_EOF) {
            return 0;
        }
        errno = fromWin32(e);
        return -1;
    }
    return done;
}
ssize_t pread(int fd, void* buf, size_t len, off_t off) {
    return positioned(fd, buf, len, off, false);
}
ssize_t pwrite(int fd, const void* buf, size_t len, off_t off) {
    return positioned(fd, const_cast<void*>(buf), len, off, true);
}

int fpp_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int arg = (cmd == F_SETFD || cmd == F_SETFL) ? va_arg(ap, int) : 0;
    va_end(ap);
    bool sock = FPP_IS_SOCKET_FD(fd);
    HANDLE h = sock ? (HANDLE)FPPNativeSocket(fd) : (HANDLE)_get_osfhandle(fd);
    DWORD info = 0;
    switch (cmd) {
    case F_GETFD:
        if (!GetHandleInformation(h, &info)) {
            return failWin32();
        }
        return (info & HANDLE_FLAG_INHERIT) ? 0 : FD_CLOEXEC;
    case F_SETFD:
        return SetHandleInformation(h, HANDLE_FLAG_INHERIT, (arg & FD_CLOEXEC) ? 0 : HANDLE_FLAG_INHERIT) ? 0 : failWin32();
    case F_GETFL:
        return sock && isNonBlocking(fd) ? O_NONBLOCK : 0;
    case F_SETFL:
        // Files and the console have no such mode; asking for none is fine.
        return sock ? setNonBlocking(fd, (arg & O_NONBLOCK) != 0) : 0;
    default:
        errno = EINVAL;
        return -1;
    }
}

// A loopback socket pair: unlike an anonymous pipe, poll() can wait on it.
// Not overlapped: a child given an overlapped socket as its stdout fails every
// WriteFile() to it, since the C runtime doesn't pass an OVERLAPPED.
static int loopbackPair(int type, DWORD overlapped, int fds[2]);
int fpp_pipe(int fds[2]) {
    return loopbackPair(SOCK_STREAM, 0, fds);
}
int fpp_socketpair(int, int type, int, int fds[2]) {
    return loopbackPair(type, WSA_FLAG_OVERLAPPED, fds);
}

static int loopbackPair(int type, DWORD overlapped, int fds[2]) {
    startWinsock();
    if ((type & 0xff) == SOCK_DGRAM) {
        // Each connected to the other, so that nobody else's packets get in.
        SOCKET s[2];
        sockaddr_in at[2] = {};
        bool ok = true;
        for (int i = 0; i < 2; i++) {
            s[i] = WSASocketW(AF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, overlapped | WSA_FLAG_NO_HANDLE_INHERIT);
            at[i].sin_family = AF_INET;
            at[i].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int n = sizeof(at[i]);
            ok = ok && s[i] != INVALID_SOCKET && ::bind(s[i], (sockaddr*)&at[i], n) == 0 && ::getsockname(s[i], (sockaddr*)&at[i], &n) == 0;
        }
        ok = ok && ::connect(s[0], (sockaddr*)&at[1], sizeof(at[1])) == 0 && ::connect(s[1], (sockaddr*)&at[0], sizeof(at[0])) == 0;
        if (!ok) {
            int e = WSAGetLastError();
            for (SOCKET x : s) {
                if (x != INVALID_SOCKET) {
                    closesocket(x);
                }
            }
            WSASetLastError(e);
            return failWsa();
        }
        fds[0] = FPPSocketFD(s[0]);
        fds[1] = FPPSocketFD(s[1]);
        return 0;
    }
    if ((type & 0xff) != SOCK_STREAM) {
        errno = EPROTONOSUPPORT;
        return -1;
    }
    SOCKET l = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, overlapped | WSA_FLAG_NO_HANDLE_INHERIT);
    if (l == INVALID_SOCKET) {
        return failWsa();
    }
    SOCKET a = INVALID_SOCKET, b = INVALID_SOCKET;
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(addr);
    sockaddr_in from = {}, mine = {};
    int fromLen = sizeof(from), mineLen = sizeof(mine);
    bool ok = ::bind(l, (sockaddr*)&addr, sizeof(addr)) == 0 && ::getsockname(l, (sockaddr*)&addr, &len) == 0 &&
              ::listen(l, 1) == 0 &&
              (a = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, overlapped | WSA_FLAG_NO_HANDLE_INHERIT)) != INVALID_SOCKET &&
              ::connect(a, (sockaddr*)&addr, sizeof(addr)) == 0 &&
              (b = ::accept(l, (sockaddr*)&from, &fromLen)) != INVALID_SOCKET &&
              // The connection has to be ours: any local process could have
              // reached the listening port first.
              ::getsockname(a, (sockaddr*)&mine, &mineLen) == 0 && mine.sin_port == from.sin_port;
    int saved = ok ? 0 : WSAGetLastError();
    closesocket(l);
    if (!ok) {
        if (a != INVALID_SOCKET) {
            closesocket(a);
        }
        if (b != INVALID_SOCKET) {
            closesocket(b);
        }
        WSASetLastError(saved ? saved : WSAECONNABORTED);
        return failWsa();
    }
    SetHandleInformation((HANDLE)b, HANDLE_FLAG_INHERIT, 0);
    BOOL on = 1;
    ::setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, (int)sizeof(on));
    ::setsockopt(b, IPPROTO_TCP, TCP_NODELAY, (const char*)&on, (int)sizeof(on));
    fds[0] = FPPSocketFD(b);
    fds[1] = FPPSocketFD(a);
    return 0;
}

int fpp_ftruncate(int fd, long long len) {
    int e = _chsize_s(fd, len);
    if (e) {
        errno = e;
        return -1;
    }
    return 0;
}
int fpp_fsync(int fd) {
    return _commit(fd);
}
int fpp_flock(int fd, int op) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    // A range far past the end of any file: locks here are mandatory, so one
    // over the contents would make others' plain reads and writes fail.
    OVERLAPPED o = {};
    o.OffsetHigh = 0x40000000;
    if (op & LOCK_UN) {
        return UnlockFileEx(h, 0, 1, 0, &o) ? 0 : failWin32();
    }
    DWORD f = ((op & LOCK_EX) ? LOCKFILE_EXCLUSIVE_LOCK : 0) | ((op & LOCK_NB) ? LOCKFILE_FAIL_IMMEDIATELY : 0);
    return LockFileEx(h, f, 0, 1, 0, &o) ? 0 : failWin32();
}
int fpp_mkdir(const char* path, int) {
    return _wmkdir(wide(path).c_str());
}
int fpp_rename(const char* from, const char* to) {
    // MoveFileEx() refuses to replace a file that anyone has open, even shared
    // for delete.  The POSIX form unlinks the name and leaves the open file to
    // its holders; it needs NTFS, so fall back for the rest.
    std::wstring target = wide(to);
    std::replace(target.begin(), target.end(), L'/', L'\\');
    wchar_t full[32768];
    DWORD n = GetFullPathNameW(target.c_str(), 32768, full, nullptr);
    HANDLE h = n ? CreateFileW(wide(from).c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)
                 : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        return failWin32();
    }
    std::vector<char> buf(sizeof(FILE_RENAME_INFO) + (n + 1) * sizeof(wchar_t));
    auto* info = (FILE_RENAME_INFO*)buf.data();
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = n * sizeof(wchar_t);
    memcpy(info->FileName, full, (n + 1) * sizeof(wchar_t));
    BOOL ok = SetFileInformationByHandle(h, FileRenameInfoEx, info, (DWORD)buf.size());
    CloseHandle(h);
    if (ok) {
        return 0;
    }
    return MoveFileExW(wide(from).c_str(), full, MOVEFILE_REPLACE_EXISTING) ? 0 : failWin32();
}
int link(const char* target, const char* name) {
    return CreateHardLinkW(wide(name).c_str(), wide(target).c_str(), nullptr) ? 0 : failWin32();
}
int symlink(const char* target, const char* name) {
    DWORD attr = GetFileAttributesW(wide(target).c_str());
    DWORD f = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        f |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    }
    return CreateSymbolicLinkW(wide(name).c_str(), wide(target).c_str(), f) ? 0 : failWin32();
}

int fpp_stat(const char* path, struct stat* st) {
    return statPath(path, st, false);
}
int fpp_lstat(const char* path, struct stat* st) {
    return statPath(path, st, true);
}
int fpp_fstat(int fd, struct stat* st) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    return statHandle(h, st, false);
}

// ---------------------------------------------------------------- sockets

// Windows has stream AF_UNIX sockets only.  A datagram one is a UDP socket on
// the loopback address here, and the file at its path holds its port.
static std::mutex& unixDatagramMutex() {
    static std::mutex m;
    return m;
}
static std::set<int>& unixDatagramSet() {
    static std::set<int> s;
    return s;
}
static bool isUnixDatagram(int fd) {
    std::lock_guard<std::mutex> l(unixDatagramMutex());
    return unixDatagramSet().count(fd) != 0;
}
static void forgetUnixDatagram(int fd) {
    std::lock_guard<std::mutex> l(unixDatagramMutex());
    unixDatagramSet().erase(fd);
}
// The address of the sender of a datagram, which has a port and no path.
static const char UDP_NAME[] = "udp:";

static bool unixToLoopback(const struct sockaddr* a, socklen_t l, sockaddr_in& to) {
    if (a == nullptr || a->sa_family != AF_UNIX || l <= (socklen_t)offsetof(sockaddr_un, sun_path)) {
        errno = EINVAL;
        return false;
    }
    const sockaddr_un* un = (const sockaddr_un*)a;
    std::string path(un->sun_path, strnlen(un->sun_path, std::min<size_t>(sizeof(un->sun_path), l - offsetof(sockaddr_un, sun_path))));
    int port = 0;
    if (path.starts_with(UDP_NAME)) {
        port = atoi(path.c_str() + sizeof(UDP_NAME) - 1);
    } else {
        FILE* f = _wfopen(wide(path.c_str()).c_str(), L"rb");
        if (!f) {
            errno = ENOENT;
            return false;
        }
        if (fscanf(f, "%d", &port) != 1) {
            port = 0;
        }
        fclose(f);
    }
    if (port <= 0 || port > 65535) {
        errno = ECONNREFUSED;
        return false;
    }
    to = {};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons((u_short)port);
    return true;
}
static int bindUnixDatagram(int fd, const struct sockaddr* a, socklen_t l) {
    if (a == nullptr || a->sa_family != AF_UNIX || l <= (socklen_t)offsetof(sockaddr_un, sun_path)) {
        errno = EINVAL;
        return -1;
    }
    const sockaddr_un* un = (const sockaddr_un*)a;
    std::string path(un->sun_path, strnlen(un->sun_path, sizeof(un->sun_path)));
    std::wstring file = wide(path.c_str());
    if (GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) {
        errno = EADDRINUSE;
        return -1;
    }
    sockaddr_in at = {};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int n = sizeof(at);
    SOCKET s = FPPNativeSocket(fd);
    if (::bind(s, (sockaddr*)&at, n) != 0 || ::getsockname(s, (sockaddr*)&at, &n) != 0) {
        return failWsa();
    }
    FILE* f = _wfopen(file.c_str(), L"wb");
    if (!f) {
        return -1;
    }
    fprintf(f, "%d\n", ntohs(at.sin_port));
    fclose(f);
    return 0;
}

const char* fpp_runtime_path(const char* name) {
    static std::mutex m;
    static std::map<std::string, std::string> paths;
    std::lock_guard<std::mutex> l(m);
    std::string& p = paths[name];
    if (p.empty()) {
        wchar_t dir[MAX_PATH + 1];
        DWORD n = GetTempPathW(MAX_PATH + 1, dir);
        dir[n] = 0;
        p = narrow(dir) + "fppd";
        if (*name) {
            p += std::string("/") + name;
        }
        std::replace(p.begin(), p.end(), '\\', '/');
    }
    return p.c_str();
}

int fpp_socket(int domain, int type, int protocol) {
    startWinsock();
    if (domain == AF_UNIX && (type & 0xff) == SOCK_DGRAM) {
        int fd = fpp_socket(AF_INET, type, IPPROTO_UDP);
        if (fd >= 0) {
            std::lock_guard<std::mutex> l(unixDatagramMutex());
            unixDatagramSet().insert(fd);
        }
        return fd;
    }
    SOCKET s = WSASocketW(domain, type & 0xff, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        return failWsa();
    }
    if ((type & 0xff) == SOCK_DGRAM) {
        // Otherwise an ICMP "port unreachable" for something sent makes later
        // receives on the socket fail with WSAECONNRESET.
        BOOL off = FALSE;
        DWORD n = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &n, nullptr, nullptr);
    }
    int fd = FPPSocketFD(s);
    if (type & SOCK_NONBLOCK) {
        setNonBlocking(fd, true);
    }
    return fd;
}
int fpp_accept(int fd, struct sockaddr* addr, socklen_t* len) {
    SOCKET s = ::accept(FPPNativeSocket(fd), addr, len);
    if (s == INVALID_SOCKET) {
        return failWsa();
    }
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    int c = FPPSocketFD(s);
    // Windows gives the new socket the listener's mode; POSIX does not.
    setNonBlocking(c, false);
    return c;
}
int fpp_bind(int fd, const struct sockaddr* a, socklen_t l) {
    if (isUnixDatagram(fd)) {
        return bindUnixDatagram(fd, a, l);
    }
    return ::bind(FPPNativeSocket(fd), a, l) == 0 ? 0 : failWsa();
}
int fpp_connect(int fd, const struct sockaddr* a, socklen_t l) {
    if (::connect(FPPNativeSocket(fd), a, l) == 0) {
        return 0;
    }
    failWsa();
    if (errno == EWOULDBLOCK) {
        errno = EINPROGRESS;
    }
    return -1;
}
int fpp_listen(int fd, int n) {
    return ::listen(FPPNativeSocket(fd), n) == 0 ? 0 : failWsa();
}
int fpp_shutdown(int fd, int how) {
    return ::shutdown(FPPNativeSocket(fd), how) == 0 ? 0 : failWsa();
}
int fpp_getsockname(int fd, struct sockaddr* a, socklen_t* l) {
    return ::getsockname(FPPNativeSocket(fd), a, l) == 0 ? 0 : failWsa();
}
int fpp_getpeername(int fd, struct sockaddr* a, socklen_t* l) {
    return ::getpeername(FPPNativeSocket(fd), a, l) == 0 ? 0 : failWsa();
}
int fpp_setsockopt(int fd, int level, int name, const void* val, socklen_t len) {
    // These take milliseconds here and a timeval everywhere else.
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO) && len == sizeof(timeval)) {
        const timeval* tv = (const timeval*)val;
        DWORD ms = (DWORD)(tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000);
        return ::setsockopt(FPPNativeSocket(fd), level, name, (const char*)&ms, (int)sizeof(ms)) == 0 ? 0 : failWsa();
    }
    // Several of these take a DWORD only, where POSIX accepts a char.
    int widened;
    if (level == IPPROTO_IP && len == 1) {
        widened = *(const unsigned char*)val;
        val = &widened;
        len = sizeof(widened);
    }
    return ::setsockopt(FPPNativeSocket(fd), level, name, (const char*)val, len) == 0 ? 0 : failWsa();
}
int fpp_getsockopt(int fd, int level, int name, void* val, socklen_t* len) {
    if (level == SOL_SOCKET && name == SO_ERROR && *len == sizeof(int)) {
        // Asked of a socket that has just connected without blocking, Windows
        // takes a timer tick (10 to 16 ms) to say that nothing is wrong.
        // WSAPoll knows at once: a failed connect is POLLHUP or POLLERR.
        WSAPOLLFD p = { FPPNativeSocket(fd), POLLWRNORM, 0 };
        if (WSAPoll(&p, 1, 0) > 0 && p.revents == POLLWRNORM) {
            *(int*)val = 0;
            return 0;
        }
    }
    if (::getsockopt(FPPNativeSocket(fd), level, name, (char*)val, len) != 0) {
        return failWsa();
    }
    if (level == SOL_SOCKET && name == SO_ERROR && *len == sizeof(int) && *(int*)val != 0) {
        int was = errno;
        WSASetLastError(*(int*)val);
        failWsa();
        *(int*)val = errno;
        errno = was;
    }
    return 0;
}
ssize_t fpp_send(int fd, const void* b, size_t n, int f) {
    if (!readyNow(fd, f, POLLWRNORM)) {
        return -1;
    }
    int r = ::send(FPPNativeSocket(fd), (const char*)b, (int)std::min<size_t>(n, INT_MAX), nativeFlags(f));
    return r >= 0 ? r : failWsa();
}
ssize_t fpp_recv(int fd, void* b, size_t n, int f) {
    if (!readyNow(fd, f, POLLRDNORM)) {
        return -1;
    }
    int r = ::recv(FPPNativeSocket(fd), (char*)b, (int)std::min<size_t>(n, INT_MAX), nativeFlags(f));
    return r >= 0 ? r : failWsa();
}
ssize_t fpp_sendto(int fd, const void* b, size_t n, int f, const struct sockaddr* a, socklen_t l) {
    if (!readyNow(fd, f, POLLWRNORM)) {
        return -1;
    }
    sockaddr_in loopback;
    if (a && isUnixDatagram(fd)) {
        if (!unixToLoopback(a, l, loopback)) {
            return -1;
        }
        a = (const struct sockaddr*)&loopback;
        l = sizeof(loopback);
    }
    int r = ::sendto(FPPNativeSocket(fd), (const char*)b, (int)n, nativeFlags(f), a, l);
    return r >= 0 ? r : failWsa();
}
ssize_t fpp_recvfrom(int fd, void* b, size_t n, int f, struct sockaddr* a, socklen_t* l) {
    if (!readyNow(fd, f, POLLRDNORM)) {
        return -1;
    }
    if (a && l && isUnixDatagram(fd)) {
        sockaddr_in from = {};
        socklen_t len = sizeof(from);
        int r = ::recvfrom(FPPNativeSocket(fd), (char*)b, (int)std::min<size_t>(n, INT_MAX), nativeFlags(f), (sockaddr*)&from, &len);
        if (r < 0) {
            if (WSAGetLastError() != WSAEMSGSIZE) {
                return failWsa();
            }
            r = (int)n;
        }
        sockaddr_un un = {};
        un.sun_family = AF_UNIX;
        snprintf(un.sun_path, sizeof(un.sun_path), "%s%d", UDP_NAME, ntohs(from.sin_port));
        memcpy(a, &un, std::min<size_t>(*l, sizeof(un)));
        *l = (socklen_t)(offsetof(sockaddr_un, sun_path) + strlen(un.sun_path) + 1);
        return r;
    }
    int r = ::recvfrom(FPPNativeSocket(fd), (char*)b, (int)std::min<size_t>(n, INT_MAX), nativeFlags(f), a, l);
    if (r >= 0) {
        return r;
    }
    if (WSAGetLastError() == WSAEMSGSIZE) {
        return (ssize_t)n; // the rest of the datagram was dropped, as POSIX does silently
    }
    return failWsa();
}

static bool toWsaBufs(const struct msghdr* m, std::vector<WSABUF>& bufs) {
    bufs.resize(m->msg_iovlen);
    for (size_t i = 0; i < m->msg_iovlen; i++) {
        bufs[i].buf = (char*)m->msg_iov[i].iov_base;
        bufs[i].len = (ULONG)m->msg_iov[i].iov_len;
    }
    return !bufs.empty();
}

ssize_t fpp_sendmsg(int fd, const struct msghdr* m, int f) {
    if (!readyNow(fd, f, POLLWRNORM)) {
        return -1;
    }
    thread_local std::vector<WSABUF> bufs; // called for every packet of every frame
    toWsaBufs(m, bufs);
    DWORD sent = 0;
    int r = WSASendTo(FPPNativeSocket(fd), bufs.data(), (DWORD)bufs.size(), &sent, nativeFlags(f),
                      (const sockaddr*)m->msg_name, m->msg_name ? m->msg_namelen : 0, nullptr, nullptr);
    return r == 0 ? (ssize_t)sent : failWsa();
}

ssize_t fpp_recvmsg(int fd, struct msghdr* m, int f) {
    if (!readyNow(fd, f, POLLRDNORM)) {
        return -1;
    }
    thread_local std::vector<WSABUF> bufs;
    toWsaBufs(m, bufs);
    SOCKET s = FPPNativeSocket(fd);
    DWORD got = 0;
    int r;
    if (m->msg_control && m->msg_controllen) {
        // The control data (IP_PKTINFO) only comes from WSARecvMsg.
        static LPFN_WSARECVMSG recvMsg = [s] {
            LPFN_WSARECVMSG fn = nullptr;
            GUID id = WSAID_WSARECVMSG;
            DWORD n = 0;
            WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id), &fn, sizeof(fn), &n, nullptr, nullptr);
            return fn;
        }();
        if (!recvMsg) {
            errno = EOPNOTSUPP;
            return -1;
        }
        WSAMSG wm = {};
        wm.name = (sockaddr*)m->msg_name;
        wm.namelen = m->msg_namelen;
        wm.lpBuffers = bufs.data();
        wm.dwBufferCount = (DWORD)bufs.size();
        wm.Control.buf = (char*)m->msg_control;
        wm.Control.len = (ULONG)m->msg_controllen;
        wm.dwFlags = nativeFlags(f);
        r = recvMsg(s, &wm, &got, nullptr, nullptr);
        m->msg_namelen = wm.namelen;
        m->msg_controllen = r == 0 ? wm.Control.len : 0;
        m->msg_flags = (int)wm.dwFlags;
    } else {
        DWORD fl = nativeFlags(f);
        int nl = m->msg_namelen;
        r = m->msg_name ? WSARecvFrom(s, bufs.data(), (DWORD)bufs.size(), &got, &fl, (sockaddr*)m->msg_name, &nl, nullptr, nullptr)
                        : WSARecv(s, bufs.data(), (DWORD)bufs.size(), &got, &fl, nullptr, nullptr);
        m->msg_namelen = nl;
        m->msg_flags = (int)fl;
    }
    if (r != 0 && WSAGetLastError() == WSAEMSGSIZE) {
        m->msg_flags |= MSG_TRUNC;
        size_t cap = 0;
        for (auto& b : bufs) {
            cap += b.len;
        }
        return (ssize_t)cap;
    }
    return r == 0 ? (ssize_t)got : failWsa();
}

int fpp_sendmmsg(int fd, struct mmsghdr* msgs, unsigned int n, int f) {
    for (unsigned int i = 0; i < n; i++) {
        ssize_t r = fpp_sendmsg(fd, &msgs[i].msg_hdr, f);
        if (r < 0) {
            return i ? (int)i : -1;
        }
        msgs[i].msg_len = (unsigned)r;
    }
    return (int)n;
}
int fpp_recvmmsg(int fd, struct mmsghdr* msgs, unsigned int n, int f, struct timespec*) {
    for (unsigned int i = 0; i < n; i++) {
        ssize_t r = fpp_recvmsg(fd, &msgs[i].msg_hdr, f);
        if (r < 0) {
            return i ? (int)i : -1;
        }
        msgs[i].msg_len = (unsigned)r;
    }
    return (int)n;
}

int fpp_poll(struct pollfd* fds, nfds_t n, int timeout) {
    startWinsock();
    thread_local std::vector<WSAPOLLFD> w;
    w.clear();
    int ready = 0;
    for (nfds_t i = 0; i < n; i++) {
        fds[i].revents = 0;
        if (FPP_IS_SOCKET_FD(fds[i].fd)) {
            // WSAPoll refuses POLLPRI outright, and POLLERR/POLLHUP as requests.
            w.push_back({ FPPNativeSocket(fds[i].fd), (SHORT)(fds[i].events & (POLLIN | POLLOUT)), 0 });
        } else if (fds[i].fd >= 0) {
            // A file: always ready, as on POSIX.
            fds[i].revents = fds[i].events & (POLLIN | POLLOUT);
            ready += fds[i].revents != 0;
        }
    }
    if (w.empty()) {
        if (!ready && timeout > 0) {
            Sleep(timeout);
        }
        return ready;
    }
    int r = WSAPoll(w.data(), (ULONG)w.size(), ready ? 0 : timeout);
    if (r < 0) {
        return failWsa();
    }
    size_t k = 0;
    for (nfds_t i = 0; i < n; i++) {
        if (FPP_IS_SOCKET_FD(fds[i].fd)) {
            fds[i].revents = w[k++].revents;
            ready += fds[i].revents != 0;
        }
    }
    return ready;
}

// ---------------------------------------------------------------- interfaces

int getifaddrs(struct ifaddrs** out) {
    *out = nullptr;
    ULONG size = 32 * 1024;
    std::vector<char> buf;
    ULONG r;
    do {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                 nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    } while (r == ERROR_BUFFER_OVERFLOW);
    if (r == ERROR_NO_DATA) {
        return 0;
    }
    if (r != NO_ERROR) {
        errno = fromWin32(r);
        return -1;
    }
    // Each entry is one allocation: the struct, three addresses and the name.
    struct Entry {
        ifaddrs ifa;
        sockaddr_storage addr, mask, bcast;
        char name[IFNAMSIZ];
    };
    ifaddrs** tail = out;
    for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) {
            // Unplugged: Windows gives it a 169.254 address that nothing can
            // be sent from.  Elsewhere such an interface has no address.
            continue;
        }
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family == AF_INET && (u->DadState == IpDadStateTentative || u->DadState == IpDadStateDuplicate)) {
                // Still being checked for being taken, or taken: nothing can
                // bind to it.
                continue;
            }
            Entry* e = (Entry*)calloc(1, sizeof(Entry));
            if (!e) {
                freeifaddrs(*out);
                *out = nullptr;
                errno = ENOMEM;
                return -1;
            }
            strncpy(e->name, narrow(a->FriendlyName).c_str(), IFNAMSIZ - 1);
            e->ifa.ifa_name = e->name;
            e->ifa.ifa_flags = IFF_MULTICAST | IFF_UP | IFF_RUNNING;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                e->ifa.ifa_flags |= IFF_LOOPBACK;
            } else {
                e->ifa.ifa_flags |= IFF_BROADCAST;
            }
            memcpy(&e->addr, u->Address.lpSockaddr, u->Address.iSockaddrLength);
            e->ifa.ifa_addr = (sockaddr*)&e->addr;
            e->mask.ss_family = e->bcast.ss_family = e->addr.ss_family;
            e->ifa.ifa_netmask = (sockaddr*)&e->mask;
            if (e->addr.ss_family == AF_INET) {
                ULONG m = 0;
                ConvertLengthToIpv4Mask(u->OnLinkPrefixLength, &m);
                ((sockaddr_in*)&e->mask)->sin_addr.s_addr = m;
                ((sockaddr_in*)&e->bcast)->sin_addr.s_addr = ((sockaddr_in*)&e->addr)->sin_addr.s_addr | ~m;
                e->ifa.ifa_broadaddr = (sockaddr*)&e->bcast;
            } else {
                auto* m6 = ((sockaddr_in6*)&e->mask)->sin6_addr.s6_addr;
                for (int i = 0; i < u->OnLinkPrefixLength && i < 128; i++) {
                    m6[i / 8] |= 0x80 >> (i % 8);
                }
            }
            *tail = &e->ifa;
            tail = &e->ifa.ifa_next;
        }
    }
    return 0;
}
void freeifaddrs(struct ifaddrs* ifa) {
    while (ifa) {
        ifaddrs* next = ifa->ifa_next;
        free(ifa); // the first member of its Entry
        ifa = next;
    }
}
static void (*networkChanged)() = nullptr;
int fpp_watch_network(void (*changed)()) {
    networkChanged = changed;
    static HANDLE addresses = nullptr;
    static HANDLE interfaces = nullptr;
    DWORD a = NotifyUnicastIpAddressChange(
        AF_INET, [](PVOID, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE) { networkChanged(); }, nullptr, FALSE, &addresses);
    DWORD i = NotifyIpInterfaceChange(
        AF_INET, [](PVOID, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) { networkChanged(); }, nullptr, FALSE, &interfaces);
    return a == NO_ERROR && i == NO_ERROR;
}
int fpp_watch_folder(const char* path, void (*changed)()) {
    struct Watch {
        HANDLE change;
        void (*changed)();
    };
    HANDLE h = FindFirstChangeNotificationW(wide(path).c_str(), FALSE,
                                            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (h == INVALID_HANDLE_VALUE) {
        failWin32();
        return 0;
    }
    Watch* w = new Watch{ h, changed };
    PTP_WAIT wait = CreateThreadpoolWait(
        [](PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WAIT self, TP_WAIT_RESULT) {
            Watch* w = (Watch*)ctx;
            // Asked for the next one first, so no change falls between the two.
            // It fails once the folder is gone, and would then signal for ever.
            if (FindNextChangeNotification(w->change)) {
                SetThreadpoolWait(self, w->change, nullptr);
            }
            w->changed();
        },
        w, nullptr);
    if (!wait) {
        failWin32();
        FindCloseChangeNotification(h);
        delete w;
        return 0;
    }
    SetThreadpoolWait(wait, h, nullptr);
    return 1;
}
// By friendly name, to match getifaddrs(); Windows' own versions of these two
// use another name for the same adapter ("ethernet_32769").
unsigned int fpp_if_nametoindex(const char* name) {
    NET_LUID luid;
    NET_IFINDEX idx = 0;
    if (ConvertInterfaceAliasToLuid(wide(name).c_str(), &luid) != NO_ERROR || ConvertInterfaceLuidToIndex(&luid, &idx) != NO_ERROR) {
        errno = ENXIO;
        return 0;
    }
    return idx;
}
char* fpp_if_indextoname(unsigned int index, char* name) {
    NET_LUID luid;
    wchar_t w[IFNAMSIZ];
    if (ConvertInterfaceIndexToLuid(index, &luid) != NO_ERROR || ConvertInterfaceLuidToAlias(&luid, w, IFNAMSIZ) != NO_ERROR) {
        errno = ENXIO;
        return nullptr;
    }
    strncpy(name, narrow(w).c_str(), IFNAMSIZ - 1);
    name[IFNAMSIZ - 1] = '\0';
    return name;
}

// ---------------------------------------------------------------- time

int clock_gettime(clockid_t id, struct timespec* ts) {
    if (id == CLOCK_REALTIME) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        *ts = toTimespec(ft);
        return 0;
    }
    static const long long freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    ts->tv_sec = c.QuadPart / freq;
    ts->tv_nsec = (long)((c.QuadPart % freq) * 1000000000LL / freq);
    return 0;
}
int gettimeofday(struct timeval* tv, void*) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    tv->tv_sec = (long)ts.tv_sec;
    tv->tv_usec = ts.tv_nsec / 1000;
    return 0;
}

// Sleep() is only as fine as the system tick (up to 15.6ms), far too coarse to
// pace output frames; a high-resolution timer is good to about half a millisecond.
int nanosleep(const struct timespec* req, struct timespec* rem) {
    struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h) {
                CloseHandle(h);
            }
        }
    };
    thread_local Timer t;
    LARGE_INTEGER due;
    due.QuadPart = -(req->tv_sec * 10000000LL + (req->tv_nsec + 99) / 100);
    if (due.QuadPart != 0) {
        if (t.h && SetWaitableTimer(t.h, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(t.h, INFINITE);
        } else {
            Sleep((DWORD)(req->tv_sec * 1000 + (req->tv_nsec + 999999) / 1000000));
        }
    }
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}
void fpp_precise_timers(void) {
    timeBeginPeriod(1);
    // Windows 11 stops honouring that for a program with nothing visible on
    // the screen unless told not to.
    PROCESS_POWER_THROTTLING_STATE st = {};
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof(st));
}

void fpp_keep_awake(int working, int video) {
    static HANDLE request = INVALID_HANDLE_VALUE;
    static bool held = false, displayHeld = false;
    const bool display = working && video;
    if ((working != 0) == held && display == displayHeld) {
        return;
    }
    if (request == INVALID_HANDLE_VALUE) {
        // The reason is what "powercfg /requests" shows.
        static wchar_t reason[] = L"FPP is running a show";
        REASON_CONTEXT c = {};
        c.Version = POWER_REQUEST_CONTEXT_VERSION;
        c.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        c.Reason.SimpleReasonString = reason;
        request = PowerCreateRequest(&c);
        if (request == INVALID_HANDLE_VALUE) {
            return;
        }
    }
    auto hold = [](POWER_REQUEST_TYPE what, bool want, bool& have) {
        if (want != have && (want ? PowerSetRequest(request, what) : PowerClearRequest(request, what))) {
            have = want;
        }
    };
    hold(PowerRequestSystemRequired, working != 0, held);
    hold(PowerRequestDisplayRequired, display, displayHeld);
}

int usleep(useconds_t us) {
    timespec ts = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 };
    return nanosleep(&ts, nullptr);
}
unsigned int sleep(unsigned int s) {
    Sleep(s * 1000);
    return 0;
}

// ---------------------------------------------------------------- strings, stdlib

char* strcasestr(const char* hay, const char* needle) {
    size_t n = strlen(needle);
    for (; *hay || !n; hay++) {
        if (_strnicmp(hay, needle, n) == 0) {
            return const_cast<char*>(hay);
        }
    }
    return nullptr;
}
int setenv(const char* name, const char* value, int overwrite) {
    if (!overwrite && getenv(name)) {
        return 0;
    }
    // _putenv_s with "" removes the variable, where setenv() sets it empty;
    // Windows has no way to keep an empty one in the CRT's copy.
    return _putenv_s(name, value) == 0 ? 0 : -1;
}
int unsetenv(const char* name) {
    return _putenv_s(name, "") == 0 ? 0 : -1;
}
int rand_r(unsigned int* seed) {
    *seed = *seed * 1103515245u + 12345u;
    return (int)((*seed >> 16) & RAND_MAX);
}
int mkstemp(char* tmpl) {
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    static const char set[] = "abcdefghijklmnopqrstuvwxyz0123456789"; // names are case-insensitive
    for (int tries = 0; tries < 100; tries++) {
        for (size_t i = len - 6; i < len; i++) {
            unsigned int r = 0;
            rand_s(&r);
            tmpl[i] = set[r % (sizeof(set) - 1)];
        }
        int fd = fpp_open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) {
            return fd;
        }
    }
    errno = EEXIST;
    return -1;
}
ssize_t getline(char** line, size_t* cap, FILE* f) {
    size_t n = 0;
    int c;
    while ((c = fgetc(f)) != EOF) {
        if (!*line || n + 2 > *cap) {
            size_t want = *line && *cap ? *cap * 2 : 128;
            char* p = (char*)realloc(*line, want);
            if (!p) {
                errno = ENOMEM;
                return -1;
            }
            *line = p;
            *cap = want;
        }
        (*line)[n++] = (char)c;
        if (c == '\n') {
            break;
        }
    }
    if (n == 0) {
        return -1;
    }
    (*line)[n] = '\0';
    return (ssize_t)n;
}

extern "C++" {
static std::string finalPath(const char* path) {
    HANDLE h = CreateFileW(wide(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        failWin32();
        return "";
    }
    std::wstring w(32768, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, w.data(), (DWORD)w.size(), FILE_NAME_NORMALIZED);
    if (n == 0) {
        failWin32();
    }
    CloseHandle(h);
    w.resize(n);
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        w = L"\\\\" + w.substr(8);
    } else if (w.rfind(L"\\\\?\\", 0) == 0) {
        w = w.substr(4);
    }
    std::string s = narrow(w.c_str());
    // Forward slashes: FPP splits and compares paths by '/', and every Windows
    // call FPP makes accepts them.
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}
}
char* realpath(const char* path, char* resolved) {
    std::string s = finalPath(path);
    if (s.empty()) {
        return nullptr;
    }
    if (!resolved) {
        return _strdup(s.c_str());
    }
    if (s.size() >= PATH_MAX) {
        errno = ENAMETOOLONG;
        return nullptr;
    }
    memcpy(resolved, s.c_str(), s.size() + 1);
    return resolved;
}
ssize_t readlink(const char* path, char* buf, size_t len) {
    struct stat st;
    if (fpp_lstat(path, &st) != 0) {
        return -1;
    }
    if (!S_ISLNK(st.st_mode)) {
        errno = EINVAL;
        return -1;
    }
    std::string s = finalPath(path); // resolved all the way, not one step
    if (s.empty()) {
        return -1;
    }
    size_t n = std::min(len, s.size());
    memcpy(buf, s.data(), n);
    return (ssize_t)n;
}

// ---------------------------------------------------------------- directories

struct FPPDir {
    HANDLE h;
    WIN32_FIND_DATAW data;
    bool first;
    dirent ent;
};
DIR* opendir(const char* path) {
    struct stat st;
    if (fpp_stat(path, &st) != 0) {
        return nullptr;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return nullptr;
    }
    DIR* d = new FPPDir();
    d->h = FindFirstFileW((wide(path) + L"/*").c_str(), &d->data);
    if (d->h == INVALID_HANDLE_VALUE) {
        failWin32();
        delete d;
        return nullptr;
    }
    d->first = true;
    return d;
}
struct dirent* readdir(DIR* d) {
    if (!d->first && !FindNextFileW(d->h, &d->data)) {
        return nullptr;
    }
    d->first = false;
    strncpy(d->ent.d_name, narrow(d->data.cFileName).c_str(), sizeof(d->ent.d_name) - 1);
    DWORD a = d->data.dwFileAttributes;
    d->ent.d_type = (a & FILE_ATTRIBUTE_REPARSE_POINT) && d->data.dwReserved0 == IO_REPARSE_TAG_SYMLINK ? DT_LNK
                    : (a & FILE_ATTRIBUTE_DIRECTORY)                                                    ? DT_DIR
                                                                                                        : DT_REG;
    return &d->ent;
}
int closedir(DIR* d) {
    FindClose(d->h);
    delete d;
    return 0;
}

// ---------------------------------------------------------------- memory maps

void* mmap(void*, size_t len, int prot, int flags, int fd, long long off) {
    if (flags & MAP_ANONYMOUS) {
        void* p = VirtualAlloc(nullptr, len, MEM_RESERVE | MEM_COMMIT, (prot & PROT_WRITE) ? PAGE_READWRITE : PAGE_READONLY);
        if (!p) {
            failWin32();
            return MAP_FAILED;
        }
        return p;
    }
    bool w = (prot & PROT_WRITE) != 0;
    bool priv = (flags & MAP_PRIVATE) != 0;
    HANDLE m = CreateFileMappingW((HANDLE)_get_osfhandle(fd), nullptr, w ? (priv ? PAGE_WRITECOPY : PAGE_READWRITE) : PAGE_READONLY, 0, 0, nullptr);
    if (!m) {
        failWin32();
        return MAP_FAILED;
    }
    void* p = MapViewOfFile(m, w ? (priv ? FILE_MAP_COPY : FILE_MAP_WRITE) : FILE_MAP_READ, (DWORD)(off >> 32), (DWORD)off, len);
    if (!p) {
        failWin32();
        p = MAP_FAILED;
    }
    CloseHandle(m); // the view keeps the mapping
    return p;
}
int munmap(void* addr, size_t) {
    MEMORY_BASIC_INFORMATION i;
    if (!VirtualQuery(addr, &i, sizeof(i))) {
        return failWin32();
    }
    BOOL ok = i.Type == MEM_MAPPED ? UnmapViewOfFile(addr) : VirtualFree(addr, 0, MEM_RELEASE);
    return ok ? 0 : failWin32();
}
int msync(void* addr, size_t len, int) {
    return FlushViewOfFile(addr, len) ? 0 : failWin32();
}

extern "C++" {
static std::string shmPath(const char* name) {
    wchar_t t[MAX_PATH + 1];
    GetTempPathW(MAX_PATH + 1, t);
    std::string n = name;
    for (char& c : n) {
        if (strchr("/\\:*?\"<>|", c)) {
            c = '_';
        }
    }
    return narrow(t) + "fpp-shm-" + n;
}
}
int shm_open(const char* name, int flags, mode_t mode) {
    std::string p = shmPath(name);
    int fd = fpp_open(p.c_str(), flags, mode);
    if (fd >= 0) {
        // Keeps the pages in memory rather than writing them out.
        SetFileAttributesW(wide(p.c_str()).c_str(), FILE_ATTRIBUTE_TEMPORARY);
    }
    return fd;
}
int shm_unlink(const char* name) {
    return DeleteFileW(wide(shmPath(name).c_str()).c_str()) ? 0 : failWin32();
}

// ---------------------------------------------------------------- shared libraries

void* dlopen(const char* path, int flags) {
    if (!path) {
        return GetModuleHandleW(nullptr);
    }
    if (flags & RTLD_NOLOAD) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(0, wide(path).c_str(), &m)) {
            setDlError(path);
        }
        return m;
    }
    // A plugin finds the DLLs beside it as well as the program's own.
    std::wstring w = wide(path);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    bool absolute = w.size() > 2 && (w[1] == L':' || (w[0] == L'\\' && w[1] == L'\\'));
    HMODULE m = LoadLibraryExW(w.c_str(), nullptr, absolute ? LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS : LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) {
        setDlError(path);
    }
    return m;
}
void* dlsym(void* handle, const char* name) {
    if (handle == RTLD_DEFAULT) {
        HMODULE mods[1024];
        DWORD need = 0;
        if (EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
            for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 1024); i++) {
                if (void* p = (void*)GetProcAddress(mods[i], name)) {
                    return p;
                }
            }
        }
        SetLastError(ERROR_PROC_NOT_FOUND);
        setDlError(name);
        return nullptr;
    }
    void* p = (void*)GetProcAddress((HMODULE)handle, name);
    if (!p) {
        setDlError(name);
    }
    return p;
}
int dlclose(void* handle) {
    if (!FreeLibrary((HMODULE)handle)) {
        setDlError("dlclose");
        return -1;
    }
    return 0;
}
char* dlerror(void) {
    if (!dlErrSet) {
        return nullptr;
    }
    dlErrSet = false;
    return dlErr.data();
}
int dladdr(const void* addr, Dl_info* info) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &m)) {
        return 0;
    }
    thread_local std::string name;
    std::wstring w(32768, L'\0');
    w.resize(GetModuleFileNameW(m, w.data(), (DWORD)w.size()));
    name = narrow(w.c_str());
    info->dli_fname = name.c_str();
    info->dli_fbase = m;
    info->dli_sname = nullptr;
    info->dli_saddr = nullptr;
    return 1;
}

// ---------------------------------------------------------------- processes

// One argument, quoted so the MSVC runtime's parser gives it back unchanged:
// backslashes are literal except before a quote.
static void appendArg(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) {
        cmd += L' ';
    }
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += a;
        return;
    }
    cmd += L'"';
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        cmd.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        cmd += c;
    }
    cmd.append(slashes * 2, L'\\');
    cmd += L'"';
}

extern "C++" {
static std::wstring commandLine(char* const argv[]) {
    std::wstring cmd;
    for (char* const* a = argv; *a; a++) {
        appendArg(cmd, wide(*a));
    }
    return cmd;
}
}

static bool createProcess(const std::wstring& exe, std::wstring cmd, char* const envp[], const char* cwd,
                          const int fds[3], HANDLE job, PROCESS_INFORMATION& pi, DWORD flags = 0) {
    std::wstring env;
    if (envp) {
        // CreateProcess wants the block sorted by name, ignoring case.
        std::vector<std::wstring> e;
        for (char* const* p = envp; *p; p++) {
            e.push_back(wide(*p));
        }
        std::sort(e.begin(), e.end(), [](const std::wstring& a, const std::wstring& b) {
            return _wcsicmp(a.substr(0, a.find(L'=', 1)).c_str(), b.substr(0, b.find(L'=', 1)).c_str()) < 0;
        });
        for (auto& s : e) {
            env += s;
            env += L'\0';
        }
        env += L'\0';
    }
    std::wstring dir = cwd && *cwd ? wide(cwd) : std::wstring();

    HANDLE std3[3] = {};
    std::vector<HANDLE> inherit;
    for (int i = 0; i < 3; i++) {
        HANDLE src = INVALID_HANDLE_VALUE;
        int fd = fds ? fds[i] : i;
        if (FPP_IS_SOCKET_FD(fd)) {
            src = (HANDLE)FPPNativeSocket(fd);
        } else if (fd >= 0) {
            intptr_t h = _get_osfhandle(fd);
            src = h == -2 ? INVALID_HANDLE_VALUE : (HANDLE)h; // -2: no console
        }
        if (src != INVALID_HANDLE_VALUE &&
            DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &std3[i], 0, TRUE, DUPLICATE_SAME_ACCESS)) {
            inherit.push_back(std3[i]);
        }
    }

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = std3[0];
    si.StartupInfo.hStdOutput = std3[1];
    si.StartupInfo.hStdError = std3[2];
    SIZE_T need = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &need);
    std::vector<char> attrs(need);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attrs.data();
    BOOL ok = InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &need);
    if (ok) {
        if (!inherit.empty()) {
            ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                           inherit.size() * sizeof(HANDLE), nullptr, nullptr);
        }
        if (job) {
            ok = ok && UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job), nullptr, nullptr);
        }
        ok = ok && CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, !inherit.empty(),
                                  flags | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW,
                                  envp ? env.data() : nullptr, dir.empty() ? nullptr : dir.c_str(), &si.StartupInfo, &pi);
        DWORD e = GetLastError();
        DeleteProcThreadAttributeList(si.lpAttributeList);
        SetLastError(e);
    }
    DWORD e = GetLastError();
    for (HANDLE h : inherit) {
        CloseHandle(h);
    }
    if (!ok) {
        errno = e == ERROR_BAD_EXE_FORMAT ? ENOEXEC : fromWin32(e);
        return false;
    }
    CloseHandle(pi.hThread);
    return true;
}

extern "C++" {
static std::wstring stopEventName(DWORD pid) {
    return L"Local\\fpp-stop-" + std::to_wstring(pid);
}
static std::wstring execName(DWORD pid) {
    return L"Local\\fpp-exec-" + std::to_wstring(pid);
}
}
static constexpr DWORD EXEC_EXIT_CODE = 0xF0F0F1FF; // from fpp_exec_self()

static pid_t spawnCommand(const std::wstring& exe, const std::wstring& cmd, char* const envp[], const char* cwd, const int fds[3]) {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    PROCESS_INFORMATION pi = {};
    if (!createProcess(exe, cmd, envp, cwd, fds, job, pi)) {
        int e = errno;
        CloseHandle(job);
        errno = e;
        return -1;
    }
    std::lock_guard<std::mutex> l(childrenMutex());
    children()[(pid_t)pi.dwProcessId] = { pi.hProcess, job };
    return (pid_t)pi.dwProcessId;
}

static bool isFile(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
// SearchPath() itself would also take a program from the current directory.
extern "C++" {
static std::wstring onPath(const std::wstring& name) {
    std::wstring path(32768, L'\0');
    path.resize(GetEnvironmentVariableW(L"PATH", path.data(), (DWORD)path.size()));
    wchar_t found[4096];
    DWORD n = path.empty() ? 0 : SearchPathW(path.c_str(), name.c_str(), L".exe", 4096, found, nullptr);
    return n > 0 && n < 4096 ? std::wstring(found, n) : std::wstring();
}
static std::wstring systemProgram(const wchar_t* name) {
    wchar_t dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir, n) + L"\\" + name;
}
}
// The shell FPP ships: next to the program, in the bin directory of what it is
// part of, or on the PATH.  Never another bash, whose idea of paths (WSL's,
// Cygwin's) would depend on what the user happens to have installed.
static const std::wstring& busybox() {
    static const std::wstring found = [] {
        std::wstring dir(32768, L'\0');
        dir.resize(GetModuleFileNameW(nullptr, dir.data(), (DWORD)dir.size()));
        dir.resize(dir.find_last_of(L'\\') + 1);
        for (const wchar_t* p : { L"busybox.exe", L"..\\bin\\busybox.exe", L"..\\..\\bin\\busybox.exe" }) {
            if (isFile(dir + p)) {
                return dir + p;
            }
        }
        return onPath(L"busybox");
    }();
    return found;
}

// An argument for a .cmd or .bat file.  cmd.exe parses the line again before
// the script sees it, and by rules of its own: unless everything is quoted, and
// "%" kept from starting a variable, an argument such as a&b runs b.
static bool appendCmdArg(std::wstring& cmd, const std::wstring& a) {
    if (a.find_first_of(std::wstring(L"\r\n\0", 3)) != std::wstring::npos) {
        return false; // no way to quote these
    }
    cmd += L'"';
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
        } else {
            if (c == L'"') {
                cmd.append(slashes, L'\\');
                cmd += L'"';
            } else if (c == L'%') {
                cmd += L"%%cd:~,"; // a %, then an empty piece of %cd%
            }
            slashes = 0;
        }
        cmd += c;
    }
    cmd.append(slashes, L'\\');
    cmd += L'"';
    return true;
}

extern "C++" {
static std::string firstLine(const std::wstring& file) {
    char buf[512];
    size_t n = 0;
    if (FILE* f = _wfopen(file.c_str(), L"rb")) {
        n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
    }
    std::string s(buf, n);
    if (s.starts_with("\xef\xbb\xbf")) { // Notepad's
        s.erase(0, 3);
    }
    return s.substr(0, s.find_first_of("\r\n"));
}
}

// What Windows can't start itself: turns exe, the script, into the program
// that runs it and cmd into that program's command line.  A script's kind goes
// by its extension, as Windows users expect, and then by its #! line.
static bool useInterpreter(std::wstring& exe, char* const argv[], std::wstring& cmd) {
    std::wstring ext;
    size_t dot = exe.find_last_of(L".\\");
    if (dot != std::wstring::npos && exe[dot] == L'.') {
        ext = exe.substr(dot);
        std::transform(ext.begin(), ext.end(), ext.begin(), towlower);
    }
    if (ext == L".exe" || ext == L".com") {
        cmd = commandLine(argv);
        return true;
    }
    if (!isFile(exe)) {
        errno = ENOENT;
        return false;
    }
    if (ext == L".cmd" || ext == L".bat") {
        // As it stands: cmd takes off the outer pair of quotes.
        cmd = L"cmd.exe /e:ON /v:OFF /d /s /c \"";
        bool ok = appendCmdArg(cmd, exe);
        for (char* const* a = argv + 1; argv[0] && *a; a++) {
            cmd += L' ';
            ok = ok && appendCmdArg(cmd, wide(*a));
        }
        cmd += L'"';
        exe = systemProgram(L"cmd.exe");
        if (!ok) {
            errno = EINVAL;
        }
        return ok;
    }
    std::vector<std::wstring> with;
    if (ext == L".ps1") {
        // Windows' own PowerShell, which is always there.  Without the policy
        // it refuses every script on a PC that isn't set up for them.
        with = { systemProgram(L"WindowsPowerShell\\v1.0\\powershell.exe"), L"-NoLogo", L"-NoProfile", L"-NonInteractive",
                 L"-ExecutionPolicy", L"Bypass", L"-File" };
    } else {
        std::string name;
        if (ext == L".sh") {
            name = "sh";
        } else if (ext == L".php") {
            name = "php";
        } else if (ext == L".py") {
            name = "python";
        } else if (ext == L".pl") {
            name = "perl";
        } else {
            std::string line = firstLine(exe);
            if (line.starts_with("#!")) {
                std::istringstream in(line.substr(2));
                in >> name;
                name.erase(0, name.find_last_of("/\\") + 1);
                if (name == "env") {
                    name.clear();
                    in >> name;
                }
            }
        }
        if (name == "sh" || name == "bash" || name == "dash" || name == "ash") {
            with = { busybox(), L"sh" };
        } else if (name.starts_with("python")) {
            with = { onPath(L"python") };
            if (with[0].empty()) {
                with = { onPath(L"py") };
            }
        } else if (!name.empty()) {
            with = { onPath(wide(name.c_str())) };
        }
    }
    if (with.empty() || with[0].empty()) {
        errno = ENOEXEC;
        return false;
    }
    for (auto& w : with) {
        appendArg(cmd, w);
    }
    std::wstring script = exe;
    if (ext != L".ps1") {
        // $0, which scripts take apart with dirname and basename.
        std::replace(script.begin(), script.end(), L'\\', L'/');
    }
    bool wildcards = false;
    for (char* const* a = argv + 1; argv[0] && *a; a++) {
        wildcards = wildcards || strpbrk(*a, "*?");
    }
    if (wildcards && with[0] == busybox()) {
        // The runtime busybox is built with replaces these with the names of
        // files, quoted or not, before busybox sees them.  So they go as
        // control characters, which its shell turns back.
        appendArg(cmd, L"-c");
        appendArg(cmd, L"__s=$(printf '\\052'); __q=$(printf '\\077'); __S=$(printf '\\001'); __Q=$(printf '\\002'); __n=$#; "
                       L"while [ $__n -gt 0 ]; do __a=${1//$__S/$__s}; __a=${__a//$__Q/$__q}; shift; "
                       L"set -- \"$@\" \"$__a\"; __n=$((__n-1)); done; unset __s __q __S __Q __n __a; . \"$0\"");
        appendArg(cmd, script);
        for (char* const* a = argv + 1; *a; a++) {
            std::wstring w = wide(*a);
            std::replace(w.begin(), w.end(), L'*', L'\1');
            std::replace(w.begin(), w.end(), L'?', L'\2');
            appendArg(cmd, w);
        }
        exe = with[0];
        return true;
    }
    appendArg(cmd, script);
    for (char* const* a = argv + 1; argv[0] && *a; a++) {
        appendArg(cmd, wide(*a));
    }
    exe = with[0];
    return true;
}

pid_t fpp_spawn(const char* path, char* const argv[], char* const envp[], const char* cwd, const int fds[3]) {
    std::wstring exe = wide(path);
    if (exe.find_first_of(L"/\\") == std::wstring::npos) {
        exe = onPath(exe);
        if (exe.empty()) {
            errno = ENOENT;
            return -1;
        }
    }
    std::replace(exe.begin(), exe.end(), L'/', L'\\');
    std::wstring cmd;
    if (!useInterpreter(exe, argv, cmd)) {
        return -1;
    }
    return spawnCommand(exe, cmd, envp, cwd, fds);
}

// sh -c.  Not through cmd.exe, as Windows' own system() and popen() go: the
// command lines in FPP are written for sh.
static pid_t spawnShell(const char* command, const int fds[3]) {
    const std::wstring& bb = busybox();
    if (bb.empty()) {
        errno = ENOENT;
        return -1;
    }
    std::wstring cmd;
    for (const std::wstring& a : { bb, std::wstring(L"sh"), std::wstring(L"-c"), wide(command) }) {
        appendArg(cmd, a);
    }
    return spawnCommand(bb, cmd, nullptr, nullptr, fds);
}

int fpp_system(const char* command) {
    if (!command) {
        return !busybox().empty();
    }
    const int ours[3] = { 0, 1, 2 };
    fflush(nullptr);
    pid_t pid = spawnShell(command, ours);
    int status = 127 << 8; // "not found", as from sh
    if (pid > 0 && waitpid(pid, &status, 0) != pid) {
        return -1;
    }
    return status;
}

static std::mutex& popenMutex() {
    static std::mutex m;
    return m;
}
static std::map<FILE*, pid_t>& popenChildren() {
    static std::map<FILE*, pid_t> c;
    return c;
}
FILE* popen(const char* command, const char* mode) {
    const bool reads = mode[0] == 'r';
    int p[2];
    if (_pipe(p, 65536, _O_BINARY | _O_NOINHERIT) != 0) {
        return nullptr;
    }
    const int fds[3] = { reads ? 0 : p[0], reads ? p[1] : 1, 2 };
    fflush(nullptr);
    pid_t pid = spawnShell(command, fds);
    int e = errno;
    _close(p[reads ? 1 : 0]);
    FILE* f = pid > 0 ? _fdopen(p[reads ? 0 : 1], reads ? "rb" : "wb") : nullptr;
    if (!f) {
        _close(p[reads ? 0 : 1]);
        errno = e;
        return nullptr;
    }
    std::lock_guard<std::mutex> l(popenMutex());
    popenChildren()[f] = pid;
    return f;
}
int pclose(FILE* f) {
    pid_t pid = -1;
    {
        std::lock_guard<std::mutex> l(popenMutex());
        auto it = popenChildren().find(f);
        if (it != popenChildren().end()) {
            pid = it->second;
            popenChildren().erase(it);
        }
    }
    if (pid < 0) {
        errno = ECHILD;
        return -1;
    }
    fclose(f);
    int status = 0;
    return waitpid(pid, &status, 0) == pid ? status : -1;
}

static DWORD parentPid() {
    DWORD pid = 0;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e = {};
    e.dwSize = sizeof(e);
    for (BOOL ok = Process32FirstW(s, &e); ok && !pid; ok = Process32NextW(s, &e)) {
        if (e.th32ProcessID == GetCurrentProcessId()) {
            pid = e.th32ParentProcessID;
        }
    }
    CloseHandle(s);
    return pid;
}

// The pid our parent knows us by: that of the first of the processes that
// followed each other through fpp_exec_self(), which they pass on as
// "<first> <the one before>".  A child of ours inherits the variable too, but
// its parent is not the one named there.
static DWORD knownPid() {
    wchar_t v[64];
    DWORD first = 0, before = 0;
    if (GetEnvironmentVariableW(L"FPP_EXEC_PID", v, 64) && swscanf_s(v, L"%lu %lu", &first, &before) == 2 && before == parentPid()) {
        return first;
    }
    return GetCurrentProcessId();
}

int fpp_exec_self(char* const argv[]) {
    wchar_t exe[4096];
    GetModuleFileNameW(nullptr, exe, 4096);
    DWORD known = knownPid();
    // Where our parent's waitpid() looks for the pid that took over.  Each
    // process holds the mapping open for the next: it has to outlive this one.
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(DWORD), execName(known).c_str());
    volatile DWORD* next = m ? (DWORD*)MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, sizeof(DWORD)) : nullptr;
    if (!next) {
        return failWin32();
    }
    SetEnvironmentVariableW(L"FPP_EXEC_PID", (std::to_wstring(known) + L" " + std::to_wstring(GetCurrentProcessId())).c_str());
    const int ours[3] = { 0, 1, 2 };
    PROCESS_INFORMATION pi = {};
    // In our job already, as any process we start is.  Suspended until all is
    // in place: it may end, or do this itself, at once.
    if (!createProcess(exe, commandLine(argv), nullptr, nullptr, ours, nullptr, pi, CREATE_SUSPENDED)) {
        return -1;
    }
    HANDLE theirs;
    DuplicateHandle(GetCurrentProcess(), m, pi.hProcess, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS);
    *next = pi.dwProcessId;
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, pi.dwThreadId);
    ResumeThread(t);
    TerminateProcess(GetCurrentProcess(), EXEC_EXIT_CODE);
    return -1;
}

// The process that now stands for the child known as pid, or null when it has
// ended as well.
static HANDLE execSuccessor(pid_t pid) {
    HANDLE next = nullptr;
    if (HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, execName((DWORD)pid).c_str())) {
        if (volatile DWORD* p = (DWORD*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(DWORD))) {
            for (DWORD tried = 0; !next && *p != tried;) {
                tried = *p;
                next = OpenProcess(PROCESS_ALL_ACCESS, FALSE, tried);
            }
            UnmapViewOfFile((void*)p);
        }
        CloseHandle(m);
    }
    return next;
}

int fpp_end_with_us(pid_t pid) {
    std::lock_guard<std::mutex> l(childrenMutex());
    auto it = children().find(pid);
    if (it == children().end()) {
        errno = ECHILD;
        return -1;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION i = {};
    i.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    return SetInformationJobObject(it->second.job, JobObjectExtendedLimitInformation, &i, sizeof(i)) ? 0 : failWin32();
}

pid_t waitpid(pid_t pid, int* status, int options) {
    DWORD code = 0;
    while (true) {
        HANDLE h;
        {
            std::lock_guard<std::mutex> l(childrenMutex());
            auto it = children().find(pid);
            // A second waiter needs a handle of its own: the first closes this one.
            if (it == children().end() ||
                !DuplicateHandle(GetCurrentProcess(), it->second.process, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                errno = ECHILD;
                return -1;
            }
        }
        DWORD w = WaitForSingleObject(h, (options & WNOHANG) ? 0 : INFINITE);
        DWORD waited = GetProcessId(h);
        if (w == WAIT_OBJECT_0) {
            GetExitCodeProcess(h, &code);
        }
        CloseHandle(h);
        if (w == WAIT_TIMEOUT) {
            return 0;
        }
        std::lock_guard<std::mutex> l(childrenMutex());
        auto it = children().find(pid);
        if (it == children().end()) {
            errno = ECHILD; // the other waiter collected it
            return -1;
        }
        if (GetProcessId(it->second.process) != waited) {
            continue; // the other waiter moved on to what took over
        }
        if (code == EXEC_EXIT_CODE) {
            if (HANDLE next = execSuccessor(pid)) {
                CloseHandle(it->second.process);
                it->second.process = next;
                continue;
            }
            code = 1; // what took over is gone already, and its status with it
        }
        // What the child started lives on, as on POSIX.
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION i = {};
        SetInformationJobObject(it->second.job, JobObjectExtendedLimitInformation, &i, sizeof(i));
        CloseHandle(it->second.job);
        CloseHandle(it->second.process);
        children().erase(it);
        break;
    }
    if (status) {
        // An unhandled exception ends a process with its NTSTATUS, 0xC0000005
        // for one: report those as a signal, and kill()'s as the one it sent.
        if (code == 0xC0000005) {
            *status = SIGSEGV;
        } else if ((code & 0xF0000000) == 0xC0000000) {
            *status = SIGABRT;
        } else if ((code & 0xFFFFFF00) == 0xF0F0F000) {
            *status = code & 0x7f;
        } else {
            *status = (code & 0xff) << 8;
        }
    }
    return pid;
}


int kill(pid_t pid, int sig) {
    bool tree = pid < 0;
    if (tree) {
        pid = -pid;
    }
    HANDLE h = nullptr, job = nullptr;
    const DWORD access = PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION;
    {
        std::lock_guard<std::mutex> l(childrenMutex());
        auto it = children().find(pid);
        if (it != children().end()) {
            HANDLE next = nullptr;
            DWORD code = 0;
            if (GetExitCodeProcess(it->second.process, &code) && code == EXEC_EXIT_CODE && (next = execSuccessor(pid))) {
                CloseHandle(it->second.process);
                it->second.process = next;
            }
            DuplicateHandle(GetCurrentProcess(), it->second.process, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
            if (tree) {
                DuplicateHandle(GetCurrentProcess(), it->second.job, GetCurrentProcess(), &job, 0, FALSE, DUPLICATE_SAME_ACCESS);
            }
        } else {
            h = OpenProcess(sig ? access : SYNCHRONIZE, FALSE, (DWORD)pid);
        }
    }
    if (!h) {
        errno = GetLastError() == ERROR_ACCESS_DENIED ? EPERM : ESRCH;
        return -1;
    }
    int rc = 0;
    bool ended = WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    if (ended && !job) {
        errno = ESRCH;
        rc = -1;
    } else if (sig == SIGTERM || sig == SIGKILL) {
        HANDLE ask = sig == SIGTERM && !ended ? OpenEventW(EVENT_MODIFY_STATE, FALSE, stopEventName(GetProcessId(h)).c_str()) : nullptr;
        if (ask) {
            SetEvent(ask);
            CloseHandle(ask);
        } else if (!(job ? TerminateJobObject(job, 0xF0F0F000 | sig) : TerminateProcess(h, 0xF0F0F000 | sig))) {
            errno = EPERM;
            rc = -1;
        }
    } else if (sig != 0 && sig != SIGCONT) {
        errno = EINVAL;
        rc = -1;
    }
    CloseHandle(h);
    if (job) {
        CloseHandle(job);
    }
    return rc;
}

long sysconf(int name) {
    SYSTEM_INFO si;
    MEMORYSTATUSEX m = {};
    m.dwLength = sizeof(m);
    switch (name) {
    case _SC_PAGESIZE:
        return 4096;
    case _SC_PHYS_PAGES:
        GlobalMemoryStatusEx(&m);
        return (long)std::min<unsigned long long>(m.ullTotalPhys / 4096, LONG_MAX);
    case _SC_NPROCESSORS_ONLN:
        GetSystemInfo(&si);
        return (long)si.dwNumberOfProcessors;
    case _SC_OPEN_MAX:
        return _getmaxstdio();
    }
    errno = EINVAL;
    return -1;
}

static void (*terminateHandler)(void) = nullptr;

static BOOL WINAPI consoleControl(DWORD type) {
    terminateHandler();
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) {
        Sleep(INFINITE); // the process is ended when this returns
    }
    return TRUE;
}

void fpp_on_terminate(void (*handler)(void)) {
    bool first = terminateHandler == nullptr;
    terminateHandler = handler;
    if (!first) {
        return;
    }
    HANDLE wait;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, stopEventName(GetCurrentProcessId()).c_str());
    if (ev) {
        RegisterWaitForSingleObject(&wait, ev, [](PVOID, BOOLEAN) { terminateHandler(); }, nullptr, INFINITE, WT_EXECUTEDEFAULT);
    }
    SetConsoleCtrlHandler(consoleControl, TRUE);
}

pid_t getppid(void) {
    // Windows keeps the number of a parent that has ended, and reuses it, so
    // the parent is held by a handle from the first call on.
    struct Parent {
        DWORD pid = 0;
        HANDLE process = nullptr;
        Parent() {
            pid = parentPid();
            process = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
        }
    };
    static Parent parent;
    return parent.process && WaitForSingleObject(parent.process, 0) == WAIT_TIMEOUT ? (pid_t)parent.pid : 1;
}

void fpp_default_gateway(const char* interfaceName, char* out, size_t len) {
    MIB_IPFORWARD_TABLE2* t = nullptr;
    NET_IFINDEX index = fpp_if_nametoindex(interfaceName);
    if (!index || GetIpForwardTable2(AF_INET, &t) != NO_ERROR) {
        return;
    }
    ULONG best = ULONG_MAX;
    for (ULONG i = 0; i < t->NumEntries; i++) {
        auto& r = t->Table[i];
        if (r.InterfaceIndex == index && r.DestinationPrefix.PrefixLength == 0 && r.NextHop.Ipv4.sin_addr.s_addr && r.Metric < best) {
            best = r.Metric;
            inet_ntop(AF_INET, &r.NextHop.Ipv4.sin_addr, out, len);
        }
    }
    FreeMibTable(t);
}

// ---------------------------------------------------------------- ping

namespace {
struct Echo {
    int fd;
    sockaddr_in to;
    icmp header;
    int timeoutMs;
    std::vector<char> data, reply;
};
HANDLE icmpHandle = INVALID_HANDLE_VALUE;
HANDLE icmpThread = nullptr;

void WINAPI echoDone(PVOID ctx, PIO_STATUS_BLOCK, ULONG) {
    std::unique_ptr<Echo> e((Echo*)ctx);
    if (IcmpParseReplies(e->reply.data(), (DWORD)e->reply.size()) == 0) {
        return; // no answer: the caller times its pings itself
    }
    auto* r = (ICMP_ECHO_REPLY*)e->reply.data();
    if (r->Status != IP_SUCCESS) {
        return;
    }
    struct {
        ip i;
        icmp c;
    } p = {};
    p.i.ip_vhl = 0x45;
    p.i.ip_p = IPPROTO_ICMP;
    p.i.ip_src.s_addr = r->Address;
    p.c = e->header;
    p.c.icmp_type = ICMP_ECHOREPLY;
    fpp_send(e->fd, &p, sizeof(p), 0);
}
void CALLBACK startEcho(ULONG_PTR ctx) {
    Echo* e = (Echo*)ctx;
    e->reply.resize(sizeof(ICMP_ECHO_REPLY) + e->data.size() + 8 + sizeof(IO_STATUS_BLOCK));
    DWORD n = IcmpSendEcho2(icmpHandle, nullptr, (PIO_APC_ROUTINE)echoDone, e, e->to.sin_addr.s_addr, e->data.data(),
                            (WORD)e->data.size(), nullptr, e->reply.data(), (DWORD)e->reply.size(), e->timeoutMs);
    if (n == 0 && GetLastError() != ERROR_IO_PENDING) {
        delete e;
    }
}
int icmpWriter = -1;
} // namespace

int fpp_icmp_socket(void) {
    int fds[2];
    if (loopbackPair(SOCK_DGRAM, 0, fds) != 0) {
        return -1;
    }
    if (!icmpThread) {
        icmpHandle = IcmpCreateFile();
        // The replies arrive as calls on the thread that sent the pings, which
        // has to be waiting for them: so that is all this one does.
        icmpThread = CreateThread(nullptr, 0, [](PVOID) -> DWORD {
            while (true) {
                SleepEx(INFINITE, TRUE);
            } }, nullptr, 0, nullptr);
    } else {
        fpp_close(icmpWriter);
    }
    icmpWriter = fds[1];
    return fds[0];
}
int fpp_icmp_echo(int, const struct sockaddr_in* to, const void* packet, size_t len, int timeoutMs) {
    Echo* e = new Echo{ icmpWriter, *to, *(const icmp*)packet, timeoutMs, {}, {} };
    e->data.assign((const char*)packet + sizeof(icmp), (const char*)packet + len);
    if (!QueueUserAPC(startEcho, icmpThread, (ULONG_PTR)e)) {
        delete e;
        return failWin32();
    }
    return 0;
}

// ---------------------------------------------------------------- threads

namespace {
struct ThreadStart {
    void* (*fn)(void*);
    void* arg;
};
unsigned __stdcall threadMain(void* p) {
    ThreadStart s = *(ThreadStart*)p;
    delete (ThreadStart*)p;
    s.fn(s.arg);
    return 0;
}
} // namespace

int pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg) {
    auto* s = new ThreadStart{ fn, arg };
    uintptr_t h = _beginthreadex(nullptr, a ? (unsigned)a->stack : 0, threadMain, s, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) {
        delete s;
        return errno;
    }
    *t = (HANDLE)h;
    return 0;
}
int pthread_join(pthread_t t, void** ret) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    if (ret) {
        *ret = nullptr;
    }
    return 0;
}
int pthread_detach(pthread_t t) {
    CloseHandle(t);
    return 0;
}
int pthread_setname_np(pthread_t t, const char* name) {
    return SUCCEEDED(SetThreadDescription(t, wide(name).c_str())) ? 0 : EINVAL;
}

// ---------------------------------------------------------------- getopt

char* optarg = nullptr;
int optind = 1, opterr = 1, optopt = 0;
static int optPos = 0; // within a bundle of short options

// Options have to come before the other arguments (POSIX order; glibc's
// reordering is not done).
int getopt_long(int argc, char* const argv[], const char* opts, const struct option* longopts, int* longindex) {
    optarg = nullptr;
    if (optind >= argc || (optPos == 0 && (argv[optind][0] != '-' || argv[optind][1] == '\0'))) {
        return -1;
    }
    char* arg = argv[optind];
    if (optPos == 0 && arg[1] == '-') {
        optind++;
        if (arg[2] == '\0') {
            return -1;
        }
        const char* name = arg + 2;
        const char* eq = strchr(name, '=');
        size_t n = eq ? (size_t)(eq - name) : strlen(name);
        int found = -1, matches = 0;
        for (int i = 0; longopts && longopts[i].name; i++) {
            if (strncmp(longopts[i].name, name, n) == 0) {
                if (strlen(longopts[i].name) == n) {
                    found = i;
                    matches = 1;
                    break;
                }
                found = i;
                matches++;
            }
        }
        if (matches != 1) {
            if (opterr) {
                fprintf(stderr, "%s: %s option '--%.*s'\n", argv[0], matches ? "ambiguous" : "unrecognized", (int)n, name);
            }
            optopt = 0;
            return '?';
        }
        const option& o = longopts[found];
        if (eq && o.has_arg == no_argument) {
            if (opterr) {
                fprintf(stderr, "%s: option '--%s' takes no argument\n", argv[0], o.name);
            }
            return '?';
        }
        if (eq) {
            optarg = const_cast<char*>(eq + 1);
        } else if (o.has_arg == required_argument) {
            if (optind >= argc) {
                if (opterr) {
                    fprintf(stderr, "%s: option '--%s' needs an argument\n", argv[0], o.name);
                }
                return opts && opts[0] == ':' ? ':' : '?';
            }
            optarg = argv[optind++];
        }
        if (longindex) {
            *longindex = found;
        }
        if (o.flag) {
            *o.flag = o.val;
            return 0;
        }
        return o.val;
    }
    if (optPos == 0) {
        optPos = 1;
    }
    int c = (unsigned char)arg[optPos++];
    const char* o = c == ':' ? nullptr : strchr(opts, c);
    bool last = arg[optPos] == '\0';
    if (o && o[1] == ':') {
        if (!last) {
            optarg = arg + optPos;
        } else if (o[2] != ':') {
            if (optind + 1 >= argc) {
                if (opterr) {
                    fprintf(stderr, "%s: option '-%c' needs an argument\n", argv[0], c);
                }
                optopt = c;
                optind++;
                optPos = 0;
                return opts[0] == ':' ? ':' : '?';
            }
            optarg = argv[++optind];
        }
        last = true;
    }
    if (last) {
        optind++;
        optPos = 0;
    }
    if (!o) {
        if (opterr) {
            fprintf(stderr, "%s: unrecognized option '-%c'\n", argv[0], c);
        }
        optopt = c;
        return '?';
    }
    return c;
}
int getopt(int argc, char* const argv[], const char* opts) {
    return getopt_long(argc, argv, opts, nullptr, nullptr);
}

// Shell patterns: * ? [set] and \x.  FNM_PATHNAME keeps * and ? off '/'.
int fnmatch(const char* p, const char* s, int flags) {
    for (; *p; p++, s++) {
        bool slash = *s == '/' && (flags & FNM_PATHNAME);
        switch (*p) {
        case '*':
            while (*p == '*') {
                p++;
            }
            for (;; s++) {
                if (fnmatch(p, s, flags) == 0) {
                    return 0;
                }
                if (!*s || (*s == '/' && (flags & FNM_PATHNAME))) {
                    return FNM_NOMATCH;
                }
            }
        case '?':
            if (!*s || slash) {
                return FNM_NOMATCH;
            }
            break;
        case '[': {
            if (!*s || slash) {
                return FNM_NOMATCH;
            }
            const char* q = p + 1;
            bool negate = *q == '!' || *q == '^', hit = false;
            q += negate;
            for (const char* start = q; *q && (*q != ']' || q == start); q++) {
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    hit |= *q <= *s && *s <= q[2];
                    q += 2;
                } else {
                    hit |= *q == *s;
                }
            }
            if (!*q) { // no closing bracket: an ordinary '['
                if (*s != '[') {
                    return FNM_NOMATCH;
                }
                break;
            }
            if (hit == negate) {
                return FNM_NOMATCH;
            }
            p = q;
            break;
        }
        case '\\':
            if (p[1]) {
                p++;
            }
            [[fallthrough]];
        default:
            if (*p != *s) {
                return FNM_NOMATCH;
            }
        }
    }
    return *s ? FNM_NOMATCH : 0;
}

} // extern "C"

std::string fpp_busybox_path() {
    std::string p = narrow(busybox().c_str());
    std::replace(p.begin(), p.end(), '\\', '/');
    return p;
}

int fpp_open_url(const char* url) {
    return (INT_PTR)ShellExecuteW(nullptr, L"open", wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32 ? 0 : -1;
}

std::string fpp_program_of(pid_t pid) {
    std::string p;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid)) {
        wchar_t buf[4096];
        DWORD n = 4096;
        if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0 && QueryFullProcessImageNameW(h, 0, buf, &n)) {
            char out[8192];
            int len = WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, out, sizeof(out), nullptr, nullptr);
            p.assign(out, len);
            std::replace(p.begin(), p.end(), '\\', '/');
        }
        CloseHandle(h);
    }
    return p;
}
