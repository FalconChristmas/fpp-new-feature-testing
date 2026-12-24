/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */
#include "fpp-pch.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <time.h>

#include "UDPPacer.h"
#include "common.h"

// IP, UDP and Ethernet headers, which the rate covers as well
static constexpr size_t WIRE_OVERHEAD = 42;
// How far behind its schedule a destination may catch up in one go.  Timers
// wake late (half a millisecond on Windows); without this the rate would sag
// by that much, and with no limit a stall would end in the burst this is here
// to prevent.  A few packets at 100M, which any switch holds.
static constexpr long long CATCH_UP_NS = 2000000;
// Shorter sleeps cost more in wakeups than they smooth.
static constexpr long long MIN_SLEEP_NS = 200000;
// Something queued meanwhile for another destination waits no longer than this.
static constexpr long long MAX_SLEEP_NS = 1000000;
// A full interface queue: try the packet again after RETRY, give up after LIMIT.
static constexpr long long BLOCKED_RETRY_NS = 250000;
static constexpr long long BLOCKED_LIMIT_NS = 20000000;

static long long nowNS() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

UDPPacer::UDPPacer() :
    thread([this]() { run(); }) {
}

UDPPacer::~UDPPacer() {
    {
        std::lock_guard<std::mutex> l(lock);
        stop = true;
    }
    wake.notify_all();
    thread.join();
}

bool UDPPacer::queue(const void* owner, int fd, in_addr_t dest, unsigned int rate, const struct msghdr& msg) {
    size_t len = 0;
    for (size_t i = 0; i < (size_t)msg.msg_iovlen; i++) {
        len += msg.msg_iov[i].iov_len;
    }
    std::lock_guard<std::mutex> l(lock);
    Flow& flow = flows[FlowKey(owner, dest)];
    if (flow.bytes && flow.bytes + len > QUEUE_BYTES) {
        errno = EAGAIN;
        return false;
    }
    Packet p;
    if (!flow.spare.empty()) {
        p.data = std::move(flow.spare.back());
        flow.spare.pop_back();
    }
    p.fd = fd;
    if (msg.msg_name) {
        memcpy(&p.to, msg.msg_name, sizeof(p.to));
    } else {
        memset(&p.to, 0, sizeof(p.to));
    }
    p.data.resize(len);
    size_t at = 0;
    for (size_t i = 0; i < (size_t)msg.msg_iovlen; i++) {
        memcpy(p.data.data() + at, msg.msg_iov[i].iov_base, msg.msg_iov[i].iov_len);
        at += msg.msg_iov[i].iov_len;
    }
    if (!flow.bytes) {
        // starting again: on time, not catching up on the time it had nothing
        flow.due = std::max(flow.due, nowNS());
    }
    flow.rate = std::max(rate, 1000u);
    flow.bytes += len;
    flow.packets.push_back(std::move(p));
    totalPackets++;
    return true;
}

void UDPPacer::start() {
    wake.notify_one();
}

size_t UDPPacer::queued(const void* owner) {
    std::lock_guard<std::mutex> l(lock);
    size_t bytes = 0;
    for (auto it = flows.lower_bound(FlowKey(owner, 0)); it != flows.end() && it->first.first == owner; ++it) {
        bytes += it->second.bytes;
    }
    return bytes;
}

int UDPPacer::takeError(const void* owner) {
    std::lock_guard<std::mutex> l(lock);
    int error = 0;
    for (auto it = flows.lower_bound(FlowKey(owner, 0)); it != flows.end() && it->first.first == owner; ++it) {
        if (it->second.error) {
            error = it->second.error;
            it->second.error = 0;
        }
    }
    return error;
}

void UDPPacer::remove(const void* owner) {
    std::unique_lock<std::mutex> l(lock);
    idle.wait(l, [&]() { return sending != owner; });
    auto it = flows.lower_bound(FlowKey(owner, 0));
    while (it != flows.end() && it->first.first == owner) {
        totalPackets -= it->second.packets.size();
        it = flows.erase(it);
    }
}

void UDPPacer::drain(int maxMS) {
    std::unique_lock<std::mutex> l(lock);
    idle.wait_for(l, std::chrono::milliseconds(maxMS), [this]() { return totalPackets == 0 && !sending; });
}

void UDPPacer::run() {
    SetThreadName("FPP-UDPPacer");
    SetThreadRealtimePriority(5); // as the send workers
    std::unique_lock<std::mutex> l(lock);
    while (!stop) {
        if (totalPackets == 0) {
            wake.wait(l, [this]() { return stop || totalPackets != 0; });
            continue;
        }
        // The packet that has been due the longest, whoever it is for: the
        // controllers' packets take turns, rather than one frame after another.
        long long now = nowNS();
        auto next = flows.end();
        for (auto it = flows.begin(); it != flows.end(); ++it) {
            if (!it->second.packets.empty() && (next == flows.end() || it->second.due < next->second.due)) {
                next = it;
            }
        }
        if (next->second.due > now) {
            long long wait = std::clamp(next->second.due - now, MIN_SLEEP_NS, MAX_SLEEP_NS);
            l.unlock();
            struct timespec ts = { 0, (long)wait };
            nanosleep(&ts, nullptr);
            l.lock();
            continue;
        }

        Flow& flow = next->second; // remove() waits for `sending`, so it stays
        Packet p = std::move(flow.packets.front());
        flow.packets.pop_front();
        sending = next->first.first;
        l.unlock();
        ssize_t sent = sendto(p.fd, (const char*)p.data.data(), p.data.size(), MSG_DONTWAIT,
                              p.to.sin_family ? (struct sockaddr*)&p.to : nullptr, p.to.sin_family ? sizeof(p.to) : 0);
        int error = sent < 0 ? errno : 0;
        l.lock();
        sending = nullptr;

        if (error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS || error == EINTR) {
            if (!flow.blocked) {
                flow.blocked = now;
            }
            if (now - flow.blocked < BLOCKED_LIMIT_NS) {
                flow.packets.push_front(std::move(p));
                flow.due = now + BLOCKED_RETRY_NS;
                idle.notify_all();
                continue;
            }
            drops++;
        } else if (error) {
            flow.error = error;
        }
        flow.blocked = 0;
        flow.bytes -= p.data.size();
        totalPackets--;
        flow.due = std::max(flow.due, now - CATCH_UP_NS) +
                   (long long)((p.data.size() + WIRE_OVERHEAD) * 1000000000ULL / flow.rate);
        flow.spare.push_back(std::move(p.data));
        idle.notify_all();
    }
}
