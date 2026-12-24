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

// See MacOSCrash.h.
//
// The crashed thread may hold any lock there is, malloc's included, and the
// other threads are stopped while their stacks are read.  So the reading is
// Mach calls into static memory only, memory is read through the kernel (which
// answers with an error where a load would fault), and the libraries come from
// the list dyld keeps for debuggers.  The addresses are in the file before
// anything is asked for a function's name, which does take locks.

#include "MacOSCrash.h"

#include <cxxabi.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <typeinfo>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace {

constexpr int MAX_FRAMES = 96;
constexpr int MAX_THREADS = 256;
constexpr int MAX_IMAGES = 2048;

#if defined(__arm64__)
typedef arm_thread_state64_t Registers;
constexpr thread_state_flavor_t FLAVOR = ARM_THREAD_STATE64;
constexpr mach_msg_type_number_t FLAVOR_COUNT = ARM_THREAD_STATE64_COUNT;
#else
typedef x86_thread_state64_t Registers;
constexpr thread_state_flavor_t FLAVOR = x86_THREAD_STATE64;
constexpr mach_msg_type_number_t FLAVOR_COUNT = x86_THREAD_STATE64_COUNT;
#endif

struct Image {
    uintptr_t base;
    uintptr_t end; // of its code
    unsigned char uuid[16];
    char path[256];
};
struct Thread {
    uint64_t id;
    char name[MAXTHREADNAMESIZE];
    uintptr_t caller; // the link register: the caller, if pc's function has made no call
    int count;
    uintptr_t frames[MAX_FRAMES];
};

// Static: what is left of the crashed thread's stack may be very little.
Image images[MAX_IMAGES];
int imageCount = 0;
Thread threads[MAX_THREADS];
int threadCount = 0;

bool readMemory(uintptr_t from, void* to, size_t size) {
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), from, size, (mach_vm_address_t)to, &got) == KERN_SUCCESS && got == size;
}
// Without a pointer's signature, which system code may put in the top bits.
uintptr_t plain(uintptr_t p) {
#if defined(__arm64__)
    return p & 0x00007fffffffffffULL;
#else
    return p;
#endif
}

uintptr_t pcOf(const Registers& r) {
#if defined(__arm64__)
    return plain((uintptr_t)arm_thread_state64_get_pc(r));
#else
    return r.__rip;
#endif
}
uintptr_t spOf(const Registers& r) {
#if defined(__arm64__)
    return plain((uintptr_t)arm_thread_state64_get_sp(r));
#else
    return r.__rsp;
#endif
}
uintptr_t fpOf(const Registers& r) {
#if defined(__arm64__)
    return plain((uintptr_t)arm_thread_state64_get_fp(r));
#else
    return r.__rbp;
#endif
}
// What the return address is while a function has no frame of its own yet.
uintptr_t callerOf(const Registers& r) {
#if defined(__arm64__)
    return plain((uintptr_t)arm_thread_state64_get_lr(r));
#else
    uintptr_t ret = 0;
    return readMemory(r.__rsp, &ret, sizeof(ret)) ? ret : 0;
#endif
}

void put(int fd, const char* s) {
    (void)!write(fd, s, strlen(s));
}
void putHex(int fd, uintptr_t v, int width = 1) {
    char buf[19];
    char* p = buf + sizeof(buf) - 1;
    *p = '\0';
    for (; v || width > 0; v >>= 4, width--) {
        *--p = "0123456789abcdef"[v & 0xf];
    }
    put(fd, p);
}
void putNumber(int fd, uint64_t v) {
    char buf[24];
    char* p = buf + sizeof(buf) - 1;
    *p = '\0';
    do {
        *--p = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    put(fd, p);
}

void loadImages() {
    imageCount = 0;
    task_dyld_info_data_t info;
    mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
    dyld_all_image_infos all;
    if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&info, &n) != KERN_SUCCESS ||
        !readMemory(info.all_image_info_addr, &all, sizeof(all)) || !all.infoArray) {
        return;
    }
    for (uint32_t i = 0; i <= all.infoArrayCount && imageCount < MAX_IMAGES; i++) {
        dyld_image_info one = {};
        if (i == all.infoArrayCount) {
            one.imageLoadAddress = all.dyldImageLoadAddress; // dyld itself isn't in the list
        } else if (!readMemory((uintptr_t)(all.infoArray + i), &one, sizeof(one))) {
            continue;
        }
        Image& m = images[imageCount];
        mach_header_64 h;
        m.base = (uintptr_t)one.imageLoadAddress;
        if (!m.base || !readMemory(m.base, &h, sizeof(h)) || h.magic != MH_MAGIC_64) {
            continue;
        }
        m.end = m.base;
        memset(m.uuid, 0, sizeof(m.uuid));
        uintptr_t at = m.base + sizeof(h);
        for (uint32_t c = 0; c < h.ncmds; c++) {
            load_command cmd;
            if (!readMemory(at, &cmd, sizeof(cmd)) || cmd.cmdsize < sizeof(cmd)) {
                break;
            }
            if (cmd.cmd == LC_SEGMENT_64) {
                segment_command_64 seg;
                if (readMemory(at, &seg, sizeof(seg)) && strncmp(seg.segname, SEG_TEXT, sizeof(seg.segname)) == 0) {
                    m.end = m.base + seg.vmsize;
                }
            } else if (cmd.cmd == LC_UUID) {
                uuid_command id;
                if (readMemory(at, &id, sizeof(id))) {
                    memcpy(m.uuid, id.uuid, sizeof(m.uuid));
                }
            }
            at += cmd.cmdsize;
        }
        size_t len = 0;
        const char* path = one.imageFilePath ? one.imageFilePath : "/usr/lib/dyld";
        while (len < sizeof(m.path) - 1 && readMemory((uintptr_t)path + len, m.path + len, 1) && m.path[len]) {
            len++;
        }
        m.path[len] = '\0';
        imageCount++;
    }
}

const Image* imageAt(uintptr_t pc) {
    for (int i = 0; i < imageCount; i++) {
        if (pc >= images[i].base && pc < images[i].end) {
            return &images[i];
        }
    }
    return nullptr;
}
const char* fileName(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
void putWhere(int fd, uintptr_t pc) {
    if (const Image* m = imageAt(pc)) {
        put(fd, fileName(m->path));
        put(fd, "+0x");
        putHex(fd, pc - m->base);
    } else {
        put(fd, "unknown");
    }
}

void readStack(Thread& t, const Registers& r) {
    t.count = 0;
    t.frames[t.count++] = pcOf(r);
    t.caller = callerOf(r);
    uintptr_t fp = fpOf(r);
    while (t.count < MAX_FRAMES && fp && !(fp & 7)) {
        uintptr_t frame[2]; // the caller's frame pointer, the return address
        if (!readMemory(fp, frame, sizeof(frame)) || !plain(frame[1])) {
            break;
        }
        t.frames[t.count++] = plain(frame[1]);
        uintptr_t next = plain(frame[0]);
        if (next <= fp) { // the stack grows down, so callers are above
            break;
        }
        fp = next;
    }
}

const Registers* registersOf(void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    return uc && uc->uc_mcontext ? &uc->uc_mcontext->__ss : nullptr;
}

__attribute__((noinline)) void readAllStacks(void* ctx) {
    threadCount = 0;
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &list, &n) != KERN_SUCCESS) {
        n = 0;
    }
    mach_port_t self = mach_thread_self();
    auto describe = [](Thread& t, thread_act_t port) {
        thread_identifier_info_data_t id;
        mach_msg_type_number_t c = THREAD_IDENTIFIER_INFO_COUNT;
        t.id = thread_info(port, THREAD_IDENTIFIER_INFO, (thread_info_t)&id, &c) == KERN_SUCCESS ? id.thread_id : 0;
        thread_extended_info_data_t more;
        c = THREAD_EXTENDED_INFO_COUNT;
        t.name[0] = '\0';
        if (thread_info(port, THREAD_EXTENDED_INFO, (thread_info_t)&more, &c) == KERN_SUCCESS) {
            strlcpy(t.name, more.pth_name, sizeof(t.name));
        }
    };

    Thread& mine = threads[threadCount++];
    describe(mine, self);
    if (const Registers* r = registersOf(ctx)) {
        readStack(mine, *r);
    } else {
        Registers here = {};
#if defined(__arm64__)
        arm_thread_state64_set_fp(here, __builtin_frame_address(0));
#else
        here.__rbp = (uint64_t)__builtin_frame_address(0);
#endif
        readStack(mine, here);
        // There was no pc to start from: only the callers are worth having.
        mine.caller = 0;
        mine.count--;
        memmove(mine.frames, mine.frames + 1, mine.count * sizeof(mine.frames[0]));
    }
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        // One at a time: a thread waiting for one that is stopped would only
        // wait a little longer.
        if (list[i] != self && threadCount < MAX_THREADS && thread_suspend(list[i]) == KERN_SUCCESS) {
            Registers r;
            mach_msg_type_number_t c = FLAVOR_COUNT;
            if (thread_get_state(list[i], FLAVOR, (thread_state_t)&r, &c) == KERN_SUCCESS) {
                readStack(threads[threadCount], r);
                describe(threads[threadCount], list[i]);
                threadCount++;
            }
            thread_resume(list[i]);
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    if (list) {
        vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof(list[0]));
    }
    mach_port_deallocate(mach_task_self(), self);
}

// The start of the function an address is in, or null.  Takes dyld's locks.
const void* functionAt(uintptr_t pc) {
    Dl_info d;
    return pc && dladdr((void*)pc, &d) && d.dli_sname ? d.dli_saddr : nullptr;
}

void putFrame(int fd, int n, uintptr_t pc, bool call, bool named) {
    put(fd, "#");
    putNumber(fd, n);
    put(fd, n < 10 ? "  0x" : " 0x");
    putHex(fd, pc, 16);
    put(fd, " in ");
    Dl_info d;
    // A return address is the next function's when the call was the last
    // thing in its own.
    if (named && pc && dladdr((void*)(call ? pc - 1 : pc), &d) && d.dli_sname) {
        int status = 0;
        char* full = abi::__cxa_demangle(d.dli_sname, nullptr, nullptr, &status);
        put(fd, full ? full : d.dli_sname);
        put(fd, " ()");
        free(full);
    } else {
        put(fd, "?? ()");
    }
    put(fd, " from ");
    putWhere(fd, pc);
    put(fd, "\n");
}

void putStacks(int fd, bool named) {
    for (int i = 0; i < threadCount; i++) {
        const Thread& t = threads[i];
        put(fd, i ? "\nThread " : "Thread ");
        putNumber(fd, i + 1);
        put(fd, " (Thread 0x");
        putHex(fd, t.id);
        put(fd, " (LWP ");
        putNumber(fd, t.id);
        put(fd, ") \"");
        put(fd, t.name);
        put(fd, "\"):\n");
        int n = 0;
        for (int f = 0; f < t.count; f++) {
            // Frame 0 of a jump to a bad address has no code there to be in.
            putFrame(fd, n++, t.frames[f], f > 0, named);
            // The caller of a function that has not set up its frame is only
            // in the link register.  Once it has made a call of its own, what
            // is in there is an address inside itself.
            if (f == 0 && t.caller && imageAt(t.caller) && (t.count < 2 || t.caller != t.frames[1])) {
                const void* in = named ? functionAt(t.frames[0]) : nullptr;
#if defined(__arm64__)
                bool leaf = in != functionAt(t.caller - 1);
#else
                bool leaf = !in; // the top of the stack is a caller only after a bad jump
#endif
                if (named && leaf) {
                    putFrame(fd, n++, t.caller, true, true);
                }
            }
        }
    }
}
}

bool MacOSWriteStacks(const char* path, void* ctx) {
    loadImages();
    readAllStacks(ctx);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return false;
    }
    putStacks(fd, false);
    // Then the same with names, in place of it once it is complete.
    char named[1024];
    strlcpy(named, path, sizeof(named));
    strlcat(named, ".named", sizeof(named));
    unlink(named);
    int nfd = open(named, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR);
    if (nfd >= 0) {
        // The type of the exception nobody caught.  Not its what(), which can
        // hold anything.
        if (std::type_info* type = abi::__cxa_current_exception_type()) {
            int status = 0;
            char* full = abi::__cxa_demangle(type->name(), nullptr, nullptr, &status);
            put(nfd, "C++ exception: ");
            put(nfd, full ? full : type->name());
            put(nfd, "\n\n");
            free(full);
        }
        putStacks(nfd, true);
        close(nfd);
        rename(named, path);
    }
    close(fd);
    return threadCount > 0;
}

void MacOSWriteCrashContext(int fd, void* ctx) {
    loadImages();
    if (const Registers* r = registersOf(ctx)) {
        auto reg = [fd](const char* name, uintptr_t v) {
            put(fd, name);
            put(fd, "=0x");
            putHex(fd, v);
            put(fd, " ");
        };
        put(fd, "\n=== registers at fault ===\n");
#if defined(__arm64__)
        reg("pc", pcOf(*r));
        reg("sp", spOf(*r));
        reg("lr", callerOf(*r));
        reg("fp", fpOf(*r));
        put(fd, "\n");
        for (int i = 0; i < 8; i++) {
            char name[3] = { 'x', (char)('0' + i), '\0' };
            reg(name, r->__x[i]);
        }
#else
        reg("rip", r->__rip);
        reg("rsp", r->__rsp);
        reg("rbp", r->__rbp);
        put(fd, "\n");
        reg("rdi", r->__rdi);
        reg("rsi", r->__rsi);
        reg("rdx", r->__rdx);
        reg("rcx", r->__rcx);
#endif
        put(fd, "\n");
        const ucontext_t* uc = (const ucontext_t*)ctx;
#if defined(__arm64__)
        reg("far", uc->uc_mcontext->__es.__far);
        reg("esr", uc->uc_mcontext->__es.__esr);
#else
        reg("cr2", uc->uc_mcontext->__es.__faultvaddr);
        reg("err", uc->uc_mcontext->__es.__err);
#endif
        put(fd, "\n");

        // In two halves, so that a pc at the start of a mapping still gets
        // the bytes from there on.
        put(fd, "\n=== code at pc (memory order, pc-16 to pc+16) ===\n");
        for (uintptr_t at : { pcOf(*r) - 16, pcOf(*r) }) {
            unsigned char code[16];
            put(fd, "0x");
            putHex(fd, at);
            put(fd, ":");
            if (readMemory(at, code, sizeof(code))) {
                for (unsigned char b : code) {
                    put(fd, " ");
                    putHex(fd, b, 2);
                }
                put(fd, "\n");
            } else {
                put(fd, " unreadable\n");
            }
        }

        // Only the words that point into code, so none of the data between.
        put(fd, "\n=== code addresses on stack (sp+offset: value module+offset) ===\n");
        int hits = 0;
        for (uintptr_t off = 0; off < 8192 && hits < 128; off += sizeof(uintptr_t)) {
            uintptr_t v = 0;
            if (!readMemory(spOf(*r) + off, &v, sizeof(v))) {
                break;
            }
            v = plain(v);
            if (imageAt(v)) {
                put(fd, "sp+0x");
                putHex(fd, off);
                put(fd, ": 0x");
                putHex(fd, v);
                put(fd, " ");
                putWhere(fd, v);
                put(fd, "\n");
                hits++;
            }
        }
        if (!hits) {
            put(fd, "(none)\n");
        }
    }

    // The UUID says which build's symbols go with a file.  Its name alone: the
    // path of what is installed in a home folder has the user's name in it.
    put(fd, "\n=== module map (address range, file, uuid) ===\n");
    for (int i = 0; i < imageCount; i++) {
        const Image& m = images[i];
        putHex(fd, m.base, 12);
        put(fd, "-");
        putHex(fd, m.end, 12);
        put(fd, " ");
        put(fd, fileName(m.path));
        put(fd, " ");
        for (int b = 0; b < 16; b++) {
            if (b == 4 || b == 6 || b == 8 || b == 10) {
                put(fd, "-");
            }
            char hex[3] = { "0123456789ABCDEF"[m.uuid[b] >> 4], "0123456789ABCDEF"[m.uuid[b] & 0xf], '\0' };
            put(fd, hex);
        }
        put(fd, "\n");
    }
}
