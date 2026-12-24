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

// The video output windows on Windows (mediaoutput/VideoWindow.h).
//
// A window belongs to the thread that made it, which has to keep answering
// its messages, so they all live on one thread that does nothing else: the
// main loop can be busy, and a window that does not answer is greyed out by
// Windows, over the video.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "../mediaoutput/VideoWindow.h"

namespace {

const wchar_t WINDOW_CLASS[] = L"FPPVideoOutput";
const wchar_t REG_KEY[] = L"Software\\FPP";
constexpr UINT WM_FPP_SHOW = WM_APP + 1; // wParam: the slot; answers with its window
constexpr UINT WM_FPP_HIDE = WM_APP + 2; // wParam: the slot
constexpr UINT_PTR HIDE_TIMER = 1;

struct Window {
    int slot = 0;
    HWND hwnd = nullptr;
    // What the sink is given, and covers all of the window.  Not the window
    // itself: the sink watches what it is given, and ends the video when that
    // is asked to close.  Disabled, so that the mouse goes to the window.
    HWND picture = nullptr;
    bool fullScreen = false;
    WINDOWPLACEMENT normal = { sizeof(WINDOWPLACEMENT) }; // where it is when not full screen
};
// What is kept in the registry, per slot.
struct Saved {
    WINDOWPLACEMENT placement;
    DWORD fullScreen;
};

std::map<int, Window> windows; // the window thread's
std::atomic<bool> anyVisible{ false };
HWND control = nullptr; // takes the requests

std::wstring valueName(int slot) {
    return L"VideoWindow" + std::to_wstring(slot);
}
void save(const Window& w) {
    Saved s = {};
    s.placement = w.normal;
    if (!w.fullScreen) {
        s.placement.length = sizeof(s.placement);
        GetWindowPlacement(w.hwnd, &s.placement);
    }
    s.fullScreen = w.fullScreen;
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, valueName(w.slot).c_str(), REG_BINARY, &s, sizeof(s));
}

void setFullScreen(Window& w, bool on) {
    if (on == w.fullScreen) {
        return;
    }
    LONG_PTR style = GetWindowLongPtrW(w.hwnd, GWL_STYLE);
    if (on) {
        w.normal.length = sizeof(w.normal);
        GetWindowPlacement(w.hwnd, &w.normal);
        // The display it is on now.
        MONITORINFO m = { sizeof(m) };
        GetMonitorInfoW(MonitorFromWindow(w.hwnd, MONITOR_DEFAULTTONEAREST), &m);
        w.fullScreen = true;
        SetWindowLongPtrW(w.hwnd, GWL_STYLE, style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW);
        SetWindowPos(w.hwnd, HWND_TOPMOST, m.rcMonitor.left, m.rcMonitor.top, m.rcMonitor.right - m.rcMonitor.left,
                     m.rcMonitor.bottom - m.rcMonitor.top, SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        w.fullScreen = false;
        SetWindowLongPtrW(w.hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(w.hwnd, &w.normal);
        SetWindowPos(w.hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
}

Window* windowOf(HWND h) {
    for (auto& [slot, w] : windows) {
        if (w.hwnd == h) {
            return &w;
        }
    }
    return nullptr;
}

void noteVisible() {
    bool any = false;
    for (auto& [slot, w] : windows) {
        any |= IsWindowVisible(w.hwnd) != 0;
    }
    anyVisible = any;
}

HWND show(int slot) {
    Window& w = windows[slot];
    if (!w.hwnd) {
        w.slot = slot;
        std::wstring title = L"FPP Video Output";
        if (slot > 1) {
            title += L" (slot " + std::to_wstring(slot) + L")";
        }
        RECT r = { 0, 0, 960, 540 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        w.hwnd = CreateWindowW(WINDOW_CLASS, title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                               r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!w.hwnd) {
            windows.erase(slot);
            return nullptr;
        }
        GetClientRect(w.hwnd, &r);
        w.picture = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_DISABLED, 0, 0, r.right, r.bottom,
                                  w.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!w.picture) {
            DestroyWindow(w.hwnd);
            windows.erase(slot);
            return nullptr;
        }
        // It stays for as long as the video plays.
        EnableMenuItem(GetSystemMenu(w.hwnd, FALSE), SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        Saved s;
        DWORD size = sizeof(s);
        if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, valueName(slot).c_str(), RRF_RT_REG_BINARY, nullptr, &s, &size) == ERROR_SUCCESS &&
            size == sizeof(s) && s.placement.length == sizeof(s.placement)) {
            // Hidden until below.  Windows moves it onto a display that is
            // there, if the one it was on is gone.
            UINT showAs = s.placement.showCmd;
            s.placement.showCmd = SW_HIDE;
            s.placement.flags = showAs == SW_SHOWMAXIMIZED ? WPF_RESTORETOMAXIMIZED : 0;
            SetWindowPlacement(w.hwnd, &s.placement);
            if (showAs == SW_SHOWMAXIMIZED && !s.fullScreen) {
                ShowWindow(w.hwnd, SW_SHOWMAXIMIZED);
            }
            setFullScreen(w, s.fullScreen != 0);
        }
    }
    KillTimer(w.hwnd, HIDE_TIMER);
    if (!IsWindowVisible(w.hwnd)) {
        // Without taking the keyboard from what the user is doing.
        SetWindowPos(w.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        noteVisible();
    }
    return w.picture;
}

LRESULT CALLBACK videoProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Window* w = windowOf(h);
    switch (msg) {
    case WM_TIMER:
        if (wp == HIDE_TIMER) {
            KillTimer(h, HIDE_TIMER);
            ShowWindow(h, SW_HIDE);
            noteVisible();
            return 0;
        }
        break;
    case WM_CLOSE: // Alt+F4
        return 0;
    case WM_SIZE:
        if (w && w->picture && wp != SIZE_MINIMIZED) {
            SetWindowPos(w->picture, nullptr, 0, 0, LOWORD(lp), HIWORD(lp), SWP_NOZORDER | SWP_NOACTIVATE);
        }
        break;
    case WM_LBUTTONDBLCLK:
        if (w) {
            setFullScreen(*w, !w->fullScreen);
            save(*w);
        }
        return 0;
    case WM_KEYDOWN:
        if (w && (wp == VK_F11 || (wp == VK_ESCAPE && w->fullScreen))) {
            setFullScreen(*w, !w->fullScreen);
            save(*w);
            return 0;
        }
        break;
    case WM_SETCURSOR:
        if (w && w->fullScreen && LOWORD(lp) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_EXITSIZEMOVE:
        if (w) {
            save(*w);
        }
        break;
    case WM_SYSCOMMAND: {
        LRESULT r = DefWindowProcW(h, msg, wp, lp);
        if (w && ((wp & 0xFFF0) == SC_MAXIMIZE || (wp & 0xFFF0) == SC_RESTORE)) {
            save(*w);
        }
        return r;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT CALLBACK controlProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_FPP_SHOW) {
        return (LRESULT)show((int)wp);
    }
    if (msg == WM_FPP_HIDE) {
        auto it = windows.find((int)wp);
        if (it != windows.end()) {
            SetTimer(it->second.hwnd, HIDE_TIMER, 2000, nullptr);
        }
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void windowThread(HANDLE ready) {
    SetThreadDescription(GetCurrentThread(), L"FPP-VideoWindow");
    // In real pixels: a window scaled by Windows would scale the video twice.
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW c = {};
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = WINDOW_CLASS;
    c.lpfnWndProc = videoProc;
    c.style = CS_DBLCLKS;
    c.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    c.hbrBackground = (HBRUSH)(COLOR_WINDOWTEXT + 1); // black, without needing GDI
    RegisterClassW(&c);
    c = {};
    c.hInstance = GetModuleHandleW(nullptr);
    c.lpszClassName = L"FPPVideoControl";
    c.lpfnWndProc = controlProc;
    RegisterClassW(&c);
    control = CreateWindowW(c.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, c.hInstance, nullptr);
    SetEvent(ready);
    MSG m;
    while (control && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}
}

bool VideoWindowAvailable() {
    USEROBJECTFLAGS f = {};
    return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &f, sizeof(f), nullptr) && (f.dwFlags & WSF_VISIBLE);
}

void* ShowVideoWindow(int slot) {
    if (!VideoWindowAvailable()) {
        return nullptr;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread(windowThread, ready).detach(); // for as long as fppd runs
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    });
    DWORD_PTR window = 0;
    if (!control || !SendMessageTimeoutW(control, WM_FPP_SHOW, (WPARAM)slot, 0, SMTO_NORMAL, 2000, &window)) {
        return nullptr;
    }
    return (void*)window;
}

void HideVideoWindowSoon(int slot) {
    if (control) {
        PostMessageW(control, WM_FPP_HIDE, (WPARAM)slot, 0);
    }
}

bool VideoWindowVisible() {
    return anyVisible;
}
