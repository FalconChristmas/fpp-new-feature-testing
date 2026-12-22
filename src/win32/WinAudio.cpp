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

// The default output device's volume, as MacOSUtils.cpp has it for macOS.

#include "include/fpp_posix.h"

#include <mmdeviceapi.h>
#include <endpointvolume.h>

#include <algorithm>
#include <cmath>

static IAudioEndpointVolume* endpoint() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); // per thread; harmless again
    IMMDeviceEnumerator* devices = nullptr;
    IMMDevice* device = nullptr;
    IAudioEndpointVolume* volume = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)))) {
        if (SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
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
