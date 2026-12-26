#pragma once

#if defined(PLATFORM_OSX) || defined(PLATFORM_WINDOWS)
#include <string>
#include <utility>
#include <vector>
#endif

#ifdef PLATFORM_OSX

#define SHLIB_EXT ".dylib"

extern void MacOSSetVolume(int v);
extern int MacOSGetVolume();
// The AudioOutput setting on a desktop: a device by name, or DEFAULT_AUDIO_DEVICE.
#define HAS_DESKTOP_AUDIO_DEVICES
#define DEFAULT_AUDIO_DEVICE "--System Default--"
// FPP mixes and plays its sound itself (DesktopAudioMixer), if the setting says so.
#define HAS_DESKTOP_AUDIO_MIXER
// The connected output devices: names, and what the GStreamer sink wants as
// its device.
extern std::vector<std::pair<std::string, std::string>> DesktopAudioDevices();
#define USE_FRAMEBUFFER_SOCKET

#elif defined(PLATFORM_WINDOWS)

#define SHLIB_EXT ".dll"

extern void WindowsSetVolume(int v);
extern int WindowsGetVolume();
// As for macOS, above.
#define HAS_DESKTOP_AUDIO_DEVICES
#define DEFAULT_AUDIO_DEVICE "--System Default--"
#define HAS_DESKTOP_AUDIO_MIXER
extern std::vector<std::pair<std::string, std::string>> DesktopAudioDevices();
#define USE_FRAMEBUFFER_SOCKET

#else

#define HAS_SPI
#define HAS_I2C
#define HAS_GPIOD

#define SHLIB_EXT ".so"

#if defined(PLATFORM_RPI) || defined(PLATFORM_BBB) || defined(PLATFORM_BB64)
#define HAS_CAPEUTILS
#endif

#endif
