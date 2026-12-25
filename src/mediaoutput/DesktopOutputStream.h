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

#include "AudioOutputStream.h"

#ifdef HAS_GSTREAMER

#include "DesktopAudioMixer.h"

// A slot's output stream on a desktop computer: its queue is one of the
// sources of DesktopAudioMixer, whose device's own timestamps say when each
// sample is heard and how fast the device really plays.
class DesktopOutputStream : public AudioOutputStream, private DesktopAudioMixer::Source {
public:
    explicit DesktopOutputStream(int slot);

private:
    bool OpenLocked(std::unique_lock<std::mutex>& lock) override;
    void CloseOutputLocked(const char* why) override;
    bool OutputReadyLocked(std::unique_lock<std::mutex>& lock, bool* ready) override;
    std::string NotReadyWhyLocked() override;
    bool CardWatchedLocked() override;
    bool DisciplineClock() override;
    int MeasureCardQueue(uint64_t nowMs) override;

    void MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) override;

    uint32_t m_device = 0;             // the mixer's device the clock follows
    uint32_t m_breaksSeen = 0;         // m_breaks when the clock was last held to it

    // The device's thread.
    int64_t m_nextHeardNs = 0;         // when what it takes next is heard, if nothing is lost
    uint32_t m_padFrames = 0;          // silence still to play first
    std::atomic<uint32_t> m_breaks{ 0 };  // times it didn't carry on from there
};

#endif
