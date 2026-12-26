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
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "DesktopAudioDevice.h"

// An output with no sound card behind it: takes its samples at the pace of the
// system clock, on a thread of its own, and hands them on.
class DesktopPacedDevice : public DesktopAudioDevice {
public:
    DesktopPacedDevice(const std::string& id, const std::string& name, int rate, uint32_t frames, RenderFn render, void* ctx);
    // A derived class's own destructor calls Stop() first.
    ~DesktopPacedDevice() override { Stop(); }

    bool Start(std::string* error) override;
    const std::string& Id() const override { return m_id; }
    const std::string& Name() const override { return m_name; }
    int Rate() const override { return m_rate; }
    bool StillGood() override { return true; }
    uint64_t Overloads() const override { return 0; }
    double LatencyMs() const override { return 0.0; }

protected:
    void Stop();
    // The next block, on the device's thread.
    virtual void Send(const float* stereo, uint32_t frames) = 0;

private:
    const std::string m_id;
    const std::string m_name;
    const int m_rate;
    const uint32_t m_frames;
    const RenderFn m_render;
    void* const m_ctx;
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
};
