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
#include <vector>

#include "DesktopAudioDevice.h"

// VBAN (VB-Audio Network): plain PCM in UDP packets, each with the name of the
// stream it is of.  What an appliance has PipeWire's modules for.
namespace DesktopVban {
constexpr int DEFAULT_PORT = 6980;

struct Header {
    int rate = 48000;
    int frames = 0;
    int channels = 2;
    enum class Format { U8,
                        S16,
                        S24,
                        S32,
                        F32,
                        F64 } format = Format::S16;
    std::string stream;  // up to 16 characters
    uint32_t counter = 0;
};

// The size of a sample.
int SampleBytes(Header::Format format);
// The most frames a packet can carry.
int MaxFrames(int channels, Header::Format format);
bool ValidRate(int rate);

// The packet for `h.frames` frames of stereo.  Of more than two channels the
// others are silent; a single one is both sides' half.
std::vector<uint8_t> Encode(const Header& h, const float* stereo);
// False for what isn't a VBAN audio packet, or is one in a format not taken.
// Of more than two channels, the first two.
bool Decode(const uint8_t* packet, size_t size, Header* h, std::vector<float>* stereo);

struct Sender {
    std::string id;    // Open()'s
    std::string name;  // for people
    std::string destIP;
    int port = DEFAULT_PORT;
    int channels = 2;
    int rate = 48000;
    Header::Format format = Header::Format::S16;
    std::string stream;
    std::string interface;
    int ttl = 1;
    int dscp = 34;
};
std::unique_ptr<DesktopAudioDevice> Open(const Sender& sender, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error);

// The streams that arrive at one UDP port.
class Receiver {
public:
    struct Stream {
        std::string name;  // "" takes whichever comes that no other one wants
        // `frames` more; or with `back`, ones that belong that many frames back,
        // where silence went.  A null `stereo` is silence.  On the receiving thread.
        std::function<void(const float* stereo, uint32_t frames, int rate, int64_t ns, uint32_t back)> take;
    };
    virtual ~Receiver() = default;
    static std::unique_ptr<Receiver> Open(const std::string& listenIP, int port, std::vector<Stream> streams, std::string* error);
};
}
