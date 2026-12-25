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

// The POSIX subset FPP uses, for Windows (MSVC).  Every header in
// this directory (unistd.h, sys/socket.h, ...) is a one-line include of this
// file, so code written for Linux and macOS finds the names it expects.  Only
// the Windows build has this directory on its include path.
//
// DESCRIPTORS.  POSIX has one descriptor space; Windows has two, C runtime
// descriptors (files) and SOCKETs, whose numbers overlap.  Here a socket is
// its SOCKET value with FPP_SOCKET_FD_BIT set, so close()/read()/write()/
// fcntl()/poll() can tell which kind they were given.  A socket handed to or
// taken from another library (curl, mosquitto, GStreamer) is a bare SOCKET and
// has to go through FPPNativeSocket() / FPPSocketFD().
//
// NOT HERE, on purpose: fork() and exec*().  There is no honest emulation, and
// a stub that fails at run time would hide the call sites that need
// CreateProcess.  They stay compile errors until each one is ported.

#ifndef _WIN32
#error "win32/include is only for the Windows build"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#if !defined(NOGDI) && !defined(FPP_WITH_GDI)
#define NOGDI
#endif
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#ifndef _USE_MATH_DEFINES
#define _USE_MATH_DEFINES
#endif

// Hides the CRT's own old POSIX names (open, read, struct stat, O_RDONLY, ...):
// they take other types than POSIX does and would compete with the ones below.
#if !defined(_CRT_DECLARE_NONSTDC_NAMES) || _CRT_DECLARE_NONSTDC_NAMES
#error "the Windows build needs -D_CRT_DECLARE_NONSTDC_NAMES=0"
#endif

// Winsock's pollfd holds a SOCKET; the one below holds a descriptor.
#define pollfd fpp_ws_pollfd
#include <winsock2.h>
#undef pollfd
#include <ws2tcpip.h>
#include <mswsock.h>
#include <afunix.h>
#include <windows.h>

#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <math.h>
#include <process.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifdef __cplusplus
#include <atomic>
#include <type_traits>

// drogon's library has these two, and its headers declare them like this.
__declspec(dllimport) char* strptime(const char* s, const char* fmt, struct tm* tm);
__declspec(dllimport) time_t timegm(struct tm* tm);
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------- types
#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef intptr_t ssize_t;
#endif
typedef int pid_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned short mode_t;
typedef uint64_t ino_t;
typedef uint64_t dev_t;
typedef uint32_t in_addr_t; // as trantor declares it
typedef unsigned short in_port_t;
typedef unsigned short sa_family_t;
typedef unsigned int useconds_t;
typedef int clockid_t;
typedef long long off_t;
typedef unsigned int uint;

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef IFNAMSIZ
#define IFNAMSIZ 256
#endif

// ---------------------------------------------------------------- descriptors
#define FPP_SOCKET_FD_BIT 0x40000000
#define FPP_IS_SOCKET_FD(fd) ((fd) >= 0 && ((fd) & FPP_SOCKET_FD_BIT))
static inline SOCKET FPPNativeSocket(int fd) {
    return FPP_IS_SOCKET_FD(fd) ? (SOCKET)(fd & ~FPP_SOCKET_FD_BIT) : INVALID_SOCKET;
}
static inline int FPPSocketFD(SOCKET s) {
    return s == INVALID_SOCKET ? -1 : (int)((unsigned int)s | FPP_SOCKET_FD_BIT);
}

#ifndef F_OK
#define F_OK 0
#define X_OK 0
#define W_OK 2
#define R_OK 4
#endif
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif
#define O_RDONLY _O_RDONLY
#define O_WRONLY _O_WRONLY
#define O_RDWR _O_RDWR
#define O_APPEND _O_APPEND
#define O_CREAT _O_CREAT
#define O_TRUNC _O_TRUNC
#define O_EXCL _O_EXCL
#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define FD_CLOEXEC 1
#define O_NONBLOCK 0x01000000
#define O_CLOEXEC _O_NOINHERIT
#define O_NOFOLLOW 0
#define O_DIRECTORY 0
#define O_SYNC 0
#define O_DSYNC 0
#define O_NOCTTY 0
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

int fpp_open(const char* path, int flags, ...);
int fpp_close(int fd);
ssize_t fpp_read(int fd, void* buf, size_t len);
ssize_t fpp_write(int fd, const void* buf, size_t len);
int fpp_fcntl(int fd, int cmd, ...);
int fpp_pipe(int fds[2]);
int fpp_ftruncate(int fd, long long len);
int fpp_fsync(int fd);
int fpp_flock(int fd, int op);
int fpp_mkdir(const char* path, int mode);
// Windows' own fails if there is a file at the new name already.  A macro, as
// a function with the same parameters can't be overloaded.
int fpp_rename(const char* from, const char* to);
#define rename fpp_rename
ssize_t pread(int fd, void* buf, size_t len, off_t off);
ssize_t pwrite(int fd, const void* buf, size_t len, off_t off);
int link(const char* target, const char* name);
#define FNM_PATHNAME 1
#define FNM_NOMATCH 1
int fnmatch(const char* pattern, const char* s, int flags);

// ---------------------------------------------------------------- sockets
#define SOCK_CLOEXEC 0x02000000
#define SOCK_NONBLOCK 0x01000000
#define MSG_DONTWAIT 0x01000000
#define MSG_NOSIGNAL 0
// Not a BSD flag here, and one FPP only reports.
#ifndef MSG_TRUNC
#define MSG_TRUNC 0x0100
#endif
#ifndef SO_REUSEPORT
// SO_REUSEADDR on Windows already means what SO_REUSEPORT does elsewhere.
#define SO_REUSEPORT SO_REUSEADDR
#endif
#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#define SHUT_WR SD_SEND
#define SHUT_RDWR SD_BOTH
#endif

struct iovec {
    void* iov_base;
    size_t iov_len;
};
struct msghdr {
    void* msg_name;
    socklen_t msg_namelen;
    struct iovec* msg_iov;
    size_t msg_iovlen;
    void* msg_control;
    size_t msg_controllen;
    int msg_flags;
};
struct pollfd {
    int fd;
    short events;
    short revents;
};
struct mmsghdr {
    struct msghdr msg_hdr;
    unsigned int msg_len;
};

int fpp_socket(int domain, int type, int protocol);
int fpp_accept(int fd, struct sockaddr* addr, socklen_t* len);
// <the user's temporary directory>/fppd/<name>, where /run/fppd/<name> is used
// elsewhere.  The string lives as long as the process.
const char* fpp_runtime_path(const char* name);
int fpp_bind(int fd, const struct sockaddr* addr, socklen_t len);
int fpp_connect(int fd, const struct sockaddr* addr, socklen_t len);
int fpp_listen(int fd, int backlog);
int fpp_shutdown(int fd, int how);
int fpp_getsockname(int fd, struct sockaddr* addr, socklen_t* len);
int fpp_getpeername(int fd, struct sockaddr* addr, socklen_t* len);
int fpp_setsockopt(int fd, int level, int name, const void* val, socklen_t len);
int fpp_getsockopt(int fd, int level, int name, void* val, socklen_t* len);
ssize_t fpp_send(int fd, const void* buf, size_t len, int flags);
ssize_t fpp_recv(int fd, void* buf, size_t len, int flags);
ssize_t fpp_sendto(int fd, const void* buf, size_t len, int flags, const struct sockaddr* to, socklen_t tolen);
ssize_t fpp_recvfrom(int fd, void* buf, size_t len, int flags, struct sockaddr* from, socklen_t* fromlen);
ssize_t fpp_sendmsg(int fd, const struct msghdr* msg, int flags);
ssize_t fpp_recvmsg(int fd, struct msghdr* msg, int flags);
int fpp_sendmmsg(int fd, struct mmsghdr* msgs, unsigned int n, int flags);
int fpp_recvmmsg(int fd, struct mmsghdr* msgs, unsigned int n, int flags, struct timespec* timeout);
int fpp_poll(struct pollfd* fds, unsigned long n, int timeout);
int fpp_socketpair(int domain, int type, int protocol, int fds[2]);
typedef unsigned long nfds_t;

// ---------------------------------------------------------------- interfaces
#ifndef IFF_RUNNING
#define IFF_RUNNING 0x40
#endif
struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name; // the adapter's friendly name ("Ethernet", "Wi-Fi")
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
    union {
        struct sockaddr* ifa_broadaddr;
        struct sockaddr* ifa_dstaddr;
    };
    void* ifa_data;
};
int getifaddrs(struct ifaddrs** out);
// Calls `changed` on a thread of Windows' own after any address or interface
// change, for as long as the process runs.
int fpp_watch_network(void (*changed)(void)); // 0 if it could not
void freeifaddrs(struct ifaddrs* ifa);
// Calls `changed` on a thread of Windows' own after a file in the folder (not
// in the ones under it) is written, made, renamed or deleted, for as long as
// the process runs.
int fpp_watch_folder(const char* path, void (*changed)(void)); // 0 if it could not
unsigned int fpp_if_nametoindex(const char* name);
char* fpp_if_indextoname(unsigned int index, char* name);

// ---------------------------------------------------------------- time
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_MONOTONIC_RAW 1
#define CLOCK_BOOTTIME 1
struct timezone {
    int tz_minuteswest;
    int tz_dsttime;
};
int clock_gettime(clockid_t id, struct timespec* ts);
int gettimeofday(struct timeval* tv, void* tz);
int usleep(useconds_t us);
unsigned int sleep(unsigned int seconds);
int nanosleep(const struct timespec* req, struct timespec* rem);
static inline struct tm* localtime_r(const time_t* t, struct tm* out) { return localtime_s(out, t) == 0 ? out : NULL; }
static inline struct tm* gmtime_r(const time_t* t, struct tm* out) { return gmtime_s(out, t) == 0 ? out : NULL; }

// ---------------------------------------------------------------- strings, stdlib
static inline int strcasecmp(const char* a, const char* b) { return _stricmp(a, b); }
static inline int strncasecmp(const char* a, const char* b, size_t n) { return _strnicmp(a, b, n); }
static inline char* strtok_r(char* s, const char* d, char** save) { return strtok_s(s, d, save); }
static inline int strerror_r(int e, char* buf, size_t len) { return strerror_s(buf, len, e); }
char* strcasestr(const char* hay, const char* needle);
int setenv(const char* name, const char* value, int overwrite);
int unsetenv(const char* name);
int rand_r(unsigned int* seed);
static inline long random(void) { return ((long)rand() << 15) | rand(); }
static inline void srandom(unsigned int s) { srand(s); }
int mkstemp(char* tmpl);
char* realpath(const char* path, char* resolved);
ssize_t readlink(const char* path, char* buf, size_t len);
int symlink(const char* target, const char* link);
#define _SC_PAGESIZE 1
#define _SC_PHYS_PAGES 2
#define _SC_NPROCESSORS_ONLN 3
#define _SC_OPEN_MAX 4
long sysconf(int name);
#define fseeko _fseeki64
#define ftello _ftelli64
static inline int getpagesize(void) { return 4096; }
// Windows has no line buffering: _IOLBF buffers whole blocks there, and a size
// of 0 is an error.  Unbuffered, each printf() is still one write.
static inline int fpp_setvbuf(FILE* f, char* buf, int mode, size_t size) {
    if (mode == _IOLBF) {
        return setvbuf(f, NULL, _IONBF, 0);
    }
    return setvbuf(f, buf, mode, size);
}
#define setvbuf fpp_setvbuf
static inline char* strdup(const char* s) { return _strdup(s); }
static inline void tzset(void) { _tzset(); }
static inline char* ctime_r(const time_t* t, char* buf) { return ctime_s(buf, 26, t) == 0 ? buf : NULL; }
ssize_t getline(char** line, size_t* cap, FILE* f);
static inline uid_t getuid(void) { return 0; }
static inline uid_t geteuid(void) { return 0; }
static inline gid_t getgid(void) { return 0; }
static inline int fchmod(int fd, mode_t mode) { (void)fd; (void)mode; return 0; }
static inline int chown(const char* p, uid_t u, gid_t g) { (void)p; (void)u; (void)g; return 0; }
static inline int fchown(int fd, uid_t u, gid_t g) { (void)fd; (void)u; (void)g; return 0; }
static inline void sync(void) {}
static inline mode_t umask(mode_t m) { (void)m; return 0; }

#define S_IFMT _S_IFMT
#define S_IFDIR _S_IFDIR
#define S_IFREG _S_IFREG
#define S_IFCHR _S_IFCHR
#define S_IFLNK 0xA000
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)

// 64-bit sizes, sub-second times and a real inode, none of which _stat64 has.
struct stat {
    uint64_t st_dev;
    uint64_t st_ino;
    unsigned short st_mode;
    unsigned int st_nlink;
    uid_t st_uid;
    gid_t st_gid;
    uint64_t st_rdev;
    long long st_size;
    long st_blksize;
    long long st_blocks;
    struct timespec st_atim;
    struct timespec st_mtim;
    struct timespec st_ctim;
};
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec
int fpp_stat(const char* path, struct stat* st);
int fpp_lstat(const char* path, struct stat* st);
int fpp_fstat(int fd, struct stat* st);
#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#define S_IWUSR _S_IWRITE
#define S_IXUSR _S_IEXEC
#define S_IRWXU (_S_IREAD | _S_IWRITE | _S_IEXEC)
#define S_IRGRP 0
#define S_IWGRP 0
#define S_IXGRP 0
#define S_IRWXG 0
#define S_IROTH 0
#define S_IWOTH 0
#define S_IXOTH 0
#define S_IRWXO 0
#endif

// ---------------------------------------------------------------- directories
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define DT_LNK 10
struct dirent {
    unsigned char d_type;
    char d_name[1024]; // UTF-8
};
typedef struct FPPDir DIR;
DIR* opendir(const char* path);
struct dirent* readdir(DIR* d);
int closedir(DIR* d);

// ---------------------------------------------------------------- memory maps
#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define MAP_ANON MAP_ANONYMOUS
#define MAP_FAILED ((void*)-1)
#define MS_SYNC 4
#define MS_ASYNC 1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED 3
#define MADV_DONTNEED 4
void* mmap(void* addr, size_t len, int prot, int flags, int fd, long long off);
int munmap(void* addr, size_t len);
int msync(void* addr, size_t len, int flags);
static inline int madvise(void* a, size_t l, int adv) { (void)a; (void)l; (void)adv; return 0; }
static inline int mlock(const void* a, size_t l) { return VirtualLock((void*)a, l) ? 0 : -1; }
// Backed by files in the temporary folder, so the name can be opened again.
int shm_open(const char* name, int flags, mode_t mode);
int shm_unlink(const char* name);

// ---------------------------------------------------------------- shared libraries
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 0
#define RTLD_NOLOAD 4
#define RTLD_DEFAULT ((void*)0)
void* dlopen(const char* path, int flags);
void* dlsym(void* handle, const char* name);
int dlclose(void* handle);
char* dlerror(void);
typedef struct {
    const char* dli_fname;
    void* dli_fbase;
    const char* dli_sname; // always NULL here
    void* dli_saddr;
} Dl_info;
int dladdr(const void* addr, Dl_info* info);

// ---------------------------------------------------------------- processes
#ifndef SIGKILL
#define SIGKILL 9
#define SIGPIPE 13
#define SIGHUP 1
#define SIGQUIT 3
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGCHLD 17
#define SIGCONT 18
#endif
#define WNOHANG 1
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0)
#define WTERMSIG(s) ((s) & 0x7f)
// Only 0 (is it there?), SIGTERM and SIGKILL do anything.  SIGTERM asks a
// program that called fpp_on_terminate() to stop, and ends any other at once.
// A negative pid is a child of ours and everything it started.
int kill(pid_t pid, int sig);
// This program's SIGTERM and SIGINT: from kill(), Ctrl-C, closing the console
// or signing out.  Called on another thread.
void fpp_on_terminate(void (*handler)(void));
// Windows ends sleeps and timed waits on a 15.6 ms tick unless a program asks
// for better, which is no use at 40 or 100 frames a second.  1 ms from here on.
void fpp_precise_timers(void);
// While working, Windows does not put the computer to sleep for want of a user.
// With `video` on the screen, the display stays on too.  Call it from one thread.
void fpp_keep_awake(int working, int video);
// execv() of this same program: starts it again with argv and ends this
// process.  Whoever started this one with fpp_spawn() goes on seeing one child
// with the pid it knows.  Returns only on failure.
int fpp_exec_self(char* const argv[]);
// The child, and what it started, ends when this process does, however it does.
int fpp_end_with_us(pid_t pid);
// The parent's pid, or 1 once it has ended.
pid_t getppid(void);
// For children started with fpp_spawn().  Status is in the W*() form above.
pid_t waitpid(pid_t pid, int* status, int options);
// CreateProcess: argv is quoted for the MSVC runtime's parser; envp NULL
// inherits; fds[] are the child's stdin/stdout/stderr, -1 for none.  The only
// handles the child inherits are those three.  Returns the pid, or -1.
// A path with no slash is looked up in PATH.
// path may be a script: .ps1, .cmd, .bat, .sh, .php, .py and .pl, or any with a
// #! line, run in their own interpreter.
pid_t fpp_spawn(const char* path, char* const argv[], char* const envp[], const char* cwd, const int fds[3]);
#ifdef __cplusplus
} // extern "C"
#include <string>
// The program a process runs, or "".
std::string fpp_program_of(pid_t pid);
// The busybox.exe scripts run in, "" if there is none.
std::string fpp_busybox_path();
// Opens a page in the user's browser.
int fpp_open_url(const char* url);
extern "C" {
#endif

// ---------------------------------------------------------------- ping
struct ip {
    uint8_t ip_vhl, ip_tos;
    uint16_t ip_len, ip_id, ip_off;
    uint8_t ip_ttl, ip_p;
    uint16_t ip_sum;
    struct in_addr ip_src, ip_dst;
};
struct icmp {
    uint8_t icmp_type, icmp_code;
    uint16_t icmp_cksum, icmp_id, icmp_seq;
};
#define ICMP_MINLEN 8
#define ICMP_ECHO 8
#define ICMP_ECHOREPLY 0
// A raw ICMP socket needs administrator rights, so pings go through the ICMP
// API.  Each reply is read from the socket as an IP packet; its sender is in
// ip_src, not in recvfrom()'s address.
int fpp_icmp_socket(void);
// The IPv4 default gateway through an interface; out is unchanged without one.
void fpp_default_gateway(const char* interfaceName, char* out, size_t len);
int fpp_icmp_echo(int fd, const struct sockaddr_in* to, const void* packet, size_t len, int timeoutMs);

static inline pid_t gettid(void) { return (pid_t)GetCurrentThreadId(); }
// These run the command in the sh that comes with FPP (busybox), and their
// result is a wait status, for the W*() macros above.
FILE* popen(const char* cmd, const char* mode);
int pclose(FILE* f);
int fpp_system(const char* cmd);
#define system(cmd) fpp_system(cmd)

// ---------------------------------------------------------------- threads
// Only what FPP calls directly; everything else uses std::thread.
typedef SRWLOCK pthread_mutex_t;
typedef int pthread_mutexattr_t;
typedef CONDITION_VARIABLE pthread_cond_t;
typedef HANDLE pthread_t;
typedef struct {
    size_t stack;
} pthread_attr_t;
#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
static inline int pthread_mutexattr_init(pthread_mutexattr_t* a) { *a = 0; return 0; }
static inline int pthread_mutexattr_destroy(pthread_mutexattr_t* a) { (void)a; return 0; }
static inline int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a) { (void)a; InitializeSRWLock(m); return 0; }
static inline int pthread_mutex_destroy(pthread_mutex_t* m) { (void)m; return 0; }
static inline int pthread_mutex_lock(pthread_mutex_t* m) { AcquireSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t* m) { ReleaseSRWLockExclusive(m); return 0; }
static inline int pthread_mutex_trylock(pthread_mutex_t* m) { return TryAcquireSRWLockExclusive(m) ? 0 : EBUSY; }
static inline int pthread_attr_init(pthread_attr_t* a) { a->stack = 0; return 0; }
static inline int pthread_attr_destroy(pthread_attr_t* a) { (void)a; return 0; }
static inline int pthread_attr_setstacksize(pthread_attr_t* a, size_t n) { a->stack = n; return 0; }
int pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg);
int pthread_join(pthread_t t, void** ret); // the return value is not kept
int pthread_detach(pthread_t t);
static inline pthread_t pthread_self(void) { return GetCurrentThread(); }
int pthread_setname_np(pthread_t t, const char* name);

// ---------------------------------------------------------------- getopt
#define no_argument 0
#define required_argument 1
#define optional_argument 2
struct option {
    const char* name;
    int has_arg;
    int* flag;
    int val;
};
extern char* optarg;
extern int optind, opterr, optopt;
int getopt(int argc, char* const argv[], const char* optstring);
int getopt_long(int argc, char* const argv[], const char* optstring, const struct option* longopts, int* longindex);

#ifdef __cplusplus
}
#endif

// ---------------------------------------------------------------- byte order
#ifdef __cplusplus
// C++ linkage: drogon declares both the same way.
#endif
#define htobe16(x) _byteswap_ushort(x)
#define be16toh(x) _byteswap_ushort(x)
#define htobe32(x) _byteswap_ulong(x)
#define be32toh(x) _byteswap_ulong(x)
#define htobe64(x) _byteswap_uint64(x)
#define be64toh(x) _byteswap_uint64(x)
#define htole16(x) (x)
#define le16toh(x) (x)
#define htole32(x) (x)
#define le32toh(x) (x)
#define htole64(x) (x)
#define le64toh(x) (x)

// By friendly name, as getifaddrs() gives it
#define if_nametoindex fpp_if_nametoindex
#define if_indextoname fpp_if_indextoname
#define bzero(p, n) memset((p), 0, (n))
#define bcopy(s, d, n) memmove((d), (s), (n))
#define alloca _alloca

// ---------------------------------------------------------------- the names FPP calls
// C++ gets overloads and not macros: "close", "send" and "bind" are also
// method names (std::ofstream::close), which a macro would rename.  The
// Winsock and CRT functions of the same names take a SOCKET (unsigned 64-bit)
// or are declared with other parameter types, so an int descriptor picks these.
#ifdef __cplusplus
inline int stat(const char* p, struct stat* st) { return fpp_stat(p, st); }
inline int lstat(const char* p, struct stat* st) { return fpp_lstat(p, st); }
inline int fstat(int fd, struct stat* st) { return fpp_fstat(fd, st); }
inline int close(int fd) { return fpp_close(fd); }
inline ssize_t read(int fd, void* b, size_t n) { return fpp_read(fd, b, n); }
inline ssize_t write(int fd, const void* b, size_t n) { return fpp_write(fd, b, n); }
template <typename... A>
inline int open(const char* p, int flags, A... mode) { return fpp_open(p, flags, (int)mode...); }
template <typename... A>
inline int fcntl(int fd, int cmd, A... a) { return fpp_fcntl(fd, cmd, (int)a...); }
inline int pipe(int fds[2]) { return fpp_pipe(fds); }
inline int ftruncate(int fd, long long n) { return fpp_ftruncate(fd, n); }
inline int fsync(int fd) { return fpp_fsync(fd); }
inline int fdatasync(int fd) { return fpp_fsync(fd); }
inline int flock(int fd, int op) { return fpp_flock(fd, op); }
inline int mkdir(const char* p, int mode) { return fpp_mkdir(p, mode); }
inline long long lseek(int fd, long long off, int whence) { return _lseeki64(fd, off, whence); }
inline int access(const char* p, int m) { return _access(p, m); }
inline int unlink(const char* p) { return _unlink(p); }
inline int rmdir(const char* p) { return _rmdir(p); }
inline int chdir(const char* p) { return _chdir(p); }
inline char* getcwd(char* b, size_t n) { return _getcwd(b, (int)n); }
inline int isatty(int fd) { return _isatty(fd); }
inline int dup(int fd) { return _dup(fd); }
inline int dup2(int a, int b) { return _dup2(a, b); }
inline int fileno(FILE* f) { return _fileno(f); }
inline FILE* fdopen(int fd, const char* m) { return _fdopen(fd, m); }
inline off_t lseek64(int fd, off_t o, int w) { return _lseeki64(fd, o, w); }
inline pid_t getpid() { return _getpid(); }
inline int chmod(const char* p, int m) { return _chmod(p, m & (_S_IREAD | _S_IWRITE)); }

inline int bind(int fd, const struct sockaddr* a, socklen_t l) { return fpp_bind(fd, a, l); }
inline int connect(int fd, const struct sockaddr* a, socklen_t l) { return fpp_connect(fd, a, l); }
inline int listen(int fd, int n) { return fpp_listen(fd, n); }
inline int shutdown(int fd, int how) { return fpp_shutdown(fd, how); }
inline int accept(int fd, struct sockaddr* a, socklen_t* l) { return fpp_accept(fd, a, l); }
inline int getsockname(int fd, struct sockaddr* a, socklen_t* l) { return fpp_getsockname(fd, a, l); }
inline int getpeername(int fd, struct sockaddr* a, socklen_t* l) { return fpp_getpeername(fd, a, l); }
// Templates, so an argument that matches Winsock's char* and int parameters
// exactly doesn't pull the call away from the descriptor versions.
template <typename V, typename L>
inline int setsockopt(int fd, int lv, int n, const V* v, L l) { return fpp_setsockopt(fd, lv, n, v, (socklen_t)l); }
template <typename V>
inline int getsockopt(int fd, int lv, int n, V* v, socklen_t* l) { return fpp_getsockopt(fd, lv, n, v, l); }
template <typename B, typename N>
inline ssize_t send(int fd, const B* b, N n, int f) { return fpp_send(fd, b, (size_t)n, f); }
template <typename B, typename N>
inline ssize_t recv(int fd, B* b, N n, int f) { return fpp_recv(fd, b, (size_t)n, f); }
template <typename B, typename N, typename L>
inline ssize_t sendto(int fd, const B* b, N n, int f, const struct sockaddr* a, L l) { return fpp_sendto(fd, b, (size_t)n, f, a, (socklen_t)l); }
template <typename B, typename N>
inline ssize_t recvfrom(int fd, B* b, N n, int f, struct sockaddr* a, socklen_t* l) { return fpp_recvfrom(fd, b, (size_t)n, f, a, l); }
inline ssize_t sendmsg(int fd, const struct msghdr* m, int f) { return fpp_sendmsg(fd, m, f); }
inline ssize_t recvmsg(int fd, struct msghdr* m, int f) { return fpp_recvmsg(fd, m, f); }
inline int sendmmsg(int fd, struct mmsghdr* m, unsigned int n, int f) { return fpp_sendmmsg(fd, m, n, f); }
inline int recvmmsg(int fd, struct mmsghdr* m, unsigned int n, int f, struct timespec* t) { return fpp_recvmmsg(fd, m, n, f, t); }
inline int poll(struct pollfd* f, nfds_t n, int t) { return fpp_poll(f, n, t); }
inline int socketpair(int d, int t, int p, int fds[2]) { return fpp_socketpair(d, t, p, fds); }
#endif

// ---------------------------------------------------------------- compiler
// GCC attributes that are only hints.  One that changes what the code does
// must not get here: use "#pragma pack" or alignas(), which every compiler has.
#define __attribute__(x)
#define __restrict__ __restrict
#define __builtin_expect(x, v) (x)
#define __PRETTY_FUNCTION__ __FUNCSIG__

#ifdef __cplusplus
#define __ATOMIC_RELAXED std::memory_order_relaxed
#define __ATOMIC_ACQUIRE std::memory_order_acquire
#define __ATOMIC_RELEASE std::memory_order_release
#define __ATOMIC_ACQ_REL std::memory_order_acq_rel
#define __ATOMIC_SEQ_CST std::memory_order_seq_cst
template<typename T>
inline std::remove_cv_t<T> __atomic_load_n(T* p, std::memory_order o) {
    return std::atomic_ref<std::remove_cv_t<T>>(*const_cast<std::remove_cv_t<T>*>(p)).load(o);
}
template<typename T>
inline void __atomic_store_n(T* p, std::type_identity_t<std::remove_cv_t<T>> v, std::memory_order o) {
    std::atomic_ref<std::remove_cv_t<T>>(*const_cast<std::remove_cv_t<T>*>(p)).store(v, o);
}
template<typename T>
inline std::remove_cv_t<T> __atomic_fetch_add(T* p, std::type_identity_t<std::remove_cv_t<T>> v, std::memory_order o) {
    return std::atomic_ref<std::remove_cv_t<T>>(*const_cast<std::remove_cv_t<T>*>(p)).fetch_add(v, o);
}
inline void __sync_synchronize() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}
#endif
