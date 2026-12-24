#pragma once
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

#include "../SysSocket.h"
#include <netinet/in.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

// Sends each destination's datagrams at a rate of its own, for the systems
// whose kernel does not (macOS and Windows; Linux has fq and
// SO_MAX_PACING_RATE).  Like that, it takes a copy of a whole frame at once
// and one thread hands the packets to the network when each is due, so a
// frame leaves a 1G, 2.5G or 10G port no faster than the controller's own
// port takes it and the switch has nothing to buffer or drop.
class UDPPacer {
public:
    UDPPacer();
    ~UDPPacer(); // drops what is queued: drain() first to have it sent

    // Queues one message for `dest` on socket fd at `rate` bytes/s.  False
    // with errno EAGAIN when that destination has QUEUE_BYTES waiting.
    // `owner` groups the destinations that go together in the calls below.
    bool queue(const void* owner, int fd, in_addr_t dest, unsigned int rate, const struct msghdr& msg);
    // Tells the thread there is something to do; after a run of queue().
    void start();

    // Bytes not yet handed to the network.
    size_t queued(const void* owner);
    // The errno of a send that failed since the last call, 0 if none did.
    int takeError(const void* owner);
    // Packets given up on as the network interface took no more.
    uint64_t dropped() const { return drops; }
    // Forgets an owner.  Its sockets are not in use once this returns.
    void remove(const void* owner);
    // Waits for everything queued to be sent, up to maxMS.
    void drain(int maxMS);

private:
    // as much as Linux gives a paced socket
    static constexpr size_t QUEUE_BYTES = 393216;

    struct Packet {
        int fd;
        struct sockaddr_in to;
        std::vector<uint8_t> data;
    };
    struct Flow {
        std::deque<Packet> packets;
        std::vector<std::vector<uint8_t>> spare; // buffers to use again
        size_t bytes = 0;
        unsigned int rate = 0;
        long long due = 0;     // when the first packet may go
        long long blocked = 0; // since when the interface has refused it
        int error = 0;
    };
    typedef std::pair<const void*, in_addr_t> FlowKey;

    void run();

    std::mutex lock;
    std::condition_variable wake; // something queued, or stop
    std::condition_variable idle; // a send has finished
    std::map<FlowKey, Flow> flows;
    const void* sending = nullptr; // the owner whose packet is being sent
    size_t totalPackets = 0;
    bool stop = false;
    std::atomic<uint64_t> drops{ 0 };
    std::thread thread;
};
