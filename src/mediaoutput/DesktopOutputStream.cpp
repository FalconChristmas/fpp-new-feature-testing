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

#include "DesktopOutputStream.h"

#ifdef HAS_GSTREAMER

#include <algorithm>
#include <climits>
#include <cstring>
#include <ctime>

#include "log.h"

namespace {
// How often the clock is held to the device.
constexpr int kClockSampleMs = 250;
// The device takes a block every ~10 ms; with none for this long it stopped.
constexpr int64_t kStoppedNs = 200000000;
// The device's times carry on from one block to the next, give or take this.
constexpr int64_t kBreakNs = 5000000;
}

DesktopOutputStream::DesktopOutputStream(int slot) :
    AudioOutputStream(slot) {
}

bool DesktopOutputStream::OpenLocked(std::unique_lock<std::mutex>& lock) {
    std::string target = m_wantTarget;
    // Opening a device can take a while (Bluetooth: seconds), and the feed
    // and the playlist thread need the lock.
    lock.unlock();
    GStreamerOutput::EnsureGStreamerInit();
    DesktopAudioMixer::Instance().Start();
    lock.lock();
    PrepareQueueLocked(DesktopAudioMixer::RATE);
    ResetClockSyncLocked();
    m_streamOpen = true;
    OpenedLocked(target);
    m_nextHeardNs = 0;
    m_padFrames = 0;
    DesktopAudioMixer::Instance().AddSource(m_slot, this);
    return true;
}

void DesktopOutputStream::CloseOutputLocked(const char* why) {
    if (m_streamOpen) {
        LogDebug(VB_MEDIAOUT, "Audio output stream %d closing (%s)\n", m_slot, why);
    }
    // The mixer closes the device itself once no slot uses it.
    DesktopAudioMixer::Instance().RemoveSource(m_slot);
}

bool DesktopOutputStream::OutputReadyLocked(std::unique_lock<std::mutex>&, bool* ready) {
    *ready = m_cycleCount.load(std::memory_order_acquire) > 0;
    return true;
}

std::string DesktopOutputStream::NotReadyWhyLocked() {
    return "the device takes no samples";
}

bool DesktopOutputStream::CardWatchedLocked() {
    return m_syncAnchored;
}

int DesktopOutputStream::MeasureCardQueue(uint64_t) {
    // The device's timestamps already allow for its queue.
    return INT_MAX;
}

void DesktopOutputStream::MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    constexpr int64_t kRate = DesktopAudioMixer::RATE;
    if (m_nextHeardNs != 0) {
        // Another device took over, or this one stalled.  The feed kept its
        // pace, so the sound stays with the show by passing over just what
        // would have been heard meanwhile -- or waiting, for a device that is
        // heard sooner.  Dropping the whole queue instead would play what
        // comes next early, with nothing in hand.
        int64_t lost = heardNs + (int64_t)m_padFrames * 1000000000LL / kRate - m_nextHeardNs;
        if (lost > kBreakNs) {
            uint64_t skip = (uint64_t)(lost * kRate / 1000000000LL);
            uint32_t unwait = (uint32_t)std::min<uint64_t>(skip, m_padFrames);
            m_padFrames -= unwait;
            SkipQueued(skip - unwait);
            m_breaks.fetch_add(1, std::memory_order_relaxed);
        } else if (lost < -kBreakNs) {
            m_padFrames += (uint32_t)(-lost * kRate / 1000000000LL);
            m_breaks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    uint32_t pad = std::min(m_padFrames, frames);
    m_padFrames -= pad;
    std::memset(stereo, 0, (size_t)pad * 2 * sizeof(float));
    int64_t later = (int64_t)pad * 1000000000LL / kRate;
    Pull(stereo + (size_t)pad * 2, frames - pad, heardNs + later, deviceNs + later);
    // Whose time it is that the next block's first queued frame is due.
    m_nextHeardNs = heardNs + (int64_t)(frames + m_padFrames) * 1000000000LL / kRate;
}

bool DesktopOutputStream::DisciplineClock() {
    // Called on every pass of the worker, with no lock held.
    DesktopAudioMixer& mixer = DesktopAudioMixer::Instance();
    mixer.Service();

    std::unique_lock<std::mutex> lock(m_lock);
    if (!m_clock || m_state != State::Ready) {
        ResetClockSyncLocked();
        return false;
    }
    if (m_syncAnchored && gst_clock_get_internal_time(m_clock) - m_syncLastInt < (GstClockTime)kClockSampleMs * GST_MSECOND) {
        return false;
    }
    DesktopAudioMixer::Position at;
    bool running = mixer.GetPosition(&at);
    GstClockTime before = gst_clock_get_internal_time(m_clock);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    GstClockTime internal = before + (gst_clock_get_internal_time(m_clock) - before) / 2;
    int64_t sinceNs = (int64_t)ts.tv_sec * GST_SECOND + ts.tv_nsec - at.ns;
    if (!running || sinceNs > kStoppedNs) {
        // MixPull() makes up for it once it runs again.
        ResetClockSyncLocked();
        return false;
    }
    bool changed = at.device != m_device;
    if (changed) {
        // What was learnt about the last device's pace doesn't apply.
        m_device = at.device;
        m_clockRate = 1.0;
    }
    int64_t frame = at.frame + sinceNs * DesktopAudioMixer::RATE / (int64_t)GST_SECOND;
    uint32_t breaks = m_breaks.load(std::memory_order_relaxed);
    bool broke = breaks != m_breaksSeen;
    m_breaksSeen = breaks;
    // MixPull() has already made up for a break: nothing to flush.
    return FollowCardLocked(internal, frame, DesktopAudioMixer::RATE, changed || broke, true, false);
}

#endif
