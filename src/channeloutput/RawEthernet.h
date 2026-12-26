#pragma once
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


// Whole Ethernet frames out of one network port, on macOS (a BPF device) and
// Windows (Npcap).  Linux has AF_PACKET sockets for this.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../SysSocket.h"

class RawEthernet {
public:
    // Null, and why in *error, if frames can't be sent on that port.
    static std::unique_ptr<RawEthernet> Open(const std::string& ifName, std::string* error);
    virtual ~RawEthernet() = default;

    static bool HasLink(const std::string& ifName);
    // In Mbps; 0 if it isn't known.
    static int LinkSpeed(const std::string& ifName);

    // Hands frames to the sending thread, which sends them after those it already
    // has, and doesn't wait for the port: sending may take as long as they take
    // on the wire, and the caller has other outputs to serve.  False, and errno,
    // if earlier ones failed; these are not sent then.
    bool Queue(const struct mmsghdr* msgs, int count);
    // How many bytes of those have yet to leave: what the caller goes by not to
    // queue more than the port can carry.
    size_t Waiting() const { return m_waiting.load(); }

    // The next frame that arrives, waiting for one up to `timeoutMs`: its
    // length, cut to `size`, or 0 if none came.
    virtual int Receive(uint8_t* buf, int size, int timeoutMs) = 0;

protected:
    // Sends the frames; 0 or an errno.  On the sending thread.
    struct Frame {
        uint32_t offset;
        uint32_t length;
    };
    virtual int Send(const uint8_t* data, const std::vector<Frame>& frames) = 0;

    // A subclass calls Start() once it can send, and Stop() first thing in its
    // destructor.
    void Start();
    void Stop();

private:
    void Run();

    std::thread m_thread;
    std::mutex m_lock;
    std::condition_variable m_wake;
    bool m_stop = false;
    std::atomic<size_t> m_waiting{ 0 };
    std::atomic<int> m_error{ 0 };
    // What was queued since the sending thread last looked
    std::vector<uint8_t> m_data;
    std::vector<Frame> m_frames;
};
