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

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "DesktopAudioDevice.h"
#include "StreamSlotManager.h"

// The device AudioOutput names, as the sink wants it: empty for the default
// one, which is also what plays (with a warning) while it isn't connected.
std::string DesktopSinkDevice();

// Plays every stream slot to one output device of a desktop computer, which
// has no PipeWire to do it.  It is what DesktopOutputStream feeds.
//
// The mix runs on the device's own thread, in its callback.  Everything else
// -- opening the device, moving to another when the setting or the computer's
// default changes or the device goes -- happens in Service(), on the output
// streams' worker thread.  With no device at all a timer takes the samples
// instead, so the show, whose position is what is being heard, goes on.
class DesktopAudioMixer {
public:
    // The mix's rate.  A device at another rate gets it resampled.
    static constexpr int RATE = 48000;

    // One slot's sound: the next `frames` frames, on the device's thread.
    class Source {
    public:
        virtual void MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) = 0;

    protected:
        ~Source() = default;
    };

    static DesktopAudioMixer& Instance();
    // The DesktopAudioMixer setting, as it was when fppd started.
    static bool Enabled();

    // ---- On the worker thread (Shutdown(): once that has ended).

    // Have a device open and running.
    void Start();
    // Follow the setting and the devices; close the device when nothing is
    // using it.  Cheap when there is nothing to do.
    void Service();
    void Shutdown();

    // ---- On any thread.

    void AddSource(int slot, Source* source);
    // MixPull() is not running, and won't, once this returns.
    void RemoveSource(int slot);
    // FPP's volume, as a gain.
    void SetGain(double gain) { m_gain.store((float)gain, std::memory_order_relaxed); }

    // How far the device has got: it takes frame `frame` of the mix at `ns`
    // (CLOCK_MONOTONIC).  `device` changes whenever another one is opened, and
    // frames don't follow on across that.  False before it has started.
    struct Position {
        int64_t frame;
        int64_t ns;
        uint32_t device;
    };
    bool GetPosition(Position* p) const;

private:
    DesktopAudioMixer();

    static void Render(void* ctx, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    void RenderBlock(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    // `frames` (at most BLOCK) of all sources, added up.
    void Mix(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    void OpenDevice();
    void CloseDevice(const char* why);
    void PrepareResampler(int deviceRate);
    void SetNoDeviceWarning(bool on);

    static constexpr uint32_t BLOCK = 4096;

    std::array<std::atomic<Source*>, StreamSlotManager::MAX_SLOTS + 1> m_sources{};
    std::atomic<bool> m_rendering{ false };
    std::atomic<float> m_gain{ 1.0f };

    // Worker thread.
    std::unique_ptr<DesktopAudioDevice> m_device;
    bool m_timerDevice = false;        // m_device is the timer
    uint64_t m_lastCheckMs = 0;
    uint64_t m_retryMs = 0;            // when to try a real device again
    uint64_t m_openedMs = 0;
    uint64_t m_overloadsSeen = 0;
    bool m_warnedNoDevice = false;

    // Device thread, while a device is open.
    std::vector<float> m_scratch;      // one source's block
    float m_curGain = 1.0f;            // where the last block's gain ended
    int64_t m_mixed = 0;               // frames mixed since the device opened
    // Resampling from RATE to the device's.  m_rsBuf holds mixed frames, of
    // which m_rsPos (in frames, from its start) is played next.
    double m_rsStep = 1.0;             // mixed frames per device frame; 1: not resampling
    int m_rsTaps = 0;                  // length of the filter
    double m_rsPos = 0.0;
    uint32_t m_rsHave = 0;
    std::vector<float> m_rsBuf;
    std::vector<float> m_rsTable;

    std::atomic<uint32_t> m_posSeq{ 0 };  // odd while the fields below change
    std::atomic<int64_t> m_posFrame{ 0 };
    std::atomic<int64_t> m_posNs{ 0 };
    std::atomic<uint32_t> m_deviceCount{ 0 };
};
