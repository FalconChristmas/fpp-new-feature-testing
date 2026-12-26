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

// DesktopAudioDevice for macOS.  Plays through the device's own IOProc, whose
// timestamps are the device clock's: when each block's first frame goes to the
// device, to well under a tenth of a millisecond.

#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#import <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "DesktopAudioDevice.h"

namespace {
// Small enough that a feed's lead covers it many times over, large enough not
// to wake the computer more than it has to.
constexpr UInt32 kBufferFrames = 512;
constexpr UInt32 kMaxFrames = 8192;

std::atomic<void (*)()> s_onChange{ nullptr };

AudioObjectPropertyAddress Address(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
    return { sel, scope, kAudioObjectPropertyElementMain };
}

template <class T>
bool Get(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, T* v) {
    AudioObjectPropertyAddress a = Address(sel, scope);
    UInt32 size = sizeof(T);
    return AudioObjectGetPropertyData(obj, &a, 0, nullptr, &size, v) == noErr && size == sizeof(T);
}

std::vector<AudioStreamID> Streams(AudioDeviceID dev, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = Address(kAudioDevicePropertyStreams, scope);
    UInt32 size = 0;
    std::vector<AudioStreamID> ids;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) == noErr) {
        ids.resize(size / sizeof(AudioStreamID));
        if (ids.empty() || AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, ids.data()) != noErr) {
            size = 0;
        }
        ids.resize(std::min(ids.size(), (size_t)(size / sizeof(AudioStreamID))));
    }
    return ids;
}

std::vector<AudioStreamID> OutputStreams(AudioDeviceID dev) {
    return Streams(dev, kAudioObjectPropertyScopeOutput);
}

std::string TextOf(AudioObjectID obj, AudioObjectPropertySelector sel) {
    CFStringRef text = nullptr;
    if (!Get(obj, sel, kAudioObjectPropertyScopeGlobal, &text) || !text) {
        return "";
    }
    return [(__bridge_transfer NSString*)text UTF8String] ?: "";
}

AudioDeviceID FromUID(const std::string& saved) {
    CFStringRef uid = (__bridge CFStringRef)[NSString stringWithUTF8String:saved.c_str()];
    AudioDeviceID dev = kAudioObjectUnknown;
    AudioObjectPropertyAddress a = Address(kAudioHardwarePropertyTranslateUIDToDevice);
    UInt32 size = sizeof(dev);
    if (!uid || AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof(uid), &uid, &size, &dev) != noErr) {
        return kAudioObjectUnknown;
    }
    return dev;
}

const double s_tickNs = [] {
    mach_timebase_info_data_t t;
    mach_timebase_info(&t);
    return (double)t.numer / t.denom;
}();

// Host time doesn't run while the computer sleeps; CLOCK_MONOTONIC, which FPP
// times everything by, does.
int64_t MonoNs(UInt64 hostTime) {
    int64_t toMono = (int64_t)clock_gettime_nsec_np(CLOCK_MONOTONIC) - (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return (int64_t)((double)hostTime * s_tickNs) + toMono;
}

OSStatus PropertyChanged(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void*) {
    if (auto fn = s_onChange.load()) {
        fn();
    }
    return noErr;
}

class CoreAudioDevice : public DesktopAudioDevice {
public:
    CoreAudioDevice(AudioDeviceID dev, const std::string& id, RenderFn render, void* ctx) :
        m_dev(dev), m_id(id), m_render(render), m_ctx(ctx), m_stereo(kMaxFrames * 2) {
    }
    ~CoreAudioDevice() override {
        AudioObjectPropertyAddress over = Address(kAudioDeviceProcessorOverload);
        if (m_proc) {
            m_stopping = true;
            AudioDeviceStop(m_dev, m_proc);
            AudioDeviceDestroyIOProcID(m_dev, m_proc);
            AudioObjectRemovePropertyListener(m_dev, &over, Overloaded, this);
            for (auto sel : { kAudioDevicePropertyNominalSampleRate, kAudioDevicePropertyDeviceIsAlive }) {
                AudioObjectPropertyAddress a = Address(sel);
                AudioObjectRemovePropertyListener(m_dev, &a, PropertyChanged, nullptr);
            }
        }
        // Neither call promises that one already running has finished.
        while (m_running) {
            usleep(100);
        }
    }

    bool Prepare(std::string* error) {
        m_name = TextOf(m_dev, kAudioObjectPropertyName);
        Float64 rate = 0;
        std::vector<AudioStreamID> streams = OutputStreams(m_dev);
        if (streams.empty() || !Get(m_dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate) ||
            rate < 8000 || rate > 384000) {
            *error = "it is not connected";
            return false;
        }
        AudioStreamBasicDescription f = {};
        if (!Get(streams[0], kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, &f) ||
            f.mFormatID != kAudioFormatLinearPCM || !(f.mFormatFlags & kAudioFormatFlagIsFloat) || f.mBitsPerChannel != 32) {
            *error = "it takes no plain audio";
            return false;
        }
        m_rate = (int)rate;
        // Which of its channels are left and right (counted from 1).
        UInt32 pair[2] = { 1, 2 };
        if (Get(m_dev, kAudioDevicePropertyPreferredChannelsForStereo, kAudioObjectPropertyScopeOutput, &pair) && pair[0] && pair[1]) {
            m_left = pair[0] - 1;
            m_right = pair[1] - 1;
        }
        UInt32 frames = kBufferFrames;
        AudioValueRange range = {};
        if (Get(m_dev, kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal, &range) && range.mMaximum >= 1) {
            frames = (UInt32)std::clamp<double>(frames, range.mMinimum, range.mMaximum);
        }
        // This program's own; other programs' stay as they are.
        AudioObjectPropertyAddress a = Address(kAudioDevicePropertyBufferFrameSize);
        AudioObjectSetPropertyData(m_dev, &a, 0, nullptr, sizeof(frames), &frames);
        ReadLatency();
        return true;
    }

    bool Start(std::string* error) override {
        OSStatus e = AudioDeviceCreateIOProcID(m_dev, Proc, this, &m_proc);
        if (e == noErr) {
            AudioObjectPropertyAddress over = Address(kAudioDeviceProcessorOverload);
            AudioObjectAddPropertyListener(m_dev, &over, Overloaded, this);
            for (auto sel : { kAudioDevicePropertyNominalSampleRate, kAudioDevicePropertyDeviceIsAlive }) {
                AudioObjectPropertyAddress a = Address(sel);
                AudioObjectAddPropertyListener(m_dev, &a, PropertyChanged, nullptr);
            }
            e = AudioDeviceStart(m_dev, m_proc);
        } else {
            m_proc = nullptr;
        }
        if (e != noErr) {
            *error = "it could not be started, error " + std::to_string((int)e);
        }
        return e == noErr;
    }

    const std::string& Id() const override { return m_id; }
    const std::string& Name() const override { return m_name; }
    int Rate() const override { return m_rate; }
    uint64_t Overloads() const override { return m_overloads; }
    double LatencyMs() const override { return m_latencyNs / 1e6; }

    bool StillGood() override {
        UInt32 alive = 0;
        Float64 rate = 0;
        if (!Get(m_dev, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, &alive) || !alive ||
            !Get(m_dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate) || (int)rate != m_rate) {
            return false;
        }
        ReadLatency();
        return true;
    }

private:
    // What the IOProc's own time leaves out: the device's and the stream's.
    void ReadLatency() {
        UInt32 device = 0, stream = 0;
        Get(m_dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, &device);
        std::vector<AudioStreamID> streams = OutputStreams(m_dev);
        if (!streams.empty()) {
            Get(streams[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, &stream);
        }
        m_latencyNs = (int64_t)(((double)device + stream) * 1e9 / m_rate);
    }

    static OSStatus Overloaded(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* self) {
        static_cast<CoreAudioDevice*>(self)->m_overloads++;
        return noErr;
    }

    static OSStatus Proc(AudioObjectID, const AudioTimeStamp*, const AudioBufferList*, const AudioTimeStamp*,
                         AudioBufferList* out, const AudioTimeStamp* when, void* ctx) {
        CoreAudioDevice* self = static_cast<CoreAudioDevice*>(ctx);
        self->m_running = true;
        if (!self->m_stopping) {
            self->Fill(out, when);
        }
        self->m_running = false;
        return noErr;
    }

    void Fill(AudioBufferList* out, const AudioTimeStamp* when) {
        if (!out->mNumberBuffers || !out->mBuffers[0].mNumberChannels) {
            return;
        }
        UInt32 frames = out->mBuffers[0].mDataByteSize / sizeof(float) / out->mBuffers[0].mNumberChannels;
        frames = std::min(frames, kMaxFrames);
        int64_t deviceNs = MonoNs(when->mHostTime);
        m_render(m_ctx, m_stereo.data(), frames, deviceNs, deviceNs + m_latencyNs);
        // The channels are spread over the buffers in order.
        UInt32 channels = 0;
        for (UInt32 b = 0; b < out->mNumberBuffers; b++) {
            channels += out->mBuffers[b].mNumberChannels;
        }
        UInt32 first = 0;
        for (UInt32 b = 0; b < out->mNumberBuffers; b++) {
            AudioBuffer& buf = out->mBuffers[b];
            float* p = static_cast<float*>(buf.mData);
            if (!p || !buf.mNumberChannels) {
                continue;
            }
            std::memset(p, 0, buf.mDataByteSize);
            UInt32 n = std::min(frames, (UInt32)(buf.mDataByteSize / sizeof(float) / buf.mNumberChannels));
            if (channels == 1) {
                for (UInt32 i = 0; i < n; i++) {
                    p[i] = 0.5f * (m_stereo[2 * i] + m_stereo[2 * i + 1]);
                }
                return;
            }
            const UInt32 to[2] = { m_left, m_right };
            for (int side = 0; side < 2; side++) {
                if (to[side] >= first && to[side] < first + buf.mNumberChannels) {
                    float* q = p + (to[side] - first);
                    for (UInt32 i = 0; i < n; i++) {
                        q[(size_t)i * buf.mNumberChannels] = m_stereo[2 * i + side];
                    }
                }
            }
            first += buf.mNumberChannels;
        }
    }

    const AudioDeviceID m_dev;
    const std::string m_id;
    const RenderFn m_render;
    void* const m_ctx;
    std::string m_name;
    int m_rate = 0;
    UInt32 m_left = 0, m_right = 1;
    AudioDeviceIOProcID m_proc = nullptr;
    std::vector<float> m_stereo;
    std::atomic<int64_t> m_latencyNs{ 0 };
    std::atomic<uint64_t> m_overloads{ 0 };
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopping{ false };
};

class CoreAudioCapture : public DesktopAudioCapture {
public:
    CoreAudioCapture(AudioDeviceID dev, CaptureFn fn, void* ctx) :
        m_dev(dev), m_fn(fn), m_ctx(ctx), m_stereo(kMaxFrames * 2) {
    }
    ~CoreAudioCapture() override {
        if (m_proc) {
            m_stopping = true;
            AudioDeviceStop(m_dev, m_proc);
            AudioDeviceDestroyIOProcID(m_dev, m_proc);
        }
        while (m_running) {
            usleep(100);
        }
    }

    bool Prepare(std::string* error) {
        m_name = TextOf(m_dev, kAudioObjectPropertyName);
        Float64 rate = 0;
        std::vector<AudioStreamID> streams = Streams(m_dev, kAudioObjectPropertyScopeInput);
        AudioStreamBasicDescription f = {};
        if (streams.empty() || !Get(m_dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate) ||
            rate < 8000 || rate > 384000 || !Get(streams[0], kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, &f) ||
            f.mFormatID != kAudioFormatLinearPCM || !(f.mFormatFlags & kAudioFormatFlagIsFloat) || f.mBitsPerChannel != 32) {
            *error = "it gives no plain audio";
            return false;
        }
        m_rate = (int)rate;
        return true;
    }

    bool Start(std::string* error) override {
        OSStatus e = AudioDeviceCreateIOProcID(m_dev, Proc, this, &m_proc);
        if (e == noErr) {
            e = AudioDeviceStart(m_dev, m_proc);
        } else {
            m_proc = nullptr;
        }
        if (e != noErr) {
            *error = "it could not be started, error " + std::to_string((int)e);
        }
        return e == noErr;
    }

    const std::string& Name() const override { return m_name; }
    int Rate() const override { return m_rate; }
    bool StillGood() override {
        UInt32 alive = 0;
        Float64 rate = 0;
        return Get(m_dev, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, &alive) && alive &&
               Get(m_dev, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, &rate) && (int)rate == m_rate;
    }

private:
    static OSStatus Proc(AudioObjectID, const AudioTimeStamp*, const AudioBufferList* in, const AudioTimeStamp* when,
                         AudioBufferList*, const AudioTimeStamp*, void* ctx) {
        CoreAudioCapture* self = static_cast<CoreAudioCapture*>(ctx);
        self->m_running = true;
        if (!self->m_stopping) {
            self->Take(in, when);
        }
        self->m_running = false;
        return noErr;
    }

    // Its first two channels, or the one it has on both sides.
    void Take(const AudioBufferList* in, const AudioTimeStamp* when) {
        const float* side[2] = { nullptr, nullptr };
        UInt32 stride[2] = { 1, 1 }, frames = kMaxFrames;
        int found = 0;
        for (UInt32 b = 0; b < in->mNumberBuffers && found < 2; b++) {
            const AudioBuffer& buf = in->mBuffers[b];
            if (!buf.mData || !buf.mNumberChannels) {
                continue;
            }
            frames = std::min(frames, (UInt32)(buf.mDataByteSize / sizeof(float) / buf.mNumberChannels));
            for (UInt32 c = 0; c < buf.mNumberChannels && found < 2; c++, found++) {
                side[found] = static_cast<const float*>(buf.mData) + c;
                stride[found] = buf.mNumberChannels;
            }
        }
        if (!found || !frames) {
            return;
        }
        if (found == 1) {
            side[1] = side[0];
            stride[1] = stride[0];
        }
        for (UInt32 i = 0; i < frames; i++) {
            m_stereo[2 * i] = side[0][(size_t)i * stride[0]];
            m_stereo[2 * i + 1] = side[1][(size_t)i * stride[1]];
        }
        m_fn(m_ctx, m_stereo.data(), frames, m_rate, MonoNs(when->mHostTime) + (int64_t)(frames * 1e9 / m_rate));
    }

    const AudioDeviceID m_dev;
    const CaptureFn m_fn;
    void* const m_ctx;
    std::string m_name;
    int m_rate = 0;
    AudioDeviceIOProcID m_proc = nullptr;
    std::vector<float> m_stereo;
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopping{ false };
};
}

std::unique_ptr<DesktopAudioCapture> DesktopAudioCapture::Open(const std::string& savedId, CaptureFn fn, void* ctx, std::string* error) {
    @autoreleasepool {
        AudioDeviceID dev = FromUID(savedId);
        if (dev == kAudioObjectUnknown) {
            *error = "it is not connected";
            return nullptr;
        }
        // macOS asks the first time the device runs.  Refused, the device runs
        // all the same, and is silent.
        const AVAuthorizationStatus may = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
        if (may == AVAuthorizationStatusDenied || may == AVAuthorizationStatusRestricted) {
            *error = "macOS doesn't let FPP use the microphone (System Settings, Privacy & Security, Microphone)";
            return nullptr;
        }
        auto c = std::make_unique<CoreAudioCapture>(dev, fn, ctx);
        if (!c->Prepare(error)) {
            return nullptr;
        }
        return c;
    }
}

std::vector<std::pair<std::string, std::string>> DesktopAudioCapture::List() {
    std::vector<std::pair<std::string, std::string>> all;
    @autoreleasepool {
        AudioObjectPropertyAddress a = Address(kAudioHardwarePropertyDevices);
        UInt32 size = 0;
        if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &a, 0, nullptr, &size) != noErr || !size) {
            return all;
        }
        std::vector<AudioDeviceID> devs(size / sizeof(AudioDeviceID));
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, devs.data()) != noErr) {
            return all;
        }
        devs.resize(size / sizeof(AudioDeviceID));
        AudioDeviceID standard = kAudioObjectUnknown;
        Get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, &standard);
        for (AudioDeviceID dev : devs) {
            UInt32 hidden = 0;
            Get(dev, kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal, &hidden);
            std::string uid = TextOf(dev, kAudioDevicePropertyDeviceUID);
            if (hidden || uid.empty() || Streams(dev, kAudioObjectPropertyScopeInput).empty()) {
                continue;
            }
            all.insert(dev == standard ? all.begin() : all.end(), { uid, TextOf(dev, kAudioObjectPropertyName) });
        }
    }
    return all;
}

std::unique_ptr<DesktopAudioDevice> DesktopAudioDevice::Open(const std::string& id, RenderFn render, void* ctx, std::string* error) {
    @autoreleasepool {
        AudioDeviceID dev = (AudioDeviceID)strtoul(id.c_str(), nullptr, 10);
        if (dev == kAudioObjectUnknown) {
            *error = "there is no such device";
            return nullptr;
        }
        auto d = std::make_unique<CoreAudioDevice>(dev, id, render, ctx);
        if (!d->Prepare(error)) {
            return nullptr;
        }
        return d;
    }
}

std::string DesktopAudioDevice::DefaultId() {
    AudioDeviceID dev = kAudioObjectUnknown;
    if (!Get(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, &dev) ||
        dev == kAudioObjectUnknown) {
        return "";
    }
    return std::to_string(dev);
}

std::string DesktopAudioDevice::FromSavedId(const std::string& saved) {
    @autoreleasepool {
        AudioDeviceID dev = FromUID(saved);
        if (dev == kAudioObjectUnknown || OutputStreams(dev).empty()) {
            return "";
        }
        return std::to_string(dev);
    }
}

std::string DesktopAudioDevice::SavedId(const std::string& id) {
    @autoreleasepool {
        return TextOf((AudioDeviceID)strtoul(id.c_str(), nullptr, 10), kAudioDevicePropertyDeviceUID);
    }
}

void DesktopAudioDevice::Watch(void (*changed)()) {
    if (s_onChange.exchange(changed)) {
        return;
    }
    // Notifications on a thread of CoreAudio's own rather than fppd's main
    // run loop, which only turns while fppd shows a window.
    CFRunLoopRef none = nullptr;
    AudioObjectPropertyAddress loop = Address(kAudioHardwarePropertyRunLoop);
    AudioObjectSetPropertyData(kAudioObjectSystemObject, &loop, 0, nullptr, sizeof(none), &none);
    for (auto sel : { kAudioHardwarePropertyDevices, kAudioHardwarePropertyDefaultOutputDevice }) {
        AudioObjectPropertyAddress a = Address(sel);
        AudioObjectAddPropertyListener(kAudioObjectSystemObject, &a, PropertyChanged, nullptr);
    }
}
