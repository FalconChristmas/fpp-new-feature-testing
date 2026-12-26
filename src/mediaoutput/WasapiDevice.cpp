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

// DesktopAudioDevice for Windows.  Plays through WASAPI's shared mode, along
// with the computer's other programs, on a thread of its own that Windows
// wakes for each period.  IAudioClock says how much of the stream has been
// played and when, from which each block's time follows.

#include "../win32/include/fpp_posix.h"

// mmreg.h's video part needs GDI's types, which fpp_posix.h leaves out.
#define NOBITMAP
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <wrl/client.h>

#include "DesktopAudioDevice.h"

using Microsoft::WRL::ComPtr;

namespace {
std::atomic<void (*)()> s_onChange{ nullptr };

void Changed() {
    if (auto fn = s_onChange.load()) {
        fn();
    }
}

std::string Utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    if (!s.empty()) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    }
    return s;
}

std::wstring Wide(const std::string& u) {
    int n = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, 0);
    if (!w.empty()) {
        MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, w.data(), n);
    }
    return w;
}

ComPtr<IMMDeviceEnumerator> Enumerator() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // per thread; harmless again
    ComPtr<IMMDeviceEnumerator> devices;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices));
    return devices;
}

std::string Failed(const char* what, HRESULT hr) {
    char buf[96];
    snprintf(buf, sizeof(buf), "%s, error 0x%08lx", what, (unsigned long)hr);
    return buf;
}

// QueryPerformanceCounter, which CLOCK_MONOTONIC is here, in nanoseconds.
int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

std::string NameOf(IMMDevice* device) {
    std::string found;
    ComPtr<IPropertyStore> properties;
    PROPVARIANT name;
    PropVariantInit(&name);
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
        SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR) {
        found = Utf8(name.pwszVal);
    }
    PropVariantClear(&name);
    return found;
}

bool IsFloat(const WAVEFORMATEX* f) {
    return f->wBitsPerSample == 32 &&
           (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && IsEqualGUID(((const WAVEFORMATEXTENSIBLE*)f)->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)));
}

class WasapiDevice : public DesktopAudioDevice {
public:
    WasapiDevice(const std::string& id, RenderFn render, void* ctx) :
        m_id(id), m_render(render), m_ctx(ctx) {
    }
    ~WasapiDevice() override {
        m_stop = true;
        if (m_wake) {
            SetEvent(m_wake);
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_client) {
            m_client->Stop();
        }
        m_clock.Reset();
        m_out.Reset();
        m_client.Reset();
        if (m_wake) {
            CloseHandle(m_wake);
        }
    }

    bool Prepare(std::string* error) {
        ComPtr<IMMDeviceEnumerator> devices = Enumerator();
        ComPtr<IMMDevice> device;
        if (!devices || FAILED(devices->GetDevice(Wide(m_id).c_str(), &device))) {
            *error = "it is not connected";
            return false;
        }
        m_name = NameOf(device.Get());

        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)m_client.GetAddressOf());
        if (FAILED(hr)) {
            *error = Failed("it can't be used", hr);
            return false;
        }
        WAVEFORMATEX* f = nullptr;
        hr = m_client->GetMixFormat(&f);
        if (FAILED(hr)) {
            *error = Failed("it has no format", hr);
            return false;
        }
        m_rate = (int)f->nSamplesPerSec;
        // Front left and right come first, whatever others there are.
        m_channels = f->nChannels;
        if (!IsFloat(f) || !m_channels || m_rate < 8000 || m_rate > 384000) {
            *error = "it takes no plain audio";
            CoTaskMemFree(f);
            return false;
        }
        hr = m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, f, nullptr);
        CoTaskMemFree(f);
        if (SUCCEEDED(hr)) {
            hr = m_client->GetBufferSize(&m_bufferFrames);
        }
        if (SUCCEEDED(hr)) {
            hr = m_client->GetService(IID_PPV_ARGS(&m_out));
        }
        if (SUCCEEDED(hr)) {
            hr = m_client->GetService(IID_PPV_ARGS(&m_clock));
        }
        if (SUCCEEDED(hr)) {
            hr = m_clock->GetFrequency(&m_clockFreq);
        }
        m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (SUCCEEDED(hr)) {
            hr = m_client->SetEventHandle(m_wake);
        }
        if (FAILED(hr) || !m_clockFreq) {
            *error = Failed("it could not be opened", hr);
            return false;
        }
        // A call or a chat on this computer doesn't turn the show down.
        ComPtr<IAudioSessionControl> session;
        ComPtr<IAudioSessionControl2> session2;
        if (SUCCEEDED(m_client->GetService(IID_PPV_ARGS(&session))) && SUCCEEDED(session.As(&session2))) {
            session2->SetDuckingPreference(TRUE);
        }
        m_stereo.resize((size_t)m_bufferFrames * 2);
        return true;
    }

    bool Start(std::string* error) override {
        HRESULT hr = Write(m_bufferFrames, false);
        if (SUCCEEDED(hr)) {
            hr = m_client->Start();
        }
        if (FAILED(hr)) {
            *error = Failed("it could not be started", hr);
            return false;
        }
        m_thread = std::thread([this] { Run(); });
        return true;
    }

    const std::string& Id() const override { return m_id; }
    const std::string& Name() const override { return m_name; }
    int Rate() const override { return m_rate; }
    // Unplugged, disabled, or given another format: WASAPI ends the stream.
    bool StillGood() override { return !m_failed; }
    uint64_t Overloads() const override { return m_overloads; }
    double LatencyMs() const override { return m_bufferFrames * 1000.0 / m_rate; }

private:
    void Run() {
        SetThreadDescription(GetCurrentThread(), L"FPP-Audio");
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        while (!m_stop) {
            // Some drivers just stop signalling when their device goes.
            DWORD w = WaitForSingleObject(m_wake, 500);
            if (m_stop) {
                break;
            }
            UINT32 queued = 0;
            HRESULT hr = m_client->GetCurrentPadding(&queued);
            if (SUCCEEDED(hr) && w == WAIT_OBJECT_0 && queued < m_bufferFrames) {
                bool timed = ReadClock();
                if (!queued && timed) {
                    m_overloads++;
                }
                hr = Write(m_bufferFrames - queued, timed);
            }
            if (FAILED(hr)) {
                m_failed = true;
                Changed();
                break;
            }
        }
        if (mm) {
            AvRevertMmThreadCharacteristics(mm);
        }
        CoUninitialize();
    }

    // When the stream's frame 0 was heard, going by where it is now.  False
    // until it has begun to move.
    bool ReadClock() {
        UINT64 pos = 0, at = 0; // `at` in 100ns
        if (FAILED(m_clock->GetPosition(&pos, &at)) || !pos) {
            return m_haveStart;
        }
        double start = (double)at * 100.0 - (double)pos * 1e9 / (double)m_clockFreq;
        // Each reading is off by up to half a millisecond either way.  Further
        // out than that, the device really has stopped for a while.
        double off = start - m_startNs;
        if (!m_haveStart || std::fabs(off) > 3e6) {
            m_startNs = start;
            m_haveStart = true;
        } else {
            m_startNs += off * 0.05;
        }
        return true;
    }

    // Hand over the next `frames` frames; silence until there is a clock to
    // tell when they will be heard.
    HRESULT Write(UINT32 frames, bool timed) {
        BYTE* data = nullptr;
        HRESULT hr = m_out->GetBuffer(frames, &data);
        if (FAILED(hr)) {
            return hr;
        }
        DWORD flags = AUDCLNT_BUFFERFLAGS_SILENT;
        if (timed) {
            flags = 0;
            int64_t ns = (int64_t)(m_startNs + (double)m_written * 1e9 / m_rate);
            m_render(m_ctx, m_stereo.data(), frames, ns, ns);
            float* out = reinterpret_cast<float*>(data);
            if (m_channels == 1) {
                for (UINT32 i = 0; i < frames; i++) {
                    out[i] = 0.5f * (m_stereo[2 * i] + m_stereo[2 * i + 1]);
                }
            } else {
                std::memset(out, 0, (size_t)frames * m_channels * sizeof(float));
                for (UINT32 i = 0; i < frames; i++) {
                    out[(size_t)i * m_channels] = m_stereo[2 * i];
                    out[(size_t)i * m_channels + 1] = m_stereo[2 * i + 1];
                }
            }
        }
        m_written += frames;
        return m_out->ReleaseBuffer(frames, flags);
    }

    const std::string m_id;
    const RenderFn m_render;
    void* const m_ctx;
    std::string m_name;
    int m_rate = 0;
    UINT32 m_channels = 0;
    UINT32 m_bufferFrames = 0;
    UINT64 m_clockFreq = 0;
    ComPtr<IAudioClient> m_client;
    ComPtr<IAudioRenderClient> m_out;
    ComPtr<IAudioClock> m_clock;
    HANDLE m_wake = nullptr;
    std::thread m_thread;

    // The thread's (Start()'s before that runs).
    std::vector<float> m_stereo;
    uint64_t m_written = 0;
    double m_startNs = 0.0;
    bool m_haveStart = false;

    std::atomic<uint64_t> m_overloads{ 0 };
    std::atomic<bool> m_failed{ false };
    std::atomic<bool> m_stop{ false };
};

class WasapiCapture : public DesktopAudioCapture {
public:
    WasapiCapture(CaptureFn fn, void* ctx) :
        m_fn(fn), m_ctx(ctx) {
    }
    ~WasapiCapture() override {
        m_stop = true;
        if (m_wake) {
            SetEvent(m_wake);
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_client) {
            m_client->Stop();
        }
        m_in.Reset();
        m_client.Reset();
        if (m_wake) {
            CloseHandle(m_wake);
        }
    }

    bool Prepare(const std::string& id, std::string* error) {
        ComPtr<IMMDeviceEnumerator> devices = Enumerator();
        ComPtr<IMMDevice> device;
        DWORD state = 0;
        if (!devices || FAILED(devices->GetDevice(Wide(id).c_str(), &device)) || FAILED(device->GetState(&state)) ||
            state != DEVICE_STATE_ACTIVE) {
            *error = "it is not connected";
            return false;
        }
        m_name = NameOf(device.Get());
        WAVEFORMATEX* f = nullptr;
        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)m_client.GetAddressOf());
        if (SUCCEEDED(hr)) {
            hr = m_client->GetMixFormat(&f);
        }
        if (FAILED(hr)) {
            // Also what the privacy settings' microphone switch leads to.
            *error = hr == E_ACCESSDENIED ? "Windows' privacy settings don't let programs use the microphone" : Failed("it can't be used", hr);
            return false;
        }
        m_rate = (int)f->nSamplesPerSec;
        m_channels = f->nChannels;
        const bool usable = IsFloat(f) && m_channels && m_rate >= 8000 && m_rate <= 384000;
        if (usable) {
            hr = m_client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, f, nullptr);
        }
        CoTaskMemFree(f);
        if (!usable) {
            *error = "it gives no plain audio";
            return false;
        }
        UINT32 frames = 0;
        if (SUCCEEDED(hr)) {
            hr = m_client->GetBufferSize(&frames);
        }
        if (SUCCEEDED(hr)) {
            hr = m_client->GetService(IID_PPV_ARGS(&m_in));
        }
        m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (SUCCEEDED(hr)) {
            hr = m_client->SetEventHandle(m_wake);
        }
        if (FAILED(hr)) {
            *error = hr == E_ACCESSDENIED ? "Windows' privacy settings don't let programs use the microphone" : Failed("it could not be opened", hr);
            return false;
        }
        m_stereo.resize((size_t)frames * 2);
        return true;
    }

    bool Start(std::string* error) override {
        HRESULT hr = m_client->Start();
        if (FAILED(hr)) {
            *error = Failed("it could not be started", hr);
            return false;
        }
        m_thread = std::thread([this] { Run(); });
        return true;
    }

    const std::string& Name() const override { return m_name; }
    int Rate() const override { return m_rate; }
    bool StillGood() override { return !m_failed; }

private:
    void Run() {
        SetThreadDescription(GetCurrentThread(), L"FPP-AudioIn");
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        while (!m_stop) {
            WaitForSingleObject(m_wake, 500);
            HRESULT hr = S_OK;
            while (!m_stop) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 at = 0;  // the first frame's, in 100ns
                hr = m_in->GetBuffer(&data, &frames, &flags, nullptr, &at);
                if (FAILED(hr) || hr == AUDCLNT_S_BUFFER_EMPTY) {
                    break;
                }
                Take(reinterpret_cast<const float*>(data), std::min(frames, (UINT32)(m_stereo.size() / 2)), flags, at);
                hr = m_in->ReleaseBuffer(frames);
                if (FAILED(hr)) {
                    break;
                }
            }
            if (FAILED(hr)) {
                m_failed = true;
                Changed();
                break;
            }
        }
        if (mm) {
            AvRevertMmThreadCharacteristics(mm);
        }
        CoUninitialize();
    }

    // Its first two channels, or the one it has on both sides.
    void Take(const float* in, UINT32 frames, DWORD flags, UINT64 at) {
        const UINT32 right = m_channels > 1 ? 1 : 0;
        const bool silent = flags & AUDCLNT_BUFFERFLAGS_SILENT;
        for (UINT32 i = 0; i < frames; i++) {
            m_stereo[2 * i] = silent ? 0.0f : in[(size_t)i * m_channels];
            m_stereo[2 * i + 1] = silent ? 0.0f : in[(size_t)i * m_channels + right];
        }
        const bool timed = at && !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
        m_fn(m_ctx, m_stereo.data(), frames, m_rate, timed ? (int64_t)at * 100 + (int64_t)(frames * 1e9 / m_rate) : MonoNs());
    }

    const CaptureFn m_fn;
    void* const m_ctx;
    std::string m_name;
    int m_rate = 0;
    UINT32 m_channels = 0;
    ComPtr<IAudioClient> m_client;
    ComPtr<IAudioCaptureClient> m_in;
    HANDLE m_wake = nullptr;
    std::vector<float> m_stereo;
    std::thread m_thread;
    std::atomic<bool> m_failed{ false };
    std::atomic<bool> m_stop{ false };
};

// Never released: it stays registered as long as fppd runs.
class Watcher : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *p = static_cast<IMMNotificationClient*>(this);
            return S_OK;
        }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        Changed();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        Changed();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        Changed();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            Changed();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
}

std::unique_ptr<DesktopAudioCapture> DesktopAudioCapture::Open(const std::string& savedId, CaptureFn fn, void* ctx, std::string* error) {
    auto c = std::make_unique<WasapiCapture>(fn, ctx);
    if (!c->Prepare(savedId, error)) {
        return nullptr;
    }
    return c;
}

std::vector<std::pair<std::string, std::string>> DesktopAudioCapture::List() {
    std::vector<std::pair<std::string, std::string>> all;
    ComPtr<IMMDeviceEnumerator> devices = Enumerator();
    ComPtr<IMMDeviceCollection> found;
    if (!devices || FAILED(devices->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &found))) {
        return all;
    }
    auto idOf = [](IMMDevice* device) {
        LPWSTR id = nullptr;
        std::string s;
        if (SUCCEEDED(device->GetId(&id))) {
            s = Utf8(id);
            CoTaskMemFree(id);
        }
        return s;
    };
    std::string standard;
    if (ComPtr<IMMDevice> device; SUCCEEDED(devices->GetDefaultAudioEndpoint(eCapture, eConsole, &device))) {
        standard = idOf(device.Get());
    }
    UINT n = 0;
    found->GetCount(&n);
    for (UINT i = 0; i < n; i++) {
        ComPtr<IMMDevice> device;
        if (SUCCEEDED(found->Item(i, &device))) {
            std::string id = idOf(device.Get());
            all.insert(id == standard ? all.begin() : all.end(), { id, NameOf(device.Get()) });
        }
    }
    return all;
}

std::unique_ptr<DesktopAudioDevice> DesktopAudioDevice::Open(const std::string& id, RenderFn render, void* ctx, std::string* error) {
    auto d = std::make_unique<WasapiDevice>(id, render, ctx);
    if (!d->Prepare(error)) {
        return nullptr;
    }
    return d;
}

std::string DesktopAudioDevice::DefaultId() {
    std::string found;
    ComPtr<IMMDeviceEnumerator> devices = Enumerator();
    ComPtr<IMMDevice> device;
    LPWSTR id = nullptr;
    if (devices && SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)) && SUCCEEDED(device->GetId(&id))) {
        found = Utf8(id);
        CoTaskMemFree(id);
    }
    return found;
}

std::string DesktopAudioDevice::FromSavedId(const std::string& saved) {
    // Endpoint ids stay the same; only whether it is there has to be seen.
    ComPtr<IMMDeviceEnumerator> devices = Enumerator();
    ComPtr<IMMDevice> device;
    DWORD state = 0;
    std::wstring id(saved.begin(), saved.end());  // ASCII
    if (!devices || id.empty() || FAILED(devices->GetDevice(id.c_str(), &device)) || FAILED(device->GetState(&state)) ||
        state != DEVICE_STATE_ACTIVE) {
        return "";
    }
    return saved;
}

std::string DesktopAudioDevice::SavedId(const std::string& id) {
    return id;
}

void DesktopAudioDevice::Watch(void (*changed)()) {
    if (s_onChange.exchange(changed)) {
        return;
    }
    static Watcher* watcher = new Watcher();
    static IMMDeviceEnumerator* devices = Enumerator().Detach();
    if (devices) {
        devices->RegisterEndpointNotificationCallback(watcher);
    }
}
