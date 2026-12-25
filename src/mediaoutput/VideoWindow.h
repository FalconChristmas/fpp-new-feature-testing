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

// The display output on a desktop computer: a window per stream slot, in
// place of the connectors an appliance has.  HAS_VIDEO_WINDOW says there is
// one, and VIDEO_WINDOW_SINK is the element that draws into it, given its
// handle through GstVideoOverlay.
//
// Get the handle BEFORE the pipeline starts, never from a GStreamer bus
// handler (see MacOSShowVideoWindow()).

//
// A window fppd draws itself, in place of the framebuffer an appliance has:
// `name` is that framebuffer's ("fb0").  Any thread may call these, and none
// waits for the window.
//
// It appears with the first picture drawn after Open, where it was last left,
// and is hidden 2 s after as many Closes as Opens.  Closed by the user it stays
// away until the next Open.  False when there is no desktop to show it on.

#include <cstdint>
#include <string>

#ifdef PLATFORM_OSX
#include "../MacOSApp.h"

#define HAS_VIDEO_WINDOW
#define VIDEO_WINDOW_SINK "glimagesink"

inline bool VideoWindowAvailable() { return MacOSAppActive(); }
inline void* ShowVideoWindow(int slot) { return MacOSShowVideoWindow(slot); }
inline void HideVideoWindowSoon(int slot) { MacOSHideVideoWindowSoon(slot); }
inline bool OpenPixelWindow(const std::string& name) { return MacOSOpenPixelWindow(name); }
inline void DrawPixelWindow(const std::string& name, const uint8_t* bgrx, int width, int height) { MacOSDrawPixelWindow(name, bgrx, width, height); }
inline void ClosePixelWindowSoon(const std::string& name) { MacOSClosePixelWindowSoon(name); }

#elif defined(PLATFORM_WINDOWS)
#define HAS_VIDEO_WINDOW
#define VIDEO_WINDOW_SINK "d3d11videosink"

// win32/WinVideo.cpp.  Whether there is a desktop to show a window on: not in
// a service, nor over ssh.
bool VideoWindowAvailable();
// Shows the slot's window and returns the HWND to draw in; it opens where it was last left, full
// screen if it was.  nullptr if there can't be one.
void* ShowVideoWindow(int slot);
// Hides it once playback ends, unless it is shown again within 2 s.
void HideVideoWindowSoon(int slot);
bool OpenPixelWindow(const std::string& name);
// The rows top down, 4 bytes a pixel, with none in between.
void DrawPixelWindow(const std::string& name, const uint8_t* bgrx, int width, int height);
void ClosePixelWindowSoon(const std::string& name);
// Whether any window is on the screen.
bool VideoWindowVisible();
#endif
