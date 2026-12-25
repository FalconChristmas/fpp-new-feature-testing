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

// The video output windows on Windows, and those fppd draws itself
// (mediaoutput/VideoWindow.h).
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

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../mediaoutput/VideoWindow.h"

namespace {

const wchar_t WINDOW_CLASS[] = L"FPPVideoOutput";
const wchar_t REG_KEY[] = L"Software\\FPP";
constexpr UINT WM_FPP_SHOW = WM_APP + 1; // wParam: the slot; answers with its window
constexpr UINT WM_FPP_HIDE = WM_APP + 2; // wParam: the slot
constexpr UINT WM_FPP_OPEN = WM_APP + 3; // wParam: the id of a window fppd draws
constexpr UINT WM_FPP_DRAW = WM_APP + 4; // likewise
constexpr UINT WM_FPP_CLOSE = WM_APP + 5; // likewise
constexpr UINT_PTR HIDE_TIMER = 1;

struct Window {
    std::wstring key; // in the registry
    HWND hwnd = nullptr;
    // What the sink is given, and covers all of the window.  Not the window
    // itself: the sink watches what it is given, and ends the video when that
    // is asked to close.  Disabled, so that the mouse goes to the window.
    // Null in a window fppd draws.
    HWND picture = nullptr;
    // Those of a window fppd draws:
    int users = 0;
    bool show = false;   // with the next picture
    bool placed = false; // where it was last left, or once its shape is known
    std::vector<uint8_t> pixels;
    int width = 0;
    int height = 0;
    bool fullScreen = false;
    WINDOWPLACEMENT normal = { sizeof(WINDOWPLACEMENT) }; // where it is when not full screen
};
// What is kept in the registry, per slot.
struct Saved {
    WINDOWPLACEMENT placement;
    DWORD fullScreen;
};

std::map<int, Window> windows; // the window thread's; by slot, or by id from here on:
constexpr int FIRST_PIXEL_WINDOW = 100;

// The newest picture of each window fppd draws, until the window thread takes it.
struct Picture {
    std::string name;
    std::vector<uint8_t> pixels;
    int width = 0;
    int height = 0;
    bool waiting = false;
};
std::mutex picturesLock;
std::vector<Picture> pictures; // the window's id is FIRST_PIXEL_WINDOW and up
int pixelWindowId(const std::string& name) { // with picturesLock held
    for (size_t i = 0; i < pictures.size(); i++) {
        if (pictures[i].name == name) {
            return FIRST_PIXEL_WINDOW + (int)i;
        }
    }
    pictures.emplace_back().name = name;
    return FIRST_PIXEL_WINDOW + (int)pictures.size() - 1;
}

std::atomic<bool> anyVisible{ false };
HWND control = nullptr; // takes the requests

void save(const Window& w) {
    Saved s = {};
    s.placement = w.normal;
    if (!w.fullScreen) {
        s.placement.length = sizeof(s.placement);
        GetWindowPlacement(w.hwnd, &s.placement);
    }
    s.fullScreen = w.fullScreen;
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, w.key.c_str(), REG_BINARY, &s, sizeof(s));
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

// The window, made if need be, hidden still; nullptr if it can't be.
Window* window(int id) {
    Window& w = windows[id];
    if (!w.hwnd) {
        bool drawn = id >= FIRST_PIXEL_WINDOW;
        std::wstring title = L"FPP Video Output";
        if (drawn) {
            std::lock_guard<std::mutex> lock(picturesLock);
            const std::string& n = pictures[id - FIRST_PIXEL_WINDOW].name;
            std::wstring name(n.begin(), n.end());
            title = L"FPP Display " + name;
            w.key = L"DisplayWindow-" + name;
        } else {
            w.key = L"VideoWindow" + std::to_wstring(id);
            if (id > 1) {
                title += L" (slot " + std::to_wstring(id) + L")";
            }
        }
        RECT r = { 0, 0, 960, 540 };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        w.hwnd = CreateWindowW(WINDOW_CLASS, title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                               r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!w.hwnd) {
            windows.erase(id);
            return nullptr;
        }
        if (!drawn) {
            GetClientRect(w.hwnd, &r);
            w.picture = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_DISABLED, 0, 0, r.right, r.bottom,
                                      w.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!w.picture) {
                DestroyWindow(w.hwnd);
                windows.erase(id);
                return nullptr;
            }
            // It stays for as long as the video plays.
            EnableMenuItem(GetSystemMenu(w.hwnd, FALSE), SC_CLOSE, MF_BYCOMMAND | MF_GRAYED);
        }
        Saved s;
        DWORD size = sizeof(s);
        if (RegGetValueW(HKEY_CURRENT_USER, REG_KEY, w.key.c_str(), RRF_RT_REG_BINARY, nullptr, &s, &size) == ERROR_SUCCESS &&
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
            w.placed = true;
        }
    }
    return &w;
}

void showNow(Window& w) {
    KillTimer(w.hwnd, HIDE_TIMER);
    if (!IsWindowVisible(w.hwnd)) {
        // Without taking the keyboard from what the user is doing.
        SetWindowPos(w.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        noteVisible();
    }
}

HWND show(int slot) {
    Window* w = window(slot);
    if (!w) {
        return nullptr;
    }
    showNow(*w);
    return w->picture;
}

void hideSoon(int id) {
    auto it = windows.find(id);
    if (it != windows.end()) {
        SetTimer(it->second.hwnd, HIDE_TIMER, 2000, nullptr);
    }
}

// ---- the windows fppd draws

void takePicture(int id) {
    Window* w = window(id);
    {
        std::lock_guard<std::mutex> lock(picturesLock);
        Picture& p = pictures[id - FIRST_PIXEL_WINDOW];
        p.waiting = false;
        if (!w) {
            return;
        }
        w->pixels.swap(p.pixels);
        w->width = p.width;
        w->height = p.height;
    }
    if (!w->placed) {
        w->placed = true;
        double scale = std::min(960.0 / w->width, 720.0 / w->height);
        RECT r = { 0, 0, std::max(160L, (LONG)(w->width * scale)), std::max(90L, (LONG)(w->height * scale)) };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(w->hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (w->show) {
        w->show = false;
        showNow(*w);
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

void paint(const Window& w, HDC dc) {
    RECT c;
    GetClientRect(w.hwnd, &c);
    HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
    if (w.pixels.empty()) {
        FillRect(dc, &c, black);
        return;
    }
    // As large as fits in its own shape, with black around it.
    double scale = std::min((double)c.right / w.width, (double)c.bottom / w.height);
    int dw = std::max(1, (int)(w.width * scale + .5));
    int dh = std::max(1, (int)(w.height * scale + .5));
    int x = (c.right - dw) / 2;
    int y = (c.bottom - dh) / 2;
    RECT bars[] = { { 0, 0, c.right, y }, { 0, y + dh, c.right, c.bottom }, { 0, y, x, y + dh }, { x + dw, y, c.right, y + dh } };
    for (RECT& b : bars) {
        if (b.right > b.left && b.bottom > b.top) {
            FillRect(dc, &b, black);
        }
    }
    BITMAPINFO i = {};
    i.bmiHeader.biSize = sizeof(i.bmiHeader);
    i.bmiHeader.biWidth = w.width;
    i.bmiHeader.biHeight = -w.height; // top down
    i.bmiHeader.biPlanes = 1;
    i.bmiHeader.biBitCount = 32;
    i.bmiHeader.biCompression = BI_RGB;
    // Averaged when made smaller, or single pixels of a layout go missing.
    SetStretchBltMode(dc, scale < 1 ? HALFTONE : COLORONCOLOR);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchDIBits(dc, x, y, dw, dh, 0, 0, w.width, w.height, w.pixels.data(), &i, DIB_RGB_COLORS, SRCCOPY);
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
    case WM_CLOSE: // of a video window, Alt+F4
        if (w && !w->picture) {
            ShowWindow(h, SW_HIDE); // until it is opened again
            noteVisible();
        }
        return 0;
    case WM_ERASEBKGND:
        if (w && !w->picture) {
            return 1; // paint() covers it all; no flicker
        }
        break;
    case WM_PAINT:
        if (w && !w->picture) {
            PAINTSTRUCT p;
            HDC dc = BeginPaint(h, &p);
            paint(*w, dc);
            EndPaint(h, &p);
            return 0;
        }
        break;
    case WM_PRINTCLIENT:
        if (w && !w->picture) {
            paint(*w, (HDC)wp);
            return 0;
        }
        break;
    case WM_SIZE:
        if (w && !w->picture) {
            InvalidateRect(h, nullptr, FALSE);
        }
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
        hideSoon((int)wp);
        return 0;
    }
    if (msg == WM_FPP_OPEN) {
        if (Window* w = window((int)wp)) {
            w->users++;
            w->show = true;
            KillTimer(w->hwnd, HIDE_TIMER);
        }
        return 0;
    }
    if (msg == WM_FPP_DRAW) {
        takePicture((int)wp);
        return 0;
    }
    if (msg == WM_FPP_CLOSE) {
        Window* w = window((int)wp);
        if (w && --w->users <= 0) {
            w->show = false;
            hideSoon((int)wp);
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

static bool startWindows() {
    if (!VideoWindowAvailable()) {
        return false;
    }
    static std::once_flag once;
    std::call_once(once, [] {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread(windowThread, ready).detach(); // for as long as fppd runs
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    });
    return control != nullptr;
}

void* ShowVideoWindow(int slot) {
    DWORD_PTR window = 0;
    if (!startWindows() || !SendMessageTimeoutW(control, WM_FPP_SHOW, (WPARAM)slot, 0, SMTO_NORMAL, 2000, &window)) {
        return nullptr;
    }
    return (void*)window;
}

void HideVideoWindowSoon(int slot) {
    if (control) {
        PostMessageW(control, WM_FPP_HIDE, (WPARAM)slot, 0);
    }
}

bool OpenPixelWindow(const std::string& name) {
    if (!startWindows()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(picturesLock);
    PostMessageW(control, WM_FPP_OPEN, (WPARAM)pixelWindowId(name), 0);
    return true;
}

void DrawPixelWindow(const std::string& name, const uint8_t* bgrx, int width, int height) {
    if (!control || width <= 0 || height <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(picturesLock);
    int id = pixelWindowId(name);
    Picture& p = pictures[id - FIRST_PIXEL_WINDOW];
    p.pixels.resize((size_t)width * height * 4);
    memcpy(p.pixels.data(), bgrx, p.pixels.size());
    p.width = width;
    p.height = height;
    if (!p.waiting) {
        // else the window thread is behind, and goes straight to this one
        p.waiting = PostMessageW(control, WM_FPP_DRAW, (WPARAM)id, 0);
    }
}

void ClosePixelWindowSoon(const std::string& name) {
    if (control) {
        std::lock_guard<std::mutex> lock(picturesLock);
        PostMessageW(control, WM_FPP_CLOSE, (WPARAM)pixelWindowId(name), 0);
    }
}

bool VideoWindowVisible() {
    return anyVisible;
}
