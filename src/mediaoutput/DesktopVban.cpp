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
#include "fpp-pch.h"

#include "DesktopVban.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <ctime>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "DesktopPacedDevice.h"
#include "SysSocket.h"
#include "common.h"

namespace {
constexpr int kHeaderBytes = 28;
constexpr int kMaxData = 1436;
constexpr int kMaxFrames = 256;
constexpr int kRates[] = { 6000, 12000, 24000, 48000, 96000, 192000, 384000, 8000, 16000, 32000, 64000,
                           128000, 256000, 512000, 11025, 22050, 44100, 88200, 176400, 352800, 705600 };
// A stream stays with who sends it until nothing has come from there for this long.
constexpr int64_t kHoldNs = 1000000000;
// Packets missing from this many are made up for with silence; past that it is another start.
constexpr int kMaxLost = 40;

int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int RateIndex(int rate) {
    auto it = std::find(std::begin(kRates), std::end(kRates), rate);
    return it == std::end(kRates) ? -1 : (int)(it - std::begin(kRates));
}

// Little endian, as every computer FPP runs on is.
void PutSample(uint8_t* p, float v, DesktopVban::Header::Format format) {
    using F = DesktopVban::Header::Format;
    v = std::clamp(v, -1.0f, 1.0f);
    switch (format) {
    case F::U8: *p = (uint8_t)std::lround(v * 127.0f + 128.0f); break;
    case F::S16: {
        int16_t i = (int16_t)std::lround(v * 32767.0f);
        std::memcpy(p, &i, 2);
        break;
    }
    case F::S24: {
        int32_t i = (int32_t)std::lround(v * 8388607.0);
        std::memcpy(p, &i, 3);
        break;
    }
    case F::S32: {
        int32_t i = (int32_t)std::llround(v * 2147483647.0);
        std::memcpy(p, &i, 4);
        break;
    }
    case F::F32: std::memcpy(p, &v, 4); break;
    case F::F64: {
        double d = v;
        std::memcpy(p, &d, 8);
        break;
    }
    }
}

float GetSample(const uint8_t* p, DesktopVban::Header::Format format) {
    using F = DesktopVban::Header::Format;
    switch (format) {
    case F::U8: return ((int)*p - 128) / 128.0f;
    case F::S16: {
        int16_t i;
        std::memcpy(&i, p, 2);
        return i / 32768.0f;
    }
    case F::S24: return (float)((int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) / 2147483648.0);
    case F::S32: {
        int32_t i;
        std::memcpy(&i, p, 4);
        return (float)(i / 2147483648.0);
    }
    case F::F32: {
        float f;
        std::memcpy(&f, p, 4);
        return std::isfinite(f) ? f : 0.0f;
    }
    case F::F64: {
        double d;
        std::memcpy(&d, p, 8);
        return std::isfinite(d) ? (float)d : 0.0f;
    }
    }
    return 0.0f;
}

class VbanDevice : public DesktopPacedDevice {
public:
    VbanDevice(const DesktopVban::Sender& s, uint32_t frames, RenderFn render, void* ctx) :
        DesktopPacedDevice(s.id, s.name, s.rate, frames, render, ctx) {
        m_header.rate = s.rate;
        m_header.frames = (int)frames;
        m_header.channels = s.channels;
        m_header.format = s.format;
        m_header.stream = s.stream;
    }
    ~VbanDevice() override {
        Stop();
        if (m_socket >= 0) {
            close(m_socket);
        }
    }

    bool Connect(const DesktopVban::Sender& s, std::string* error) {
        m_to.sin_family = AF_INET;
        m_to.sin_port = htons((uint16_t)s.port);
        if (s.port < 1 || s.port > 65535 || inet_pton(AF_INET, s.destIP.c_str(), &m_to.sin_addr) != 1) {
            *error = "'" + s.destIP + "' is not an address to send to";
            return false;
        }
        m_socket = OpenSocket(AF_INET, SOCK_DGRAM, 0);
        if (m_socket < 0) {
            *error = "no socket";
            return false;
        }
        int yes = 1, tos = std::clamp(s.dscp, 0, 63) << 2, ttl = std::clamp(s.ttl, 1, 255);
        const bool multicast = IN_MULTICAST(ntohl(m_to.sin_addr.s_addr));
        setsockopt(m_socket, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof(yes));
        setsockopt(m_socket, IPPROTO_IP, IP_TOS, (const char*)&tos, sizeof(tos));
        if (multicast) {
            // A byte on macOS, an int elsewhere.
#ifdef __APPLE__
            unsigned char mttl = (unsigned char)ttl;
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, &mttl, sizeof(mttl));
#else
            setsockopt(m_socket, IPPROTO_IP, IP_MULTICAST_TTL, (const char*)&ttl, sizeof(ttl));
#endif
        }
        if (!s.interface.empty()) {
            unsigned index = if_nametoindex(s.interface.c_str());
            if (!index) {
                *error = "there is no network interface '" + s.interface + "'";
                return false;
            }
#if defined(__APPLE__)
            setsockopt(m_socket, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
#elif defined(_WIN32)
            DWORD net = htonl(index);
            setsockopt(m_socket, IPPROTO_IP, multicast ? IP_MULTICAST_IF : IP_UNICAST_IF, (const char*)&net, sizeof(net));
#endif
        }
        return true;
    }

private:
    void Send(const float* stereo, uint32_t) override {
        std::vector<uint8_t> packet = DesktopVban::Encode(m_header, stereo);
        m_header.counter++;
        // One that can't go (no network just now) is lost, as on the way.
        sendto(m_socket, (const char*)packet.data(), packet.size(), 0, (const struct sockaddr*)&m_to, sizeof(m_to));
    }

    DesktopVban::Header m_header;
    struct sockaddr_in m_to = {};
    int m_socket = -1;
};

class SocketReceiver : public DesktopVban::Receiver {
public:
    explicit SocketReceiver(std::vector<Stream> streams) {
        for (auto& s : streams) {
            m_streams.push_back({ std::move(s) });
        }
        // Those that ask for a name get to choose first.
        std::stable_sort(m_streams.begin(), m_streams.end(), [](auto& a, auto& b) { return !a.want.name.empty() && b.want.name.empty(); });
    }
    ~SocketReceiver() override {
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_socket >= 0) {
            close(m_socket);
        }
    }

    bool Start(const std::string& listenIP, int port, std::string* error) {
        struct sockaddr_in at = {};
        at.sin_family = AF_INET;
        at.sin_port = htons((uint16_t)port);
        at.sin_addr.s_addr = htonl(INADDR_ANY);
        if (port < 1 || port > 65535 || (!listenIP.empty() && inet_pton(AF_INET, listenIP.c_str(), &at.sin_addr) != 1)) {
            *error = "'" + listenIP + "' is not an address to listen on";
            return false;
        }
        const struct in_addr group = at.sin_addr;
        const bool multicast = IN_MULTICAST(ntohl(group.s_addr));
        if (multicast) {
            at.sin_addr.s_addr = htonl(INADDR_ANY);
        }
        m_socket = OpenSocket(AF_INET, SOCK_DGRAM, 0);
        if (m_socket < 0) {
            *error = "no socket";
            return false;
        }
        struct timeval tv = { 0, 100000 };
        setsockopt(m_socket, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
        int room = 262144;
        setsockopt(m_socket, SOL_SOCKET, SO_RCVBUF, (const char*)&room, sizeof(room));
        if (bind(m_socket, (const struct sockaddr*)&at, sizeof(at)) < 0) {
            *error = "UDP port " + std::to_string(port) + " can't be used; another program may have it";
            return false;
        }
        if (multicast) {
            struct ip_mreq join = {};
            join.imr_multiaddr = group;
            join.imr_interface.s_addr = htonl(INADDR_ANY);
            setsockopt(m_socket, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char*)&join, sizeof(join));
        }
        m_thread = std::thread([this] { Run(); });
        return true;
    }

private:
    struct Heard {
        Stream want;
        uint32_t from = 0;       // the sender it plays, and its stream's name
        std::string name;
        int64_t lastNs = 0;
        uint32_t next = 0;       // the packet that is due
        int rate = 0;
    };

    // Whose packet it is.
    Heard* For(const std::string& name, uint32_t from, int64_t now) {
        auto current = [&](Heard& s) { return s.lastNs && now - s.lastNs < kHoldNs; };
        for (auto& s : m_streams) {
            if (current(s) && s.from == from && s.name == name) {
                return &s;
            }
        }
        for (auto& s : m_streams) {
            if (s.want.name.empty() ? !current(s) : s.want.name == name) {
                return current(s) ? nullptr : &s;
            }
        }
        return nullptr;
    }

    void Run() {
        SetThreadName("FPP-VBAN");
        uint8_t packet[2048];
        std::vector<float> stereo;
        while (!m_stop) {
            struct sockaddr_in from = {};
            socklen_t fromLen = sizeof(from);
            ssize_t n = recvfrom(m_socket, (char*)packet, sizeof(packet), 0, (struct sockaddr*)&from, &fromLen);
            if (n <= 0) {
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ETIMEDOUT) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                continue;
            }
            const int64_t now = MonoNs();
            DesktopVban::Header h;
            if (!DesktopVban::Decode(packet, (size_t)n, &h, &stereo)) {
                continue;
            }
            Heard* s = For(h.stream, from.sin_addr.s_addr, now);
            if (!s) {
                continue;
            }
            const bool anew = !s->lastNs || now - s->lastNs >= kHoldNs || s->rate != h.rate || s->name != h.stream || s->from != from.sin_addr.s_addr;
            const int32_t ahead = (int32_t)(h.counter - s->next);
            s->lastNs = now;
            s->from = from.sin_addr.s_addr;
            s->name = h.stream;
            s->rate = h.rate;
            if (!anew && ahead < 0 && ahead >= -kMaxLost) {
                // It was overtaken, and silence went in its place.
                s->want.take(stereo.data(), (uint32_t)h.frames, h.rate, now, (uint32_t)(-ahead * h.frames));
                continue;
            }
            if (!anew && ahead > 0 && ahead <= kMaxLost) {
                s->want.take(nullptr, (uint32_t)(ahead * h.frames), h.rate, now, 0);
            }
            s->want.take(stereo.data(), (uint32_t)h.frames, h.rate, now, 0);
            s->next = h.counter + 1;
        }
    }

    std::vector<Heard> m_streams;
    int m_socket = -1;
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
};
}

int DesktopVban::SampleBytes(Header::Format format) {
    constexpr int bytes[] = { 1, 2, 3, 4, 4, 8 };
    return bytes[(int)format];
}

int DesktopVban::MaxFrames(int channels, Header::Format format) {
    return std::min(kMaxFrames, kMaxData / (channels * SampleBytes(format)));
}

bool DesktopVban::ValidRate(int rate) {
    return RateIndex(rate) >= 0;
}

std::vector<uint8_t> DesktopVban::Encode(const Header& h, const float* stereo) {
    const int bytes = SampleBytes(h.format);
    std::vector<uint8_t> p(kHeaderBytes + (size_t)h.frames * h.channels * bytes, 0);
    std::memcpy(p.data(), "VBAN", 4);
    p[4] = (uint8_t)std::max(0, RateIndex(h.rate));  // the top bits say it is audio
    p[5] = (uint8_t)(h.frames - 1);
    p[6] = (uint8_t)(h.channels - 1);
    p[7] = (uint8_t)h.format;                        // the top bits: plain PCM
    std::memcpy(p.data() + 8, h.stream.data(), std::min<size_t>(16, h.stream.size()));
    std::memcpy(p.data() + 24, &h.counter, 4);
    uint8_t* to = p.data() + kHeaderBytes;
    for (int f = 0; f < h.frames; f++) {
        if (h.channels == 1) {
            PutSample(to, 0.5f * (stereo[2 * f] + stereo[2 * f + 1]), h.format);
        } else {
            for (int c = 0; c < h.channels; c++) {
                PutSample(to + c * bytes, c < 2 ? stereo[2 * f + c] : 0.0f, h.format);
            }
        }
        to += h.channels * bytes;
    }
    return p;
}

bool DesktopVban::Decode(const uint8_t* p, size_t size, Header* h, std::vector<float>* stereo) {
    if (size <= (size_t)kHeaderBytes || std::memcmp(p, "VBAN", 4) != 0 || (p[4] & 0xe0) || (p[7] & 0xf0) ||
        (p[4] & 0x1f) >= std::size(kRates) || (p[7] & 0x07) > (int)Header::Format::F64) {
        return false;
    }
    h->rate = kRates[p[4] & 0x1f];
    h->frames = p[5] + 1;
    h->channels = p[6] + 1;
    h->format = (Header::Format)(p[7] & 0x07);
    h->stream.assign((const char*)p + 8, strnlen((const char*)p + 8, 16));
    std::memcpy(&h->counter, p + 24, 4);
    const size_t bytes = SampleBytes(h->format), frame = bytes * h->channels;
    if (h->rate < 8000 || h->rate > 384000 || size - kHeaderBytes < frame * h->frames) {
        return false;
    }
    stereo->resize((size_t)h->frames * 2);
    const uint8_t* from = p + kHeaderBytes;
    for (int f = 0; f < h->frames; f++, from += frame) {
        (*stereo)[2 * f] = GetSample(from, h->format);
        (*stereo)[2 * f + 1] = h->channels > 1 ? GetSample(from + bytes, h->format) : (*stereo)[2 * f];
    }
    return true;
}

std::unique_ptr<DesktopAudioDevice> DesktopVban::Open(const Sender& sender, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error) {
    if (sender.channels < 1 || sender.channels > 64 || !ValidRate(sender.rate) || sender.rate < 8000 || sender.rate > 384000) {
        *error = "it has no format VBAN can carry";
        return nullptr;
    }
    // Packets of the same size, a few ms apart.
    const int frames = std::min(MaxFrames(sender.channels, sender.format), std::max(1, sender.rate / 150));
    auto d = std::make_unique<VbanDevice>(sender, (uint32_t)frames, render, ctx);
    if (!d->Connect(sender, error)) {
        return nullptr;
    }
    return d;
}

std::unique_ptr<DesktopVban::Receiver> DesktopVban::Receiver::Open(const std::string& listenIP, int port, std::vector<Stream> streams, std::string* error) {
    auto r = std::make_unique<SocketReceiver>(std::move(streams));
    if (!r->Start(listenIP, port, error)) {
        return nullptr;
    }
    return r;
}
