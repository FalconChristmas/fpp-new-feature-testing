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

// FPP.exe, the program the Start menu runs: a notification-area icon that runs
// FPP's front door (fpp-frontdoor --desktop, which runs PHP and fppd) as its
// child, with an environment that finds everything in the app's own folder.
// The counterpart of macOS-App/Launcher.m.
//
// The front door does the work; this starts it, shows where the UI is,
// restarts it on another port when Settings asks, and stops it (and so fppd)
// when FPP quits.
//
//   FPP.exe [--media FOLDER] [--no-open]
//   FPP.exe --quit      ends the one that runs, and waits for it (the
//                       installer, before it replaces the files)
//
// Per-user choices are in HKCU\Software\FPP: MediaFolder, OpenBrowser.  The
// port is the media folder's HTTPPort setting, which the front door keeps.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static const wchar_t CLASS_NAME[] = L"FPPLauncher";
static const wchar_t REG_KEY[] = L"Software\\FPP";
static const wchar_t RUN_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

enum { WM_TRAY = WM_APP + 1,
       WM_OUTPUT,    // lParam: a std::string* the front door wrote
       WM_ENDED,     // wParam: its exit code
       WM_SHOW_UI }; // from a second FPP.exe
enum { ID_OPEN = 100,
       ID_MEDIA,
       ID_SETTINGS,
       ID_QUIT,
       ID_PORT,
       ID_BROWSER,
       ID_LOGIN,
       ID_REMOTE,
       ID_NOTE };

static HWND window, settingsWindow;
static UINT taskbarCreated;
static std::wstring appDir, media, url, portNote;
static std::string lastLines, partial;
static HANDLE frontDoor;
static DWORD frontDoorPid;
static HANDLE logFile = INVALID_HANDLE_VALUE;
static bool quitting, noOpen;
// The front door ended by itself: how often in a row, and when it started.
static int crashes;
static ULONGLONG startedAt;
constexpr UINT_PTR TIMER_START_AGAIN = 1;
// A front door that ends by itself is started again, but not for ever when it
// can't stay up a minute.
constexpr int CRASHES_ALLOWED = 5;
// fpp-app.log is kept to about this size, with the one before it as .1.
constexpr LONGLONG LOG_SIZE = 5000000;
// A restart on another port: the port asked for, and the one FPP was on.
static int restartPort, requestedPort, previousPort;

static std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring environment(const wchar_t* name) {
    std::wstring v(32768, L'\0');
    v.resize(GetEnvironmentVariableW(name, v.data(), (DWORD)v.size()));
    return v;
}

static std::wstring regString(const wchar_t* key, const wchar_t* name) {
    wchar_t v[2048];
    DWORD len = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, v, &len) == ERROR_SUCCESS ? v : L"";
}

static bool openBrowser() {
    DWORD v = 1, len = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, REG_KEY, L"OpenBrowser", RRF_RT_REG_DWORD, nullptr, &v, &len);
    return v && !noOpen;
}

// Started by hand from the folder it is in, or by Windows at login.
static std::wstring loginCommand() {
    return L"\"" + appDir + L"\\FPP.exe\" --no-open";
}
static bool startsAtLogin() {
    return !regString(RUN_KEY, L"FPP").empty();
}
static void setStartsAtLogin(bool on) {
    if (on) {
        std::wstring c = loginCommand();
        RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"FPP", REG_SZ, c.c_str(), (DWORD)((c.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"FPP");
    }
}

// Answer other computers, not only this one.
static bool allowsRemote() {
    DWORD v = 0, len = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, REG_KEY, L"AllowRemote", RRF_RT_REG_DWORD, nullptr, &v, &len);
    return v != 0;
}

static DWORD runHidden(const std::wstring& file, const std::wstring& args, bool elevated) {
    SHELLEXECUTEINFOW e = { sizeof(e) };
    e.fMask = SEE_MASK_NOCLOSEPROCESS;
    e.lpVerb = elevated ? L"runas" : nullptr;
    e.lpFile = file.c_str();
    e.lpParameters = args.c_str();
    e.nShow = SW_HIDE;
    DWORD code = 1;
    if (ShellExecuteExW(&e) && e.hProcess) {
        WaitForSingleObject(e.hProcess, 60000);
        GetExitCodeProcess(e.hProcess, &code);
        CloseHandle(e.hProcess);
    }
    return code;
}

// Windows Firewall lets other computers in only with the rules the installer
// makes, unless its box for that was cleared: then make them now, for which
// Windows asks for an administrator.  The same rules as in FPP.iss.
static bool openFirewall() {
    if (runHidden(L"netsh.exe", L"advfirewall firewall show rule name=FPP", false) == 0) {
        return true;
    }
    std::wstring cmd;
    for (const wchar_t* exe : { L"fpp-frontdoor.exe", L"fppd.exe" }) {
        cmd += (cmd.empty() ? L"" : L" && ") + std::wstring(L"netsh advfirewall firewall add rule name=\"FPP\" dir=in action=allow program=\"") + appDir +
               L"\\fpp\\src\\" + exe + L"\" remoteip=localsubnet profile=any";
    }
    return runHidden(L"cmd.exe", L"/s /c \"" + cmd + L"\"", true) == 0;
}

static int portOf(const std::wstring& u) {
    if (u.empty()) {
        return 0;
    }
    size_t at = u.find(L':', u.find(L"//") + 2);
    int p = at == std::wstring::npos ? 80 : _wtoi(u.c_str() + at + 1);
    return p > 0 ? p : 80;
}

// Whether nothing listens on the port, on any address.
static bool portIsFree(int port) {
    for (int family : { AF_INET, AF_INET6 }) {
        SOCKET s = socket(family, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            continue; // no IPv6 here
        }
        BOOL one = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char*)&one, sizeof(one));
        sockaddr_in6 a = {}; // all zeros is "any address" for both
        a.sin6_family = (ADDRESS_FAMILY)family;
        a.sin6_port = htons((u_short)port);
        bool ok = bind(s, (sockaddr*)&a, family == AF_INET ? sizeof(sockaddr_in) : sizeof(a)) == 0;
        closesocket(s);
        if (!ok) {
            return false;
        }
    }
    return true;
}

static void message(const std::wstring& text, UINT icon = MB_ICONERROR) {
    MessageBoxW(settingsWindow, text.c_str(), L"FPP", MB_OK | MB_SETFOREGROUND | icon);
}

// --- the icon ---------------------------------------------------------------

static void updateIcon(DWORD action) {
    NOTIFYICONDATAW n = { sizeof(n) };
    n.hWnd = window;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    n.uCallbackMessage = WM_TRAY;
    LoadIconMetric(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), LIM_SMALL, &n.hIcon);
    std::wstring tip = url.empty() ? L"FPP is starting..." : L"FPP is at " + url;
    wcsncpy_s(n.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(action, &n);
    if (action == NIM_ADD) {
        n.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &n);
    }
    if (n.hIcon) {
        DestroyIcon(n.hIcon);
    }
}

static void balloon(const std::wstring& text) {
    NOTIFYICONDATAW n = { sizeof(n) };
    n.hWnd = window;
    n.uID = 1;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_INFO;
    wcsncpy_s(n.szInfoTitle, L"FPP", _TRUNCATE);
    wcsncpy_s(n.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

static void openUI() {
    if (!url.empty()) {
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

static void showMenu(int x, int y) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, url.empty() ? L"FPP is starting..." : (L"FPP is at " + url).c_str());
    if (!portNote.empty()) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, portNote.c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (url.empty() ? MF_GRAYED : 0), ID_OPEN, L"&Open FPP");
    AppendMenuW(m, MF_STRING, ID_MEDIA, L"Show &Media Folder");
    AppendMenuW(m, MF_STRING | (url.empty() ? MF_GRAYED : 0), ID_SETTINGS, L"&Settings...");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_QUIT, L"&Quit FPP");
    SetMenuDefaultItem(m, ID_OPEN, FALSE);
    SetForegroundWindow(window); // or the menu stays when clicked away from
    TrackPopupMenu(m, TPM_RIGHTBUTTON, x, y, 0, window, nullptr);
    PostMessageW(window, WM_NULL, 0, 0);
    DestroyMenu(m);
}

// --- the front door ---------------------------------------------------------

static void quote(std::wstring& cmd, const std::wstring& arg) {
    // Paths and options only: none has a quote, and one ending in "\" would
    // take the closing quote with it.
    cmd += (cmd.empty() ? L"\"" : L" \"") + arg + (arg.ends_with(L'\\') ? L"\\\"" : L"\"");
}

static void setUpEnvironment() {
    // The app's libraries and tools first, before another program's of the
    // same name.  Its PHP too: scripts run "php", and any other one can't load
    // the extensions that php.ini names.  After GStreamer, which has DLLs of
    // the same names as PHP's.  And its git, whose settings leave the line endings
    // of a plugin's scripts alone.
    std::wstring gst = appDir + L"\\gstreamer";
    SetEnvironmentVariableW(L"PATH", (appDir + L"\\bin;" + gst + L"\\bin;" + appDir + L"\\php;" + appDir + L"\\git\\cmd;" + environment(L"PATH")).c_str());
    SetEnvironmentVariableW(L"GST_PLUGIN_SYSTEM_PATH_1_0", (gst + L"\\lib\\gstreamer-1.0").c_str());
    SetEnvironmentVariableW(L"GST_PLUGIN_SCANNER_1_0", (gst + L"\\libexec\\gstreamer-1.0\\gst-plugin-scanner.exe").c_str());
    // The app's folder is not writable
    SetEnvironmentVariableW(L"GST_REGISTRY_1_0", (media + L"\\cache\\gstreamer-registry.bin").c_str());
    SetEnvironmentVariableW(L"GIO_MODULE_DIR", (gst + L"\\lib\\gio\\modules").c_str());
    // Of another GStreamer or PHP on this computer
    for (const wchar_t* v : { L"GST_PLUGIN_PATH", L"GST_PLUGIN_PATH_1_0", L"GST_PLUGIN_SYSTEM_PATH", L"GST_PLUGIN_SCANNER",
                              L"GST_REGISTRY", L"GIO_EXTRA_MODULES", L"PHPRC", L"PHP_INI_SCAN_DIR" }) {
        SetEnvironmentVariableW(v, nullptr);
    }
}

static void openLog() {
    std::wstring name = media + L"\\logs\\fpp-app.log";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(name.c_str(), GetFileExInfoStandard, &a) && (a.nFileSizeHigh || a.nFileSizeLow > LOG_SIZE)) {
        MoveFileExW(name.c_str(), (name + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    logFile = CreateFileW(name.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static void writeLog(const char* text, DWORD len) {
    static std::mutex m;
    std::lock_guard<std::mutex> l(m);
    DWORD w;
    WriteFile(logFile, text, len, &w, nullptr);
    LARGE_INTEGER size;
    if (GetFileSizeEx(logFile, &size) && size.QuadPart > LOG_SIZE) {
        CloseHandle(logFile);
        openLog();
    }
}

static void fail(const std::wstring& text) {
    message(text);
    quitting = true;
    DestroyWindow(window);
}

// port 0 lets the front door choose (the saved port, 80, 8080...).
static void start(int port, bool open) {
    std::wstring exe = appDir + L"\\fpp\\src\\fpp-frontdoor.exe", cmd;
    quote(cmd, exe);
    // --exit-with-parent: if this program is killed or crashes, the front door
    // (and fppd with it) stops by itself rather than running on unseen.
    for (const std::wstring& a : { std::wstring(L"--desktop"), std::wstring(L"--exit-with-parent"), std::wstring(L"--media"), media,
                                   std::wstring(L"--php-fpm"), appDir + L"\\php\\php-cgi.exe" }) {
        quote(cmd, a);
    }
    if (port > 0) {
        cmd += L" --port " + std::to_wstring(port);
    }
    if (open) {
        cmd += L" --open";
    }
    if (allowsRemote()) {
        cmd += L" --allow-remote";
    }
    requestedPort = port;
    lastLines.clear();
    partial.clear();

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE rd, wr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, media.c_str(), &si, &pi);
    DWORD error = GetLastError();
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        wchar_t why[512] = L"";
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, why, 512, nullptr);
        fail(L"FPP could not be started.\n\n" + exe + L"\n" + why);
        return;
    }
    CloseHandle(pi.hThread);
    frontDoor = pi.hProcess;
    frontDoorPid = pi.dwProcessId;
    startedAt = GetTickCount64();

    // Read everything it writes, always: a full pipe would stop it.  What it
    // starts may keep the pipe open after it ends, so its end is watched apart.
    std::thread([rd] {
        char buf[4096];
        DWORD n;
        while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) {
            writeLog(buf, n);
            auto* s = new std::string(buf, n);
            if (!PostMessageW(window, WM_OUTPUT, 0, (LPARAM)s)) {
                delete s;
            }
        }
        CloseHandle(rd);
    }).detach();
    std::thread([h = pi.hProcess] {
        WaitForSingleObject(h, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(h, &code);
        Sleep(200); // for its last words
        PostMessageW(window, WM_ENDED, code, 0);
    }).detach();
}

// Asks the front door to stop, as SIGTERM does elsewhere: it stops fppd and
// PHP on its way out.  False if it isn't listening for that yet.
static bool askToStop() {
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, (L"Local\\fpp-stop-" + std::to_wstring(frontDoorPid)).c_str());
    if (!e) {
        return false;
    }
    SetEvent(e);
    CloseHandle(e);
    return true;
}

static void stopFrontDoor() {
    // Up to 20 s for an fppd that won't stop, and 10 for the plugins' scripts.
    std::thread([h = frontDoor] {
        for (int i = 0; i < 50 && !askToStop(); i++) {
            if (WaitForSingleObject(h, 100) == WAIT_OBJECT_0) {
                return;
            }
        }
        if (WaitForSingleObject(h, 40000) != WAIT_OBJECT_0) {
            TerminateProcess(h, 1);
        }
    }).detach();
}

static void quit() {
    if (quitting) {
        return;
    }
    quitting = true;
    if (frontDoor) {
        url.clear();
        stopFrontDoor(); // WM_ENDED ends us
    } else {
        DestroyWindow(window);
    }
}

static void onLine(const std::string& line) {
    // "fpp-frontdoor: desktop: the UI is at http://localhost:8080/" and, when
    // it is not on the saved port, " -- port 80 is in use or not allowed".
    static const std::string AT = "the UI is at ";
    size_t at = line.find(AT);
    if (at == std::string::npos) {
        return;
    }
    at += AT.size();
    url = wide(line.substr(at, line.find_first_of(" \r", at) - at));
    requestedPort = 0;
    portNote.clear();
    size_t busy = line.find(" -- port ");
    if (busy != std::string::npos) {
        portNote = L"Port " + std::to_wstring(atoi(line.c_str() + busy + 9)) + L" is in use: change the port in Settings";
    }
    updateIcon(NIM_MODIFY);
    if (!openBrowser()) {
        balloon(L"FPP is running at " + url);
    }
}

static void onOutput(const std::string& s) {
    lastLines += s;
    if (lastLines.size() > 4000) {
        lastLines.erase(0, lastLines.size() - 4000);
    }
    partial += s;
    for (size_t nl; (nl = partial.find('\n')) != std::string::npos; partial.erase(0, nl + 1)) {
        onLine(partial.substr(0, nl));
    }
}

// The last lines it wrote: they name the reason it stopped, such as FPP
// already running for this folder or no free port.
static std::wstring lastWords(int lines) {
    std::string s = lastLines;
    s.erase(s.find_last_not_of(" \r\n") + 1);
    size_t at = s.size();
    while (lines-- > 0 && at != std::string::npos && at > 0) {
        at = s.rfind('\n', at - 1);
    }
    return wide(at == std::string::npos || at == 0 ? s : s.substr(at + 1));
}

// The front door ended by itself: start it again (it starts fppd), a little
// later each time.  False when it never came up or keeps ending.
static bool startAgain(DWORD code, bool wasUp) {
    if (!wasUp && crashes == 0) {
        return false;
    }
    if (GetTickCount64() - startedAt >= 60000) {
        crashes = 0;
    }
    if (++crashes > CRASHES_ALLOWED) {
        return false;
    }
    int wait = 1 << (crashes - 1);
    char line[160];
    snprintf(line, sizeof(line), "FPP.exe: fpp-frontdoor ended by itself (0x%08lX); starting it again in %d s\r\n", code, wait);
    writeLog(line, (DWORD)strlen(line));
    SetTimer(window, TIMER_START_AGAIN, wait * 1000, nullptr);
    return true;
}

static void onEnded(DWORD code) {
    const bool wasUp = !url.empty();
    CloseHandle(frontDoor);
    frontDoor = nullptr;
    url.clear();
    if (quitting) {
        DestroyWindow(window);
        return;
    }
    updateIcon(NIM_MODIFY);
    if (restartPort > 0) { // stopped for Settings
        int port = restartPort;
        restartPort = 0;
        start(port, openBrowser());
        return;
    }
    if (requestedPort > 0) {
        // Taken since Settings checked it: come back where FPP was.
        message(L"FPP could not use port " + std::to_wstring(requestedPort) + L".\n\n" + lastWords(1));
        start(previousPort, openBrowser());
        return;
    }
    if (startAgain(code, wasUp)) {
        return;
    }
    wchar_t hex[16];
    swprintf_s(hex, code > 0xFFFF ? L"0x%08X" : L"%u", code);
    fail(std::wstring(L"FPP stopped (exit ") + hex + L").\n\n" + lastWords(6));
}

// --- Settings ----------------------------------------------------------------

static void saveSettings(HWND w) {
    wchar_t text[16];
    GetDlgItemTextW(w, ID_PORT, text, 16);
    int port = _wtoi(text), current = portOf(url);
    if (port < 1 || port > 65535) {
        SetDlgItemTextW(w, ID_NOTE, L"The port is a number from 1 to 65535.");
        return;
    }
    if (port != current && !portIsFree(port)) {
        SetDlgItemTextW(w, ID_NOTE, (L"Port " + std::to_wstring(port) + L" is in use on this computer. Pick another.").c_str());
        return;
    }
    DWORD open = IsDlgButtonChecked(w, ID_BROWSER) == BST_CHECKED;
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, L"OpenBrowser", REG_DWORD, &open, sizeof(open));
    bool login = IsDlgButtonChecked(w, ID_LOGIN) == BST_CHECKED;
    if (login != startsAtLogin()) {
        setStartsAtLogin(login);
    }
    DWORD remote = IsDlgButtonChecked(w, ID_REMOTE) == BST_CHECKED;
    const bool remoteChanged = (remote != 0) != allowsRemote();
    if (remoteChanged) {
        RegSetKeyValueW(HKEY_CURRENT_USER, REG_KEY, L"AllowRemote", REG_DWORD, &remote, sizeof(remote));
        if (remote && !openFirewall()) {
            message(L"Windows Firewall was not changed, so it may keep other computers from reaching FPP.", MB_ICONWARNING);
        }
    }
    DestroyWindow(w);
    if ((port == current && !remoteChanged) || !frontDoor || url.empty()) {
        return;
    }
    // The front door saves the new port as HTTPPort once it is listening.
    previousPort = current;
    restartPort = port;
    url.clear();
    portNote.clear();
    updateIcon(NIM_MODIFY);
    stopFrontDoor();
}

static LRESULT CALLBACK settingsProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            saveSettings(w);
        } else if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(w);
        }
        return 0;
    case WM_CTLCOLORSTATIC:
        if (GetDlgCtrlID((HWND)lp) == ID_NOTE) {
            SetTextColor((HDC)wp, RGB(190, 0, 0));
        }
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    case WM_DESTROY:
        DeleteObject((HFONT)SendDlgItemMessageW(w, ID_PORT, WM_GETFONT, 0, 0));
        settingsWindow = nullptr;
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static void showSettings() {
    if (settingsWindow) {
        SetForegroundWindow(settingsWindow);
        return;
    }
    UINT dpi = GetDpiForSystem();
    auto px = [dpi](int v) { return MulDiv(v, dpi, 96); };
    DWORD style = WS_CAPTION | WS_SYSMENU | WS_POPUP;
    RECT r = { 0, 0, px(430), px(288) };
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    int width = r.right - r.left, height = r.bottom - r.top;
    HWND w = CreateWindowExW(WS_EX_CONTROLPARENT, L"FPPSettings", L"FPP Settings", style,
                             (GetSystemMetrics(SM_CXSCREEN) - width) / 2, (GetSystemMetrics(SM_CYSCREEN) - height) / 2,
                             width, height, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    NONCLIENTMETRICSW ncm = { sizeof(ncm) };
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi);
    HFONT font = CreateFontIndirectW(&ncm.lfMessageFont);
    auto add = [&](const wchar_t* cls, const wchar_t* text, DWORD st, int x, int y, int cw, int ch, int id, DWORD ex = 0) {
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | st, px(x), px(y), px(cw), px(ch), w, (HMENU)(INT_PTR)id,
                                 GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        return c;
    };
    add(L"STATIC", L"Web UI &port:", 0, 16, 19, 90, 20, 0);
    HWND port = add(L"EDIT", std::to_wstring(portOf(url)).c_str(), WS_TABSTOP | ES_NUMBER, 110, 16, 70, 24, ID_PORT, WS_EX_CLIENTEDGE);
    SendMessageW(port, EM_SETLIMITTEXT, 5, 0);
    add(L"STATIC", L"80 is the usual port. If another web server on this computer has it, pick another, such as 8080; "
                   L"other players and your browser then reach FPP there.",
        0, 16, 48, 398, 40, 0);
    add(L"BUTTON", L"Open FPP in the &browser when it starts", WS_TABSTOP | BS_AUTOCHECKBOX, 16, 94, 398, 22, ID_BROWSER);
    add(L"BUTTON", L"Start FPP when I &log in to Windows", WS_TABSTOP | BS_AUTOCHECKBOX, 16, 118, 398, 22, ID_LOGIN);
    add(L"BUTTON", L"Let other &computers and phones use this FPP", WS_TABSTOP | BS_AUTOCHECKBOX, 16, 142, 398, 22, ID_REMOTE);
    add(L"STATIC", L"Needed for FPP Connect and for other players. Anyone on your network can then control it, unless you set a "
                   L"UI password in FPP's settings.",
        0, 34, 166, 380, 40, 0);
    add(L"STATIC", portNote.c_str(), 0, 16, 212, 398, 34, ID_NOTE);
    add(L"BUTTON", L"Save", WS_TABSTOP | BS_DEFPUSHBUTTON, 246, 250, 80, 26, IDOK);
    add(L"BUTTON", L"Cancel", WS_TABSTOP, 334, 250, 80, 26, IDCANCEL);
    DWORD open = 1, len = sizeof(open);
    RegGetValueW(HKEY_CURRENT_USER, REG_KEY, L"OpenBrowser", RRF_RT_REG_DWORD, nullptr, &open, &len);
    CheckDlgButton(w, ID_BROWSER, open ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(w, ID_REMOTE, allowsRemote() ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(w, ID_LOGIN, startsAtLogin() ? BST_CHECKED : BST_UNCHECKED);
    settingsWindow = w;
    ShowWindow(w, SW_SHOW);
    SetForegroundWindow(w);
    SetFocus(port);
    SendMessageW(port, EM_SETSEL, 0, -1);
}

// --- the program -------------------------------------------------------------

static LRESULT CALLBACK windowProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == taskbarCreated && msg) { // Explorer restarted
        updateIcon(NIM_ADD);
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        switch (LOWORD(lp)) {
        case WM_LBUTTONDBLCLK:
            openUI();
            break;
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case WM_CONTEXTMENU:
            showMenu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
            break;
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_OPEN:
            openUI();
            break;
        case ID_MEDIA:
            ShellExecuteW(nullptr, L"open", media.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case ID_SETTINGS:
            showSettings();
            break;
        case ID_QUIT:
            quit();
            break;
        }
        return 0;
    case WM_SHOW_UI:
        openUI();
        return 0;
    case WM_OUTPUT: {
        auto* s = (std::string*)lp;
        onOutput(*s);
        delete s;
        return 0;
    }
    case WM_ENDED:
        onEnded((DWORD)wp);
        return 0;
    case WM_TIMER:
        KillTimer(w, wp);
        if (!quitting && !frontDoor) {
            start(0, false);
        }
        return 0;
    case WM_CLOSE: // --quit
        quit();
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (wp && frontDoor) { // logging out: Windows ends us when this returns
            quitting = true;
            ShutdownBlockReasonCreate(w, L"FPP is stopping");
            if (askToStop()) {
                WaitForSingleObject(frontDoor, 20000);
            }
        }
        return 0;
    case WM_DESTROY:
        updateIcon(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    bool endOther = false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--quit") {
            endOther = true;
        } else if (a == L"--no-open") {
            noOpen = true;
        } else if (a == L"--media" && i + 1 < argc) {
            media = argv[++i];
        }
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\FPPLauncher");
    bool running = mutex && GetLastError() == ERROR_ALREADY_EXISTS || !mutex;
    if (endOther || running) {
        HWND other = nullptr;
        for (int i = 0; running && !other && i < 20; i++) { // it may only be starting, or ending
            other = FindWindowW(CLASS_NAME, nullptr);
            if (!other) {
                Sleep(100);
            }
        }
        if (!other) {
            return running && endOther ? 1 : 0;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(other, &pid);
        if (!endOther) {
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_SHOW_UI, 0, 0);
            return 0;
        }
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(other, WM_CLOSE, 0, 0);
        return h && WaitForSingleObject(h, 50000) == WAIT_OBJECT_0 ? 0 : 1;
    }

    wchar_t path[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, path, (DWORD)std::size(path));
    appDir = path;
    appDir.resize(appDir.find_last_of(L'\\'));
    if (media.empty()) {
        media = regString(REG_KEY, L"MediaFolder");
    }
    if (media.empty()) {
        PWSTR local = nullptr;
        if (SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local) == S_OK) {
            media = std::wstring(local) + L"\\FPP";
        }
        CoTaskMemFree(local);
    }
    std::replace(media.begin(), media.end(), L'/', L'\\');
    for (const wchar_t* d : { L"\\logs", L"\\cache" }) {
        int e = SHCreateDirectoryExW(nullptr, (media + d).c_str(), nullptr);
        if (e != ERROR_SUCCESS && e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) {
            message(L"FPP could not make its media folder:\n\n" + media);
            return 1;
        }
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    WNDCLASSW c = {};
    c.hInstance = instance;
    c.lpszClassName = CLASS_NAME;
    c.lpfnWndProc = windowProc;
    RegisterClassW(&c);
    c.lpszClassName = L"FPPSettings";
    c.lpfnWndProc = settingsProc;
    c.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&c);
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // Not a message-only window: those get neither WM_ENDSESSION nor
    // TaskbarCreated.
    window = CreateWindowW(CLASS_NAME, L"FPP", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);

    setUpEnvironment();
    openLog();
    updateIcon(NIM_ADD);
    start(0, openBrowser());

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!settingsWindow || !IsDialogMessageW(settingsWindow, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return 0;
}
