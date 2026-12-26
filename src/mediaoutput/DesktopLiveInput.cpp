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

#include "DesktopLiveInput.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>

namespace {
constexpr uint32_t kMaxBlock = 1024;       // more than the mixer ever asks for
// After a gap this long the sender starts anew.
constexpr double kGapS = 0.25;
// How fast its line takes up what it is off by (Hz): quickly at first, then
// slowly, or sound that comes at uneven times would be heard to waver.
constexpr double kFastHz = 1.0;
constexpr double kSlowHz = 0.02;
constexpr double kMaxSpeed = 0.002;
// Being off by something is made up for over this long, no faster than kMaxSpeed.
constexpr double kCatchUpS = 10;
constexpr double kFarOffS = 0.040;
constexpr int kFade = 480;
// Having run out, it keeps this much more in hand, up to so much more.
constexpr double kMoreS = 0.010;
constexpr double kMostS = 0.5;

int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
}

DesktopLiveInput::DesktopLiveInput(int rate, int bufferMs) :
    m_rate(rate),
    m_nominal((double)rate / DesktopAudioMixer::RATE),
    m_ring((size_t)RING * 2),
    // The mixer takes a block at a time, and the last of one is later than the first.
    m_buffer(std::clamp(bufferMs, 1, 2000) * rate / 1000.0 + 512.0 * m_nominal) {
    m_resampler.Prepare(m_nominal);
    m_span.resize(((size_t)(kMaxBlock * m_nominal * 1.01) + m_resampler.Taps() + 8) * 2);
}

void DesktopLiveInput::Put(const float* from, int64_t at, uint32_t frames) {
    for (uint32_t f = 0; f < frames; f++) {
        size_t i = (size_t)((at + f) & (RING - 1)) * 2;
        m_ring[i].store(from ? from[2 * f] : 0.0f, std::memory_order_relaxed);
        m_ring[i + 1].store(from ? from[2 * f + 1] : 0.0f, std::memory_order_relaxed);
    }
}

void DesktopLiveInput::Copy(float* to, int64_t from, int64_t frames) const {
    for (int64_t f = 0; f < frames; f++) {
        size_t i = (size_t)((from + f) & (RING - 1)) * 2;
        to[2 * f] = m_ring[i].load(std::memory_order_relaxed);
        to[2 * f + 1] = m_ring[i + 1].load(std::memory_order_relaxed);
    }
}

void DesktopLiveInput::Write(const float* stereo, uint32_t frames, int64_t ns) {
    if (!frames || frames > RING / 4) {
        return;
    }
    const int64_t written = m_written.load(std::memory_order_relaxed);
    Put(stereo, written, frames);
    m_written.store(written + frames, std::memory_order_release);

    const int64_t before = m_lastNs.load(std::memory_order_relaxed);
    const double dt = (double)(ns - before) / 1e9, now = (double)(written + frames);
    double line = now, speed = 0.0;
    bool anew = true;
    if (before && dt < kGapS && dt > -kGapS) {
        const double since = (double)(ns - m_lineNs.load(std::memory_order_relaxed)) / 1e9;
        speed = m_lineSpeed.load(std::memory_order_relaxed);
        line = m_lineFrame.load(std::memory_order_relaxed) + since * m_rate * (1.0 + speed);
        const double off = now - line;
        if (std::fabs(off) < kGapS * m_rate) {
            anew = false;
            m_runS += std::max(0.0, dt);
            const double hz = std::max(kSlowHz, kFastHz / (1.0 + m_runS));
            const double w = 2.0 * M_PI * hz, t = (double)frames / m_rate;
            line += off * std::min(1.0, std::sqrt(2.0) * w * t);
            // At first what it is off by says more about its lumps.
            if (m_runS > 1.0) {
                speed = std::clamp(speed + off / m_rate * w * w * t, -kMaxSpeed, kMaxSpeed);
            }
        } else {
            line = now;
            speed = 0.0;
        }
    }
    m_seq.fetch_add(1);
    if (anew) {
        m_run.fetch_add(1);
        m_runS = 0.0;
    }
    m_lineFrame.store(line);
    m_lineNs.store(ns);
    m_lineSpeed.store(speed);
    m_seq.fetch_add(1);
    m_lastNs.store(ns, std::memory_order_relaxed);
}

void DesktopLiveInput::Patch(const float* stereo, uint32_t frames, uint32_t back) {
    const int64_t written = m_written.load(std::memory_order_relaxed);
    if (back <= written && back < RING / 2 && frames <= back) {
        Put(stereo, written - back, frames);
    }
}

bool DesktopLiveInput::ReadLine(double* frame, int64_t* ns, double* speed, uint32_t* run) const {
    for (int tries = 0; tries < 100; tries++) {
        uint32_t seq = m_seq.load();
        *frame = m_lineFrame.load();
        *ns = m_lineNs.load();
        *speed = m_lineSpeed.load();
        *run = m_run.load();
        if (!(seq & 1) && m_seq.load() == seq) {
            return *ns != 0;
        }
    }
    return false;
}

void DesktopLiveInput::MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t) {
    std::memset(stereo, 0, (size_t)frames * 2 * sizeof(float));
    const int64_t now = MonoNs(), sincePull = now - m_lastPullNs;
    m_lastPullNs = now;
    double line, speed;
    int64_t lineNs;
    uint32_t run;
    if (frames > kMaxBlock || !ReadLine(&line, &lineNs, &speed, &run)) {
        return;
    }
    // Where the sender is when this is played.
    const double sender = line + (double)(deviceNs - lineNs) / 1e9 * m_rate * (1.0 + speed);
    const int64_t written = m_written.load(std::memory_order_acquire);

    if (m_playing && run != m_playRun && now - m_lastNs.load(std::memory_order_relaxed) < (int64_t)(kGapS * 1e9)) {
        m_playing = false;                 // it began anew
    }
    double error = m_playing ? m_pos - (sender - m_behind) : 0.0;
    if (m_playing && std::fabs(error) > kFarOffS * m_rate) {
        m_playing = false;
    }
    if (!m_playing) {
        // Several blocks at once are the mixer getting further ahead; how far
        // it will be says the first one after.  And there has to be sound.
        if (sincePull < 1000000 || now - m_lastNs.load(std::memory_order_relaxed) > (int64_t)(kGapS * 1e9) ||
            written < (int64_t)m_buffer + m_resampler.Taps()) {
            return;
        }
        // The line rather than what is there, which may be just before or
        // after a lump.
        const double there = std::min((double)written, line + (double)(now - lineNs) / 1e9 * m_rate * (1.0 + speed));
        if (m_ranOut && run == m_playRun) {
            // More came: it was late, rather than over.
            if (written == m_ranOutAt) {
                return;
            }
            m_ranOut = false;
            m_dropouts.fetch_add(1, std::memory_order_relaxed);
            m_buffer = std::min(m_buffer + kMoreS * m_rate, std::max(m_buffer, kMostS * m_rate));
        }
        const double at = std::floor(there - m_buffer);
        if (at < m_pos) {
            return;                        // that has been played
        }
        m_pos = at;
        m_behind = sender - m_pos;
        m_delay.store((double)(deviceNs - now) / 1e9 * m_rate + m_buffer, std::memory_order_relaxed);
        m_playRun = run;
        m_playing = true;
        m_ranOut = false;
        m_fadeIn = kFade;
        error = 0.0;
    }

    const double step = m_nominal * (1.0 + std::clamp(speed - error / m_rate / kCatchUpS, -kMaxSpeed, kMaxSpeed));
    const int64_t first = (int64_t)std::floor(m_pos), from = first - m_resampler.Before();
    int64_t span = m_resampler.Span(m_pos - first, step, frames);
    uint32_t can = frames;
    if (from < written - RING + RING / 8) {
        m_playing = false;                 // the mixer paused for seconds
        return;
    }
    if (from + span > written) {
        // It has run out: what there is, fading out.
        const double left = (double)(written - from - m_resampler.Taps()) / step;
        can = left > 0.0 ? std::min(frames, (uint32_t)left) : 0;
        span = can ? m_resampler.Span(m_pos - first, step, can) : 0;
        m_playing = false;
        m_ranOut = true;
        m_ranOutAt = written;
    }
    if (can) {
        Copy(m_span.data(), from, span);
        m_resampler.Run(m_span.data(), m_pos - first, step, stereo, can);
    }
    float peak = m_peak.load(std::memory_order_relaxed);
    for (uint32_t f = 0; f < can; f++) {
        float g = m_playing ? 1.0f : (float)(can - f) / can;
        if (m_fadeIn) {
            g *= 1.0f - (float)m_fadeIn-- / kFade;
        }
        stereo[2 * f] *= g;
        stereo[2 * f + 1] *= g;
        peak = std::max({ peak, std::fabs(stereo[2 * f]), std::fabs(stereo[2 * f + 1]) });
    }
    m_peak.store(peak, std::memory_order_relaxed);
    m_pos += can * step;
}
