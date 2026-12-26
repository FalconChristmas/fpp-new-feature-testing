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

#include "DesktopAudioMixer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <thread>

#include "Warnings.h"
#include "common.h"
#include "common_mini.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"

#include "AudioOutputStream.h"

namespace {
// How often the open device is looked at when nothing says it changed.
constexpr uint64_t kCheckMs = 1000;
// After a device couldn't be opened, or stopped taking samples.
constexpr uint64_t kRetryMs = 5000;
constexpr uint64_t kStalledMs = 2000;
// The resampler: a Kaiser-windowed sinc this many frames long (longer by as
// much as the device is slower), between this many phases of which it
// interpolates.
constexpr int kTaps = 32;
constexpr int kPhases = 256;
constexpr double kBeta = 8.0;

constexpr const char* kNoDeviceWarning = "This computer has no audio output device FPP can use, so there is no sound.";

std::atomic<bool> s_changed{ false };

uint64_t NowMs() {
    return (uint64_t)GetMonotonicTimeMS();
}
int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// Takes the samples when there is no device, at the pace of the system clock.
class TimerDevice : public DesktopAudioDevice {
public:
    TimerDevice(RenderFn render, void* ctx) :
        m_render(render), m_ctx(ctx) {
    }
    bool Start(std::string*) override {
        m_thread = std::thread([this] {
            SetThreadName("FPP-NoAudio");
            constexpr int64_t kPeriodNs = 10000000;
            constexpr uint32_t kFrames = DesktopAudioMixer::RATE / 100;
            std::vector<float> block(kFrames * 2);
            int64_t next = MonoNs();
            while (!m_stop) {
                m_render(m_ctx, block.data(), kFrames, next + kPeriodNs, next + kPeriodNs);
                next += kPeriodNs;
                int64_t wait = next - MonoNs();
                if (wait > 0) {
                    std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                } else if (wait < -50 * kPeriodNs) {
                    next = MonoNs();  // the computer slept
                }
            }
        });
        return true;
    }
    ~TimerDevice() override {
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }
    const std::string& Id() const override { return m_id; }
    const std::string& Name() const override { return m_name; }
    int Rate() const override { return DesktopAudioMixer::RATE; }
    bool StillGood() override { return true; }
    uint64_t Overloads() const override { return 0; }
    double LatencyMs() const override { return 0.0; }

private:
    const RenderFn m_render;
    void* const m_ctx;
    const std::string m_id;
    const std::string m_name = "(no device)";
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
};
}

DesktopAudioMixer& DesktopAudioMixer::Instance() {
    // Never destroyed: the device's thread may outlive static destructors.
    static DesktopAudioMixer* mixer = new DesktopAudioMixer();
    return *mixer;
}

bool DesktopAudioMixer::Enabled() {
    static const bool enabled = getSettingInt("DesktopAudioMixer") == 1;
    return enabled;
}

DesktopAudioMixer::DesktopAudioMixer() :
    m_scratch(BLOCK * 2) {
    DesktopAudioDevice::Watch([] {
        s_changed = true;
        AudioOutputStream::WakeWorker();
    });
}

void DesktopAudioMixer::AddSource(int slot, Source* source) {
    m_sources[slot].store(source);
}

void DesktopAudioMixer::RemoveSource(int slot) {
    m_sources[slot].store(nullptr);
    // Both sides are sequentially consistent: either the callback has yet to
    // read the slot and finds it empty, or it is seen here to be running.
    while (m_rendering.load()) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

void DesktopAudioMixer::Start() {
    if (!m_device) {
        OpenDevice();
    }
}

void DesktopAudioMixer::OpenDevice() {
    s_changed = false;
    std::string id = DesktopSinkDevice();
    if (id.empty()) {
        id = DesktopAudioDevice::DefaultId();
    }
    m_mixed = 0;
    m_curGain = m_gain.load(std::memory_order_relaxed);
    m_posSeq.fetch_add(1);
    m_posNs.store(0, std::memory_order_relaxed);
    m_deviceCount.fetch_add(1, std::memory_order_relaxed);
    m_posSeq.fetch_add(1);

    std::string error = "there is none";
    if (!id.empty()) {
        m_device = DesktopAudioDevice::Open(id, Render, this, &error);
    }
    if (m_device) {
        PrepareResampler(m_device->Rate());
        if (!m_device->Start(&error)) {
            m_device.reset();
        }
    }
    m_timerDevice = !m_device;
    if (!m_device) {
        LogWarn(VB_MEDIAOUT, "Audio mixer: no output device (%s); the show goes on without sound\n", error.c_str());
        m_device = std::make_unique<TimerDevice>(Render, this);
        PrepareResampler(m_device->Rate());
        m_device->Start(nullptr);
        m_retryMs = NowMs() + kRetryMs;
    } else {
        LogInfo(VB_MEDIAOUT, "Audio mixer: playing on '%s' at %d Hz, %.1f ms latency\n",
                m_device->Name().c_str(), m_device->Rate(), m_device->LatencyMs());
    }
    SetNoDeviceWarning(m_timerDevice);
    m_overloadsSeen = 0;
    m_openedMs = m_lastCheckMs = NowMs();
}

void DesktopAudioMixer::CloseDevice(const char* why) {
    if (!m_device) {
        return;
    }
    LogDebug(VB_MEDIAOUT, "Audio mixer: closing '%s' (%s)\n", m_device->Name().c_str(), why);
    m_device.reset();
}

void DesktopAudioMixer::SetNoDeviceWarning(bool on) {
    if (on == m_warnedNoDevice) {
        return;
    }
    m_warnedNoDevice = on;
    if (on) {
        WarningHolder::AddWarning(AUDIO_CARD_MISSING_WARNING_ID, kNoDeviceWarning);
    } else {
        WarningHolder::RemoveWarning(AUDIO_CARD_MISSING_WARNING_ID, kNoDeviceWarning);
    }
}

void DesktopAudioMixer::Service() {
    if (!m_device) {
        return;
    }
    if (std::none_of(m_sources.begin(), m_sources.end(), [](auto& s) { return s.load() != nullptr; })) {
        CloseDevice("idle");
        return;
    }
    uint64_t now = NowMs();
    if (!s_changed && now - m_lastCheckMs < kCheckMs) {
        return;
    }
    if (s_changed.exchange(false) && m_timerDevice) {
        // Perhaps the device is back.  Not at once after a failure, though:
        // trying one that can't be used can itself count as a change.
        m_retryMs = std::min(m_retryMs, std::max(now, m_openedMs + kCheckMs));
    }
    m_lastCheckMs = now;

    if (uint64_t n = m_device->Overloads(); n != m_overloadsSeen) {
        LogDebug(VB_MEDIAOUT, "Audio mixer: '%s' had %d drop-outs\n", m_device->Name().c_str(), (int)(n - m_overloadsSeen));
        m_overloadsSeen = n;
    }

    const char* why = nullptr;
    if (m_timerDevice) {
        if (now >= m_retryMs) {
            m_retryMs = now + kRetryMs;
            if (!DesktopAudioDevice::DefaultId().empty()) {
                why = "a device may be available";
            }
        }
    } else {
        Position p;
        std::string id = DesktopSinkDevice();
        if (id.empty()) {
            id = DesktopAudioDevice::DefaultId();
        }
        if (!m_device->StillGood()) {
            why = "it went away or changed its format";
        } else if (id != m_device->Id()) {
            why = "another device is to be used";
        } else if (now - m_openedMs > kStalledMs &&
                   (!GetPosition(&p) || MonoNs() - p.ns > (int64_t)kStalledMs * 1000000)) {
            why = "it stopped taking samples";
        }
    }
    if (why) {
        if (!m_timerDevice) {
            LogInfo(VB_MEDIAOUT, "Audio mixer: leaving '%s': %s\n", m_device->Name().c_str(), why);
        }
        CloseDevice(why);
        OpenDevice();
    }
}

void DesktopAudioMixer::Shutdown() {
    CloseDevice("fppd shutting down");
}

bool DesktopAudioMixer::GetPosition(Position* p) const {
    for (int tries = 0; tries < 100; tries++) {
        uint32_t seq = m_posSeq.load(std::memory_order_acquire);
        p->frame = m_posFrame.load(std::memory_order_relaxed);
        p->ns = m_posNs.load(std::memory_order_relaxed);
        p->device = m_deviceCount.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!(seq & 1) && m_posSeq.load(std::memory_order_relaxed) == seq) {
            return p->ns != 0;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The device's thread

void DesktopAudioMixer::Render(void* ctx, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    DesktopAudioMixer* self = static_cast<DesktopAudioMixer*>(ctx);
    self->m_rendering.store(true);
    self->RenderBlock(stereo, frames, deviceNs, heardNs);
    self->m_rendering.store(false);
}

void DesktopAudioMixer::Mix(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    std::memset(stereo, 0, (size_t)frames * 2 * sizeof(float));
    for (auto& slot : m_sources) {
        if (Source* s = slot.load()) {
            s->MixPull(m_scratch.data(), frames, deviceNs, heardNs);
            for (uint32_t i = 0; i < frames * 2; i++) {
                stereo[i] += m_scratch[i];
            }
        }
    }
    m_mixed += frames;
}

void DesktopAudioMixer::RenderBlock(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    // Where the device is in the mix, as it takes this block's first frame.
    int64_t at = m_mixed - (int64_t)m_rsHave + (int64_t)std::llround(m_rsPos);
    m_posSeq.fetch_add(1, std::memory_order_acq_rel);
    m_posFrame.store(at, std::memory_order_relaxed);
    m_posNs.store(deviceNs, std::memory_order_relaxed);
    m_posSeq.fetch_add(1, std::memory_order_release);

    const int taps = m_rsTaps, half = taps / 2;
    uint32_t done = 0;
    while (done < frames) {
        uint32_t n = std::min(frames - done, m_rsStep == 1.0 ? BLOCK : BLOCK / 8);
        float* out = stereo + (size_t)done * 2;
        // When this part's first frame is due.
        int64_t later = (int64_t)((double)done * m_rsStep * 1e9 / RATE);
        if (m_rsStep == 1.0) {
            Mix(out, n, deviceNs + later, heardNs + later);
        } else {
            // Mix as much as the last output frame reaches ahead to.  A mixed
            // frame at index i of the buffer is due (i - m_rsPos) mixed
            // frames from this part's first.
            uint32_t need = (uint32_t)(m_rsPos + (n - 1) * m_rsStep) + half + 1;
            if (need > m_rsHave) {
                int64_t ahead = later + (int64_t)(((double)m_rsHave - m_rsPos) * 1e9 / RATE);
                Mix(m_rsBuf.data() + (size_t)m_rsHave * 2, need - m_rsHave, deviceNs + ahead, heardNs + ahead);
                m_rsHave = need;
            }
            for (uint32_t f = 0; f < n; f++) {
                double p = m_rsPos + f * m_rsStep;
                uint32_t i = (uint32_t)p;
                double phase = (p - i) * kPhases;
                int ph = std::min((int)phase, kPhases - 1);
                float fr = (float)(phase - ph);
                const float* c0 = m_rsTable.data() + (size_t)ph * taps;
                const float* c1 = c0 + taps;
                const float* x = m_rsBuf.data() + (size_t)(i - (half - 1)) * 2;
                float l = 0.0f, r = 0.0f;
                for (int k = 0; k < taps; k++) {
                    float c = c0[k] + fr * (c1[k] - c0[k]);
                    l += c * x[2 * k];
                    r += c * x[2 * k + 1];
                }
                out[2 * f] = l;
                out[2 * f + 1] = r;
            }
            // Keep what the next output frame still reaches back to.
            m_rsPos += n * m_rsStep;
            uint32_t drop = (uint32_t)m_rsPos - (half - 1);
            std::memmove(m_rsBuf.data(), m_rsBuf.data() + (size_t)drop * 2, (size_t)(m_rsHave - drop) * 2 * sizeof(float));
            m_rsHave -= drop;
            m_rsPos -= drop;
        }
        done += n;
    }

    // FPP's volume, reached over the block so that a change doesn't click.
    float target = m_gain.load(std::memory_order_relaxed);
    float gain = m_curGain, step = frames ? (target - gain) / frames : 0.0f;
    for (uint32_t f = 0; f < frames; f++) {
        gain += step;
        // Several streams at once can add up to more than full scale.
        stereo[2 * f] = std::clamp(stereo[2 * f] * gain, -1.0f, 1.0f);
        stereo[2 * f + 1] = std::clamp(stereo[2 * f + 1] * gain, -1.0f, 1.0f);
    }
    m_curGain = target;
}

void DesktopAudioMixer::PrepareResampler(int deviceRate) {
    m_rsStep = (double)RATE / deviceRate;
    m_rsHave = 0;
    m_rsPos = 0.0;
    if (deviceRate == RATE) {
        m_rsStep = 1.0;
        return;
    }
    m_rsTaps = kTaps * (int)std::ceil(std::max(1.0, m_rsStep));
    const int taps = m_rsTaps, half = taps / 2;
    // Starts with silence where the first frame reaches back to.
    m_rsHave = half - 1;
    m_rsPos = half - 1;
    m_rsBuf.assign(((size_t)(BLOCK / 8 * m_rsStep) + 2 * taps) * 2, 0.0f);
    // What a slower device can't carry has to go, or it folds back.
    const double cutoff = std::min(1.0, 1.0 / m_rsStep);
    auto bessel0 = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; k++) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    m_rsTable.assign((size_t)(kPhases + 1) * taps, 0.0f);
    std::vector<double> row(taps);
    for (int ph = 0; ph <= kPhases; ph++) {
        double frac = (double)ph / kPhases, sum = 0.0;
        for (int k = 0; k < taps; k++) {
            // Tap k reads mixed frame i + k - (half - 1).
            double x = (double)(k - (half - 1)) - frac;
            double a = M_PI * x * cutoff;
            double r = x / half;
            double w = std::fabs(r) >= 1.0 ? 0.0 : bessel0(kBeta * std::sqrt(1.0 - r * r)) / bessel0(kBeta);
            row[k] = (x == 0.0 ? 1.0 : std::sin(a) / a) * w;
            sum += row[k];
        }
        for (int k = 0; k < taps; k++) {
            m_rsTable[(size_t)ph * taps + k] = (float)(row[k] / sum);
        }
    }
}
