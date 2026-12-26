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

#include <atomic>
#include <cstdint>
#include <vector>

#include "DesktopAudioMixer.h"
#include "DesktopResampler.h"

// Sound that comes in from outside -- a microphone, a stream off the network --
// as one of DesktopAudioMixer's sources.
//
// It comes at the pace of a clock that isn't the output device's, in lumps, and
// not always.  Where the sender is follows from when its sound arrives,
// smoothed, and it is played a fixed time behind that, a few parts per million
// faster or slower as that takes.  How long is what it was made with, and more
// if the sound turns out to come in larger lumps than that covers.
class DesktopLiveInput : public DesktopAudioMixer::Source {
public:
    DesktopLiveInput(int rate, int bufferMs);

    int Rate() const { return m_rate; }

    // ---- On the one thread the sound comes in on.

    // `frames` more, the last of which arrived at `ns` (CLOCK_MONOTONIC).
    void Write(const float* stereo, uint32_t frames, int64_t ns);
    // Frames that should have come `back` frames ago, for the silence that was
    // written in their place.
    void Patch(const float* stereo, uint32_t frames, uint32_t back);

    // ---- On any thread.

    // When something last came.
    int64_t LastNs() const { return m_lastNs.load(std::memory_order_relaxed); }
    // Times it ran out of sound while more was coming.
    uint64_t Dropouts() const { return m_dropouts.load(std::memory_order_relaxed); }
    // From arriving to being played, as it is now.
    double DelayMs() const { return m_delay.load(std::memory_order_relaxed) * 1000.0 / m_rate; }
    // The loudest sample since the last call (0..1).
    float Peak() { return m_peak.exchange(0.0f, std::memory_order_relaxed); }

    void MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) override;

private:
    static constexpr int64_t RING = 1 << 17;
    bool ReadLine(double* frame, int64_t* ns, double* speed, uint32_t* run) const;
    void Copy(float* to, int64_t from, int64_t frames) const;
    void Put(const float* from, int64_t at, uint32_t frames);

    const int m_rate;
    const double m_nominal;                // frames that come in per frame mixed
    std::vector<std::atomic<float>> m_ring;
    std::atomic<int64_t> m_written{ 0 };
    std::atomic<int64_t> m_lastNs{ 0 };
    std::atomic<uint64_t> m_dropouts{ 0 };
    std::atomic<double> m_delay{ 0.0 };
    std::atomic<float> m_peak{ 0.0f };

    // Where the sender is: at this frame at that time, and how much faster than
    // its rate it runs.
    std::atomic<uint32_t> m_seq{ 0 };      // odd while the fields below change
    std::atomic<double> m_lineFrame{ 0.0 };
    std::atomic<int64_t> m_lineNs{ 0 };
    std::atomic<double> m_lineSpeed{ 0.0 };
    std::atomic<uint32_t> m_run{ 0 };      // counts the times it began anew
    double m_runS = 0.0;                   // how long this run has been

    // The mixing thread's.
    DesktopResampler m_resampler;
    std::vector<float> m_span;
    bool m_playing = false;
    uint32_t m_playRun = 0;
    double m_pos = 0.0;                    // the frame it plays next; none before it again
    double m_behind = 0.0;                 // how far behind the sender that is to be
    double m_buffer;                       // frames in hand to start with
    int64_t m_lastPullNs = 0;
    int m_fadeIn = 0;
    bool m_ranOut = false;                 // of sound, with this much written
    int64_t m_ranOutAt = 0;
};
