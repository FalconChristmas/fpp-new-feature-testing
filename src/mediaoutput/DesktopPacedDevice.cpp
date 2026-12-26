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

#include "DesktopPacedDevice.h"

#include <chrono>
#include <ctime>

#include "common.h"

namespace {
int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}
}

DesktopPacedDevice::DesktopPacedDevice(const std::string& id, const std::string& name, int rate, uint32_t frames, RenderFn render, void* ctx) :
    m_id(id), m_name(name), m_rate(rate), m_frames(frames), m_render(render), m_ctx(ctx) {
}

bool DesktopPacedDevice::Start(std::string*) {
    m_thread = std::thread([this] {
        SetThreadName("FPP-AudioPaced");
        std::vector<float> block((size_t)m_frames * 2);
        int64_t start = MonoNs(), blocks = 0;
        auto at = [&](int64_t n) { return start + (int64_t)((double)n * m_frames * 1e9 / m_rate); };
        while (!m_stop) {
            // Its first frame goes when the block before it has.
            m_render(m_ctx, block.data(), m_frames, at(blocks + 1), at(blocks + 1));
            Send(block.data(), m_frames);
            blocks++;
            int64_t wait = at(blocks) - MonoNs();
            if (wait > 0) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
            } else if (wait < -500000000) {
                start = MonoNs();  // the computer slept
                blocks = 0;
            }
        }
    });
    return true;
}

void DesktopPacedDevice::Stop() {
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}
