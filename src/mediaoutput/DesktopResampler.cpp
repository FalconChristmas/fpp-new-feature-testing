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

#include "DesktopResampler.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr int kTaps = 32;
constexpr int kPhases = 256;
constexpr double kBeta = 8.0;
}

void DesktopResampler::Prepare(double speed) {
    m_taps = kTaps * (int)std::ceil(std::max(1.0, speed));
    const int taps = m_taps, half = taps / 2;
    // What the slower side can't carry has to go, or it folds back.
    const double cutoff = std::min(1.0, 1.0 / speed);
    auto bessel0 = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; k++) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    m_table.assign((size_t)(kPhases + 1) * taps, 0.0f);
    std::vector<double> row(taps);
    for (int ph = 0; ph <= kPhases; ph++) {
        double frac = (double)ph / kPhases, sum = 0.0;
        for (int k = 0; k < taps; k++) {
            // Tap k reads frame i + k - (half - 1).
            double x = (double)(k - (half - 1)) - frac;
            double a = M_PI * x * cutoff;
            double r = x / half;
            double w = std::fabs(r) >= 1.0 ? 0.0 : bessel0(kBeta * std::sqrt(1.0 - r * r)) / bessel0(kBeta);
            row[k] = (x == 0.0 ? 1.0 : std::sin(a) / a) * w;
            sum += row[k];
        }
        for (int k = 0; k < taps; k++) {
            m_table[(size_t)ph * taps + k] = (float)(row[k] / sum);
        }
    }
}

void DesktopResampler::Run(const float* in, double phase, double step, float* out, uint32_t frames) const {
    const int taps = m_taps;
    for (uint32_t f = 0; f < frames; f++) {
        double p = phase + f * step;
        uint32_t i = (uint32_t)p;
        double at = (p - i) * kPhases;
        int ph = std::min((int)at, kPhases - 1);
        float fr = (float)(at - ph);
        const float* c0 = m_table.data() + (size_t)ph * taps;
        const float* c1 = c0 + taps;
        const float* y = in + (size_t)i * 2;
        float l = 0.0f, r = 0.0f;
        for (int k = 0; k < taps; k++) {
            float c = c0[k] + fr * (c1[k] - c0[k]);
            l += c * y[2 * k];
            r += c * y[2 * k + 1];
        }
        out[2 * f] = l;
        out[2 * f + 1] = r;
    }
}
