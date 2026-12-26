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

// An audio output device of a desktop computer, as DesktopAudioMixer uses it.
// Includes no FPP headers: the macOS version is Objective-C++, which can't use
// the C++ precompiled header.

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class DesktopAudioDevice {
public:
    // The next `frames` frames, interleaved stereo, on the device's real-time
    // thread: no locks, no allocation.  `deviceNs` is when the first reaches
    // the device and `heardNs` when it is heard, both on CLOCK_MONOTONIC.
    using RenderFn = void (*)(void* ctx, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);

    // Stops it.  The RenderFn is not running, and won't, once this returns.
    virtual ~DesktopAudioDevice() = default;

    // The device with this id (DefaultId(), or one of DesktopAudioDevices()),
    // not playing yet.  Null, and why in *error, if it can't be used.
    static std::unique_ptr<DesktopAudioDevice> Open(const std::string& id, RenderFn render, void* ctx, std::string* error);
    // The computer's default output device; "" if there is none.
    static std::string DefaultId();
    // The connected device a saved id (an output group member's cardId) names,
    // as Open() wants it; "" while it isn't connected.  Ids for Open() can
    // change when a device is plugged in again, saved ones don't.
    static std::string FromSavedId(const std::string& saved);
    static std::string SavedId(const std::string& id);
    // Call `changed`, on any thread, when devices come or go, the default
    // changes, or an open device changes its format.  Set once.
    static void Watch(void (*changed)());

    // Start calling the RenderFn.
    virtual bool Start(std::string* error) = 0;

    virtual const std::string& Id() const = 0;
    virtual const std::string& Name() const = 0;
    virtual int Rate() const = 0;
    // Still connected and in the format it was opened with.  Also takes up a
    // change in the latency it reports.
    virtual bool StillGood() = 0;
    // How often it wasn't given its samples in time.
    virtual uint64_t Overloads() const = 0;
    // From handing a sample over to hearing it, as reported (for the log).
    virtual double LatencyMs() const = 0;
};

// An audio input device: a microphone, or a line in.
class DesktopAudioCapture {
public:
    // `frames` more of what it hears, interleaved stereo, on a thread of the
    // device's.  The last came in at `ns` (CLOCK_MONOTONIC).
    using CaptureFn = void (*)(void* ctx, const float* stereo, uint32_t frames, int rate, int64_t ns);

    // Stops it.  The CaptureFn is not running, and won't, once this returns.
    virtual ~DesktopAudioCapture() = default;

    // The device with this saved id, not started yet.  Null, and why in *error,
    // if it can't be used.
    static std::unique_ptr<DesktopAudioCapture> Open(const std::string& savedId, CaptureFn fn, void* ctx, std::string* error);
    // The connected ones: saved id and name, the computer's default first.
    static std::vector<std::pair<std::string, std::string>> List();

    virtual bool Start(std::string* error) = 0;
    virtual const std::string& Name() const = 0;
    virtual int Rate() const = 0;
    // Still connected and in the format it was opened with.
    virtual bool StillGood() = 0;
};
