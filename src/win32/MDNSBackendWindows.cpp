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

// The Windows half of MDNSManager, on the mDNS in Windows' own DNS client
// service (Windows 10 1809 and later).  MDNSBackend.h says how one backend
// gets chosen.
//
// Every answer arrives on a thread of Windows' own, and may still arrive after
// the request was cancelled.  So nothing here is passed by pointer: a request's
// context is a number, looked up under `lock`, and what was found goes through
// a queue to the main loop, which is where MDNSManager's callers expect to be.

#include "fpp-pch.h"

// fpp_posix.h has its own of these two, and iphlpapi.h declares Windows'.
#undef if_nametoindex
#undef if_indextoname
#include <iphlpapi.h>
#include <windns.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>

#include "../EPollManager.h"
#include "../MDNSBackend.h"
#include "../MDNSManager.h"
#include "../Warnings.h"
#include "../log.h"
#include "../settings.h"

// A test build can use names of its own, to stay out of real discovery.
#ifndef FPPD_SERVICE
#define FPPD_SERVICE "_fppd._udp"
#endif
#ifndef WLED_SERVICE
#define WLED_SERVICE "_wled._tcp"
#endif
static constexpr uint16_t FPPD_PORT = 32320;

namespace {
using Clock = std::chrono::steady_clock;

struct Resolve {
    std::wstring name;
    bool isWled = false;
    bool busy = false;
    Clock::time_point last;
    DNS_SERVICE_CANCEL cancel = {};
};
struct Browser {
    const char* type = nullptr;
    std::wstring query;
    bool isWled = false;
    bool started = false;
    DNS_SERVICE_CANCEL cancel = {};
};
struct Service {
    PDNS_SERVICE_INSTANCE instance = nullptr;
    DNS_SERVICE_REGISTER_REQUEST request = {};
    DNS_SERVICE_CANCEL cancel = {};
    bool pending = false; // a register or deregister is under way
    bool registered = false;
};
struct Found {
    std::string ip;
    bool isWled;
    int port;
};

std::mutex lock;
std::condition_variable serviceDone;
bool running = false;
int wake[2] = { -1, -1 };
std::deque<Found> found;
// Entries stay until the process ends: Windows may still hold their cancel
// structures.  There is one per service name, up to MAX_NAMES.
std::map<size_t, Resolve> resolves;
std::map<std::wstring, size_t> resolveByName;
constexpr size_t MAX_NAMES = 4096;
Browser browsers[2];
Service services[2];

std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
std::string narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

void WINAPI resolved(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
    std::unique_lock<std::mutex> lk(lock);
    auto it = resolves.find((size_t)context);
    if (it != resolves.end()) {
        it->second.busy = false;
        if (running && status == ERROR_SUCCESS && instance && instance->ip4Address) {
            char ip[INET_ADDRSTRLEN] = { 0 };
            in_addr a;
            a.s_addr = *instance->ip4Address;
            if (inet_ntop(AF_INET, &a, ip, sizeof(ip))) {
                found.push_back({ ip, it->second.isWled, it->second.isWled ? instance->wPort : 0 });
                send(wake[1], "r", 1, 0);
            }
        }
    }
    lk.unlock();
    if (instance) {
        DnsServiceFreeInstance(instance);
    }
}

// Called with `lock` held.
void resolve(const wchar_t* name, bool isWled) {
    auto known = resolveByName.find(name);
    size_t id;
    if (known != resolveByName.end()) {
        id = known->second;
        // The browser repeats itself.  A name is still looked up again now and
        // then, since the device may have another address by now.
        if (resolves[id].busy || Clock::now() - resolves[id].last < std::chrono::minutes(1)) {
            return;
        }
    } else {
        if (resolves.size() >= MAX_NAMES) {
            return;
        }
        id = resolves.size() + 1;
        resolveByName[name] = id;
        resolves[id].name = name;
        resolves[id].isWled = isWled;
    }
    Resolve& r = resolves[id];
    r.busy = true;
    r.last = Clock::now();
    DNS_SERVICE_RESOLVE_REQUEST req = {};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = r.name.data();
    req.pResolveCompletionCallback = resolved;
    req.pQueryContext = (PVOID)id;
    if (DnsServiceResolve(&req, &r.cancel) != DNS_REQUEST_PENDING) {
        r.busy = false;
    }
}

void WINAPI browsed(DWORD status, PVOID context, PDNS_RECORD records) {
    if (status == ERROR_SUCCESS) {
        std::unique_lock<std::mutex> lk(lock);
        if (running) {
            for (PDNS_RECORD r = records; r; r = r->pNext) {
                // A lifetime of 0 is a goodbye.  MultiSync ages hosts out itself.
                if (r->wType == DNS_TYPE_PTR && r->dwTtl > 0 && r->Data.PTR.pNameHost) {
                    resolve((const wchar_t*)r->Data.PTR.pNameHost, browsers[(size_t)context].isWled);
                }
            }
        }
    }
    if (records) {
        DnsRecordListFree(records, DnsFreeRecordList);
    }
}

void WINAPI serviceChanged(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance) {
    Service& s = services[(size_t)context];
    {
        std::unique_lock<std::mutex> lk(lock);
        s.pending = false;
        if (running) {
            s.registered = status == ERROR_SUCCESS;
        }
        serviceDone.notify_all();
    }
    if (status != ERROR_SUCCESS && status != ERROR_CANCELLED) {
        LogWarn(VB_SYNC, "MDNS registration failed (%d)\n", (int)status);
    } else if (instance && instance->pszInstanceName) {
        LogDebug(VB_SYNC, "MDNS registration of %s done\n", narrow(instance->pszInstanceName).c_str());
    }
    if (instance) {
        DnsServiceFreeInstance(instance);
    }
}

void registerService(size_t which, const std::string& name, const char* type, int port, const std::string* mac) {
    wchar_t host[256];
    DWORD size = 256;
    if (!GetComputerNameExW(ComputerNameDnsHostname, host, &size)) {
        LogWarn(VB_SYNC, "MDNS could not register %s: no computer name\n", type);
        return;
    }
    std::wstring instance = wide(name) + L"." + wide(type) + L".local";
    std::wstring target = std::wstring(host) + L".local";
    std::wstring value = mac ? wide(*mac) : L"";
    PCWSTR keys[] = { L"mac" };
    PCWSTR values[] = { value.c_str() };
    Service& s = services[which];
    std::unique_lock<std::mutex> lk(lock);
    s = Service();
    s.instance = DnsServiceConstructInstance(instance.c_str(), target.c_str(), nullptr, nullptr, (WORD)port, 0, 0,
                                             mac ? 1 : 0, mac ? keys : nullptr, mac ? values : nullptr);
    if (!s.instance) {
        LogWarn(VB_SYNC, "MDNS could not register %s\n", type);
        return;
    }
    s.request.Version = DNS_QUERY_REQUEST_VERSION1;
    s.request.pServiceInstance = s.instance;
    s.request.pRegisterCompletionCallback = serviceChanged;
    s.request.pQueryContext = (PVOID)which;
    s.pending = true;
    DWORD r = DnsServiceRegister(&s.request, &s.cancel);
    if (r != DNS_REQUEST_PENDING) {
        s.pending = false;
        LogWarn(VB_SYNC, "MDNS could not register %s (%d)\n", type, (int)r);
    }
}
}

// The adapter with the way out, else the first one that has an address.
std::string MDNSPrimaryMacAddress() {
    std::string mac;
    ULONG size = 32 * 1024;
    std::string buf;
    ULONG r;
    do {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                                 (IP_ADAPTER_ADDRESSES*)buf.data(), &size);
    } while (r == ERROR_BUFFER_OVERFLOW);
    if (r != NO_ERROR) {
        return mac;
    }
    for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->PhysicalAddressLength != 6 || !a->FirstUnicastAddress ||
            (!a->FirstGatewayAddress && !mac.empty())) {
            continue;
        }
        char m[13];
        for (int i = 0; i < 6; i++) {
            snprintf(m + i * 2, 3, "%02x", a->PhysicalAddress[i]);
        }
        mac = m;
        if (a->FirstGatewayAddress) {
            break;
        }
    }
    return mac;
}

void MDNSManager::StartBackend() {
    if (wake[0] < 0) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, wake) != 0) {
            LogWarn(VB_SYNC, "MDNS disabled: %s\n", strerror(errno));
            return;
        }
        fcntl(wake[0], F_SETFL, O_NONBLOCK);
        fcntl(wake[1], F_SETFL, O_NONBLOCK);
    }
    std::function<bool(int)> f = [this](int fd) {
        char buf[64];
        while (recv(fd, buf, sizeof(buf), 0) > 0) {
        }
        std::deque<Found> hosts;
        {
            std::unique_lock<std::mutex> lk(lock);
            hosts.swap(found);
        }
        for (auto& h : hosts) {
            if (MDNSIsOwnAddress(h.ip)) {
                LogDebug(VB_SYNC, "MDNS ignoring our own advertisement at %s\n", h.ip.c_str());
            } else {
                HandleResolveIP(h.ip, h.isWled, h.port);
            }
        }
        return false;
    };
    EPollManager::INSTANCE.addFileDescriptor(wake[0], f);
    {
        std::unique_lock<std::mutex> lk(lock);
        running = true;
    }
    m_running = true;

    // _wled._tcp is on the HTTP port, so that WLED apps find this one too.
    // They go by the mac= record.
    std::string mac = MDNSPrimaryMacAddress();
    registerService(0, m_serviceName, FPPD_SERVICE, FPPD_PORT, nullptr);
    registerService(1, m_serviceName, WLED_SERVICE, getHTTPPort(), &mac);

    const char* types[] = { FPPD_SERVICE, WLED_SERVICE };
    for (size_t i = 0; i < 2; i++) {
        Browser& b = browsers[i];
        DWORD r;
        {
            std::unique_lock<std::mutex> lk(lock);
            b.type = types[i];
            b.isWled = i == 1;
            b.query = wide(types[i]) + L".local";
            DNS_SERVICE_BROWSE_REQUEST req = {};
            req.Version = DNS_QUERY_REQUEST_VERSION1;
            req.QueryName = b.query.c_str();
            req.pBrowseCallback = browsed;
            req.pQueryContext = (PVOID)i;
            b.cancel = {};
            r = DnsServiceBrowse(&req, &b.cancel);
            b.started = r == DNS_REQUEST_PENDING;
        }
        std::string warning = std::string("Network discovery: could not browse for ") + b.type;
        if (b.started) {
            WarningHolder::RemoveWarning(43, warning);
        } else {
            LogWarn(VB_SYNC, "MDNS could not browse for %s (%d)\n", b.type, (int)r);
            WarningHolder::AddWarning(43, warning);
        }
    }
}

void MDNSManager::StopBackend() {
    if (!m_running) {
        return;
    }
    m_running = false;
    bool cancel[2] = { false, false };
    bool withdraw[2] = { false, false };
    bool browsing[2] = { false, false };
    std::vector<size_t> open;
    {
        std::unique_lock<std::mutex> lk(lock);
        running = false;
        found.clear();
        for (int i = 0; i < 2; i++) {
            browsing[i] = browsers[i].started;
            browsers[i].started = false;
            cancel[i] = services[i].pending;
            withdraw[i] = services[i].registered;
            if (withdraw[i]) {
                services[i].pending = true;
            }
        }
        for (auto& r : resolves) {
            if (r.second.busy) {
                open.push_back(r.first);
            }
        }
    }
    // Without the lock: a cancelled request may be answered from in here.
    for (int i = 0; i < 2; i++) {
        if (browsing[i]) {
            DnsServiceBrowseCancel(&browsers[i].cancel);
        }
    }
    for (size_t id : open) {
        DnsServiceResolveCancel(&resolves[id].cancel);
    }
    for (int i = 0; i < 2; i++) {
        if (cancel[i]) {
            DnsServiceRegisterCancel(&services[i].cancel);
        } else if (withdraw[i] && DnsServiceDeRegister(&services[i].request, nullptr) != DNS_REQUEST_PENDING) {
            std::unique_lock<std::mutex> lk(lock);
            services[i].pending = false;
        }
    }
    // The withdrawal is what sends the goodbye, so that others drop us now
    // rather than when the record runs out.
    std::unique_lock<std::mutex> lk(lock);
    serviceDone.wait_for(lk, std::chrono::seconds(1), [&]() {
        return !(withdraw[0] && services[0].pending) && !(withdraw[1] && services[1].pending);
    });
    lk.unlock();
    EPollManager::INSTANCE.removeFileDescriptor(wake[0]);
}

// Avahi-only plumbing: Windows' service is always there, and renames on a
// collision by itself.
bool MDNSManager::StartAvahiClient() { return true; }
void MDNSManager::ScheduleClientReconnect() {}
void MDNSManager::ReconnectAvahiClient() {}
void MDNSManager::NoteClientRunning() {}
void MDNSManager::NoteClientDown() {}
void MDNSManager::PickAlternativeServiceName() {}
void MDNSManager::RegisterService(void*) {}
void MDNSManager::WithdrawService() {}
void MDNSManager::ResetServiceName() {}
void MDNSManager::ScheduleServiceNameRetry() {}
void MDNSManager::RetryBaseServiceName() {}
void MDNSManager::CancelServiceNameRetry() {}
void MDNSManager::SetServiceBrowser(void* sb) { m_serviceBrowser = sb; }
void MDNSManager::SetWLEDServiceBrowser(void* sb) { m_wledServiceBrowser = sb; }
