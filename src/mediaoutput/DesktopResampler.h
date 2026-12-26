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
#include <vector>

// Stereo sound at another speed: a Kaiser-windowed sinc this many frames long
// (longer by as much as the speed is above 1), between fixed phases of which it
// interpolates.
class DesktopResampler {
public:
    // For about `speed` frames in per frame out.
    void Prepare(double speed);
    int Taps() const { return m_taps; }
    // Frames of input that Run() reads before the one a frame out is at.
    int Before() const { return m_taps / 2 - 1; }
    // How many it reads for `frames` out, `phase` (0..1) being where the first is.
    int64_t Span(double phase, double step, uint32_t frames) const {
        return (int64_t)(phase + (frames - 1) * step) + m_taps;
    }
    // in[0] is the frame Before() the first one's.
    void Run(const float* in, double phase, double step, float* out, uint32_t frames) const;

private:
    int m_taps = 0;
    std::vector<float> m_table;
};
