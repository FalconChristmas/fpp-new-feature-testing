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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "DesktopAudioDevice.h"

// Opus over RTP, to and from other FPPs, in the format OpusRTPManager uses on
// an appliance.
namespace DesktopOpus {
constexpr int RATE = 48000;

struct Settings {
    std::string id;    // Open()'s
    std::string name;  // for people
    std::string destIP;
    int port = 5005;
    int channels = 2;
    std::string interface;
    int latencyMs = 50;
    int bitrate = 128000;
    bool dtx = false;
    bool fec = true;
    int packetLoss = 5;
};

std::unique_ptr<DesktopAudioDevice> OpenSender(const Settings& s, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error);

class Receiver {
public:
    // At RATE, on a thread of the receiver's.
    using TakeFn = std::function<void(const float* stereo, uint32_t frames, int64_t ns)>;
    virtual ~Receiver() = default;
    static std::unique_ptr<Receiver> Open(const Settings& s, TakeFn take, std::string* error);
    // False once it has failed.
    virtual bool StillGood() = 0;
};
}
