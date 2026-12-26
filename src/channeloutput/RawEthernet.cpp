/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */


#include "fpp-pch.h"

#ifndef __linux__

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "../common.h"
#include "../log.h"

#include "RawEthernet.h"

#ifdef PLATFORM_OSX
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/bpf.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#elif defined(PLATFORM_WINDOWS)
#include <winsock2.h>
#include <windows.h>
// The headers' own version takes other names than FPP uses for a port
#undef if_nametoindex
#undef if_indextoname
#include <iphlpapi.h>
#include <netioapi.h>
#endif

bool RawEthernet::Queue(const struct mmsghdr* msgs, int count) {
    if (int err = m_error.exchange(0)) {
        errno = err;
        return false;
    }
    {
        std::unique_lock<std::mutex> lock(m_lock);
        const size_t before = m_data.size();
        for (int m = 0; m < count; m++) {
            const uint32_t at = m_data.size();
            for (size_t i = 0; i < (size_t)msgs[m].msg_hdr.msg_iovlen; i++) {
                const struct iovec& v = msgs[m].msg_hdr.msg_iov[i];
                m_data.insert(m_data.end(), (const uint8_t*)v.iov_base, (const uint8_t*)v.iov_base + v.iov_len);
            }
            m_frames.push_back({ at, (uint32_t)m_data.size() - at });
        }
        m_waiting += m_data.size() - before;
    }
    m_wake.notify_one();
    return true;
}

void RawEthernet::Start() {
    m_thread = std::thread(&RawEthernet::Run, this);
}

void RawEthernet::Stop() {
    if (!m_thread.joinable()) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(m_lock);
        m_stop = true;
    }
    m_wake.notify_one();
    m_thread.join();
}

void RawEthernet::Run() {
    SetThreadName("FPP-RawEth");
    std::vector<uint8_t> data;
    std::vector<Frame> frames;
    std::unique_lock<std::mutex> lock(m_lock);
    while (true) {
        m_wake.wait(lock, [this] { return m_stop || !m_frames.empty(); });
        if (m_stop) {
            return;
        }
        data.swap(m_data);
        frames.swap(m_frames);
        lock.unlock();
        if (int err = Send(data.data(), frames)) {
            m_error = err;
        }
        m_waiting -= data.size();
        data.clear();
        frames.clear();
        lock.lock();
    }
}

#ifdef PLATFORM_OSX

class BpfEthernet : public RawEthernet {
public:
    ~BpfEthernet() override {
        Stop();
        if (m_fd >= 0) {
            close(m_fd);
        }
    }

    bool Prepare(const std::string& ifName, std::string* error) {
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        if (ifName.size() >= sizeof(ifr.ifr_name)) {
            *error = "there is no such network port";
            return false;
        }
        strcpy(ifr.ifr_name, ifName.c_str());

        // Each is for one program at a time; macOS adds one when the last of
        // them is opened.
        int err = ENOENT;
        for (int i = 0; m_fd < 0 && i < 4096; i++) {
            m_fd = open(("/dev/bpf" + std::to_string(i)).c_str(), O_RDWR | O_CLOEXEC);
            if (m_fd < 0) {
                err = errno;
                if (err != EBUSY) {
                    break;
                }
            }
        }
        if (m_fd < 0) {
            *error = err == EACCES || err == EPERM
                         ? "macOS doesn't let FPP use it for LED panels yet. Allow it in the FPP app's Settings, then restart fppd"
                         : std::string("/dev/bpf: ") + FPPstrerror(err);
            return false;
        }
        if (ioctl(m_fd, BIOCSETIF, &ifr) < 0) {
            *error = errno == ENXIO ? "there is no such network port" : FPPstrerror(errno);
            return false;
        }
        u_int type = 0;
        if (ioctl(m_fd, BIOCGDLT, &type) < 0 || type != DLT_EN10MB) {
            *error = "it isn't an Ethernet port";
            return false;
        }
        // The frames bring their own source address, and only what others send
        // is of interest, as soon as it comes.
        u_int on = 1, off = 0;
        ioctl(m_fd, BIOCSHDRCMPLT, &on);
        ioctl(m_fd, BIOCSSEESENT, &off);
        ioctl(m_fd, BIOCIMMEDIATE, &on);
        fcntl(m_fd, F_SETFL, fcntl(m_fd, F_GETFL) | O_NONBLOCK);
        u_int size = 0;
        ioctl(m_fd, BIOCGBLEN, &size);
        m_in.resize(size ? size : 4096);
        Start();
        return true;
    }

    int Receive(uint8_t* buf, int size, int timeoutMs) override {
        // One read brings every frame waiting, each behind a header.
        if (m_inAt >= m_inEnd) {
            struct pollfd p = { m_fd, POLLIN, 0 };
            if (poll(&p, 1, timeoutMs) <= 0) {
                return 0;
            }
            m_inAt = 0;
            m_inEnd = std::max<ssize_t>(read(m_fd, m_in.data(), m_in.size()), 0);
        }
        struct bpf_hdr h;
        if (m_inAt + sizeof(h) > m_inEnd) {
            m_inAt = m_inEnd;
            return 0;
        }
        memcpy(&h, &m_in[m_inAt], sizeof(h));
        const size_t at = m_inAt + h.bh_hdrlen;
        if (at + h.bh_caplen > m_inEnd) {
            m_inAt = m_inEnd;
            return 0;
        }
        m_inAt += BPF_WORDALIGN(h.bh_hdrlen + h.bh_caplen);
        const int n = std::min<int>(size, h.bh_caplen);
        memcpy(buf, &m_in[at], n);
        return n;
    }

protected:
    int Send(const uint8_t* data, const std::vector<Frame>& frames) override {
        for (const Frame& f : frames) {
            // A full queue empties at the speed of the wire: a frame of 1500
            // bytes takes 12 us at 1 Gbit.  Not after 20 ms, and it is stuck.
            for (int tries = 0; write(m_fd, data + f.offset, f.length) != (ssize_t)f.length; tries++) {
                const int err = errno;
                if ((err != ENOBUFS && err != EAGAIN && err != EINTR) || tries >= 200) {
                    return err ? err : EIO;
                }
                usleep(100);
            }
        }
        return 0;
    }

private:
    int m_fd = -1;
    std::vector<uint8_t> m_in;
    size_t m_inAt = 0;
    size_t m_inEnd = 0;
};

std::unique_ptr<RawEthernet> RawEthernet::Open(const std::string& ifName, std::string* error) {
    auto e = std::make_unique<BpfEthernet>();
    if (!e->Prepare(ifName, error)) {
        return nullptr;
    }
    return e;
}

// What the driver says of its link.
static bool Media(const std::string& ifName, struct ifmediareq* m) {
    memset(m, 0, sizeof(*m));
    if (ifName.size() >= sizeof(m->ifm_name)) {
        return false;
    }
    strcpy(m->ifm_name, ifName.c_str());
    int s = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return false;
    }
    const bool ok = ioctl(s, SIOCGIFMEDIA, m) == 0;
    close(s);
    return ok;
}

bool RawEthernet::HasLink(const std::string& ifName) {
    struct ifmediareq m;
    return Media(ifName, &m) && (m.ifm_status & IFM_AVALID) && (m.ifm_status & IFM_ACTIVE);
}

int RawEthernet::LinkSpeed(const std::string& ifName) {
    int mbps = 0;
    struct ifaddrs* all = nullptr;
    if (getifaddrs(&all) != 0) {
        return 0;
    }
    for (struct ifaddrs* a = all; a; a = a->ifa_next) {
        if (a->ifa_addr && a->ifa_addr->sa_family == AF_LINK && a->ifa_data && ifName == a->ifa_name) {
            mbps = ((const struct if_data*)a->ifa_data)->ifi_baudrate / 1000000;
        }
    }
    freeifaddrs(all);
    return mbps;
}

#elif defined(PLATFORM_WINDOWS)

// Npcap is installed by the user: its licence doesn't let FPP bring it along.
// These are the parts of its interface used here.
struct pcap_t;
struct pcap_send_queue;
struct pcap_pkthdr {
    struct {
        long tv_sec;
        long tv_usec;
    } ts;
    unsigned int caplen;
    unsigned int len;
};
static_assert(sizeof(pcap_pkthdr) == 16);

struct Npcap {
    pcap_t* (*open_live)(const char* device, int snaplen, int promisc, int toMs, char* err);
    void (*close)(pcap_t*);
    int (*sendpacket)(pcap_t*, const unsigned char*, int);
    int (*next_ex)(pcap_t*, pcap_pkthdr**, const unsigned char**);
    int (*datalink)(pcap_t*);
    pcap_send_queue* (*sendqueue_alloc)(unsigned int);
    void (*sendqueue_destroy)(pcap_send_queue*);
    int (*sendqueue_queue)(pcap_send_queue*, const pcap_pkthdr*, const unsigned char*);
    unsigned int (*sendqueue_transmit)(pcap_t*, pcap_send_queue*, int);
    bool loaded = false;

    // Looked for again until it is found: it may be installed while fppd runs.
    static const Npcap* Get() {
        static std::mutex lock;
        static Npcap n;
        std::unique_lock<std::mutex> l(lock);
        if (!n.loaded) {
            n.loaded = n.Load();
        }
        return n.loaded ? &n : nullptr;
    }

private:
    bool Load() {
        // By its full path, and what it needs from beside it: never from the
        // current folder or the PATH.
        wchar_t dir[MAX_PATH];
        const UINT len = GetSystemDirectoryW(dir, MAX_PATH);
        if (!len || len >= MAX_PATH) {
            return false;
        }
        const std::wstring path = std::wstring(dir, len) + L"\\Npcap\\wpcap.dll";
        HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
            return false;
        }
        auto get = [dll](auto& fn, const char* name) {
            fn = (std::remove_reference_t<decltype(fn)>)(void*)GetProcAddress(dll, name);
            return fn != nullptr;
        };
        if (get(open_live, "pcap_open_live") && get(close, "pcap_close") && get(sendpacket, "pcap_sendpacket") &&
            get(next_ex, "pcap_next_ex") && get(datalink, "pcap_datalink") &&
            get(sendqueue_alloc, "pcap_sendqueue_alloc") && get(sendqueue_destroy, "pcap_sendqueue_destroy") &&
            get(sendqueue_queue, "pcap_sendqueue_queue") && get(sendqueue_transmit, "pcap_sendqueue_transmit")) {
            return true;
        }
        FreeLibrary(dll);
        return false;
    }
};

static bool Row(const std::string& ifName, MIB_IF_ROW2* row) {
    memset(row, 0, sizeof(*row));
    row->InterfaceIndex = fpp_if_nametoindex(ifName.c_str());
    return row->InterfaceIndex && GetIfEntry2(row) == NO_ERROR;
}

class NpcapEthernet : public RawEthernet {
public:
    ~NpcapEthernet() override {
        Stop();
        if (m_pcap) {
            m_api->close(m_pcap);
        }
    }

    bool Prepare(const std::string& ifName, std::string* error) {
        m_api = Npcap::Get();
        if (!m_api) {
            *error = "Npcap isn't installed. The LED Panels page says how to get it";
            return false;
        }
        MIB_IF_ROW2 row;
        if (!Row(ifName, &row)) {
            *error = "there is no such network port";
            return false;
        }
        const GUID& g = row.InterfaceGuid;
        char device[80];
        snprintf(device, sizeof(device), "\\Device\\NPF_{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                 g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        char err[256] = { 0 };
        // Reads wait up to 10 ms at a time.
        m_pcap = m_api->open_live(device, 2048, 1, 10, err);
        if (!m_pcap) {
            *error = std::string("Npcap can't open it (") + err + "). If Npcap was installed for administrators only, install it again without that option";
            return false;
        }
        if (m_api->datalink(m_pcap) != 1) { // DLT_EN10MB
            *error = "it isn't an Ethernet port";
            return false;
        }
        Start();
        return true;
    }

    int Receive(uint8_t* buf, int size, int timeoutMs) override {
        const ULONGLONG until = GetTickCount64() + timeoutMs;
        do {
            pcap_pkthdr* h = nullptr;
            const unsigned char* data = nullptr;
            const int r = m_api->next_ex(m_pcap, &h, &data);
            if (r < 0) {
                return 0;
            }
            if (r > 0) {
                const int n = std::min<int>(size, h->caplen);
                memcpy(buf, data, n);
                return n;
            }
        } while (GetTickCount64() < until);
        return 0;
    }

protected:
    int Send(const uint8_t* data, const std::vector<Frame>& frames) override {
        // All in one call to the driver.
        size_t bytes = 0;
        for (const Frame& f : frames) {
            bytes += sizeof(pcap_pkthdr) + f.length;
        }
        pcap_send_queue* q = m_api->sendqueue_alloc(bytes);
        if (!q) {
            return ENOMEM;
        }
        int err = 0;
        for (const Frame& f : frames) {
            pcap_pkthdr h = {};
            h.caplen = h.len = f.length;
            if (m_api->sendqueue_queue(q, &h, data + f.offset) != 0) {
                err = EIO;
            }
        }
        if (!err && m_api->sendqueue_transmit(m_pcap, q, 0) < bytes) {
            err = EIO;
        }
        m_api->sendqueue_destroy(q);
        return err;
    }

private:
    const Npcap* m_api = nullptr;
    pcap_t* m_pcap = nullptr;
};

std::unique_ptr<RawEthernet> RawEthernet::Open(const std::string& ifName, std::string* error) {
    auto e = std::make_unique<NpcapEthernet>();
    if (!e->Prepare(ifName, error)) {
        return nullptr;
    }
    return e;
}

bool RawEthernet::HasLink(const std::string& ifName) {
    MIB_IF_ROW2 row;
    return Row(ifName, &row) && row.MediaConnectState == MediaConnectStateConnected && row.OperStatus == IfOperStatusUp;
}

int RawEthernet::LinkSpeed(const std::string& ifName) {
    MIB_IF_ROW2 row;
    // Without link it is all ones, or 0.
    return Row(ifName, &row) && row.TransmitLinkSpeed != ~0ULL ? (int)(row.TransmitLinkSpeed / 1000000) : 0;
}

#endif
#endif
