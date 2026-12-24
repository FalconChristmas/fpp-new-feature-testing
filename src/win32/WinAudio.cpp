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

// The output devices and their volume, as MacOSUtils.cpp has them for macOS.

#include "include/fpp_posix.h"

#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../config.h"
#include "../settings.h"

static std::string utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    if (!s.empty()) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    }
    return s;
}

static IMMDeviceEnumerator* enumerator() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // per thread; harmless again
    IMMDeviceEnumerator* devices = nullptr;
    return SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) ? devices : nullptr;
}

std::vector<std::pair<std::string, std::string>> DesktopAudioDevices() {
    std::vector<std::pair<std::string, std::string>> found;
    IMMDeviceEnumerator* devices = enumerator();
    if (!devices) {
        return found;
    }
    IMMDeviceCollection* list = nullptr;
    UINT count = 0;
    if (SUCCEEDED(devices->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list))) {
        list->GetCount(&count);
    }
    std::map<std::string, int> seen;
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(list->Item(i, &device))) {
            continue;
        }
        LPWSTR id = nullptr;
        IPropertyStore* properties = nullptr;
        PROPVARIANT name;
        PropVariantInit(&name);
        if (SUCCEEDED(device->GetId(&id)) && SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
            SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName, &name)) && name.vt == VT_LPWSTR) {
            std::string n = utf8(name.pwszVal);
            if (int c = ++seen[n]; c > 1) {
                n += " (" + std::to_string(c) + ")"; // two of the same
            }
            found.emplace_back(n, utf8(id));
        }
        PropVariantClear(&name);
        if (properties) {
            properties->Release();
        }
        CoTaskMemFree(id);
        device->Release();
    }
    if (list) {
        list->Release();
    }
    devices->Release();
    return found;
}

// The volume control of the device FPP plays on: AudioOutput's while it is
// connected, else the default one.
static IAudioEndpointVolume* endpoint() {
    std::wstring id;
    std::string wanted = getSetting("AudioOutput", DEFAULT_AUDIO_DEVICE);
    if (!wanted.empty() && wanted != DEFAULT_AUDIO_DEVICE) {
        for (auto& d : DesktopAudioDevices()) {
            if (d.first == wanted) {
                id.assign(d.second.begin(), d.second.end()); // ASCII
            }
        }
    }
    IMMDeviceEnumerator* devices = enumerator();
    IMMDevice* device = nullptr;
    IAudioEndpointVolume* volume = nullptr;
    if (devices) {
        if (SUCCEEDED(id.empty() ? devices->GetDefaultAudioEndpoint(eRender, eConsole, &device) : devices->GetDevice(id.c_str(), &device))) {
            device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&volume);
            device->Release();
        }
        devices->Release();
    }
    return volume;
}

void WindowsSetVolume(int v) {
    if (IAudioEndpointVolume* e = endpoint()) {
        e->SetMasterVolumeLevelScalar(std::clamp(v, 0, 100) / 100.0f, nullptr);
        e->Release();
    }
}

int WindowsGetVolume() {
    float v = 0;
    if (IAudioEndpointVolume* e = endpoint()) {
        e->GetMasterVolumeLevelScalar(&v);
        e->Release();
    }
    return (int)std::lround(v * 100);
}
