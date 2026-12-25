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

#include "WinSerial.h"
#include "include/fpp_posix.h"
#include "../channeloutput/serialutil.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace {

// A COM port behind a queue and a writer thread.  WriteFile() on a port returns
// only when the bytes have gone out, where a write to a non-blocking tty takes
// what fits in its buffer and returns; outputs write from the frame loop and
// count on the second.
class WinSerialPort : public SerialPortBackend {
public:
    explicit WinSerialPort(HANDLE h) :
        m_port(h), m_thread([this] { run(); }) {}

    ~WinSerialPort() override {
        {
            std::lock_guard<std::mutex> l(m_lock);
            m_quit = true;
            m_queue.clear();
        }
        m_changed.notify_all();
        PurgeComm(m_port, PURGE_TXABORT | PURGE_TXCLEAR); // ends a write in progress
        m_thread.join();
        CloseHandle(m_port);
    }

    int write(const uint8_t* data, int len, int timeoutMs) override {
        std::unique_lock<std::mutex> l(m_lock);
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        int taken = 0;
        while (taken < len && !m_failed) {
            int room = (int)(CAPACITY - std::min(CAPACITY, m_queue.size()));
            if (room == 0) {
                if (timeoutMs <= 0 || m_changed.wait_until(l, deadline) == std::cv_status::timeout) {
                    break;
                }
                continue;
            }
            int n = std::min(room, len - taken);
            m_queue.insert(m_queue.end(), data + taken, data + taken + n);
            taken += n;
            m_changed.notify_all();
        }
        if (m_failed) {
            errno = EIO;
            return taken ? taken : -1;
        }
        return taken;
    }

    void sendBreak(int us) override {
        waitDrained(1000);
        SetCommBreak(m_port);
        usleep(us);
        ClearCommBreak(m_port);
    }

    bool waitDrained(int timeoutMs) override {
        std::unique_lock<std::mutex> l(m_lock);
        return m_changed.wait_for(l, std::chrono::milliseconds(timeoutMs),
                                  [this] { return m_failed || (m_queue.empty() && !m_writing); });
    }

    int queued() override {
        std::lock_guard<std::mutex> l(m_lock);
        return (int)(m_queue.size() + m_writing);
    }

    bool gone() override {
        std::lock_guard<std::mutex> l(m_lock);
        DWORD errors = 0;
        // only between writes: the port answers one call at a time
        return m_failed || (m_queue.empty() && !m_writing && !ClearCommError(m_port, &errors, nullptr));
    }

private:
    // As much as a Linux tty buffers.
    static constexpr size_t CAPACITY = 4096;

    void run() {
        std::vector<uint8_t> out;
        std::unique_lock<std::mutex> l(m_lock);
        while (true) {
            m_changed.wait(l, [this] { return m_quit || !m_queue.empty(); });
            if (m_quit) {
                return;
            }
            out.swap(m_queue);
            m_queue.clear();
            m_writing = out.size();
            m_changed.notify_all();
            l.unlock();
            DWORD done = 0;
            size_t at = 0;
            bool ok = true;
            while (at < out.size() && (ok = WriteFile(m_port, out.data() + at, (DWORD)(out.size() - at), &done, nullptr)) && done) {
                at += done;
            }
            l.lock();
            m_writing = 0;
            // An adapter that was unplugged: later writes report the error.
            m_failed = m_failed || (!ok && !m_quit);
            m_changed.notify_all();
        }
    }

    HANDLE m_port;
    std::mutex m_lock;
    std::condition_variable m_changed;
    std::vector<uint8_t> m_queue;
    size_t m_writing = 0;
    bool m_quit = false;
    bool m_failed = false;
    std::thread m_thread; // last: it uses everything above
};

} // namespace

SerialPortBackend* OpenWinSerialPort(const std::string& device, int baud, const char* mode, std::string& error) {
    std::string name = device;
    if (name.compare(0, 5, "/dev/") == 0) {
        name = name.substr(5);
    }
    // The \\.\ form is the only one that reaches COM10 and up.
    HANDLE h = CreateFileA(("\\\\.\\" + name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        error = e == ERROR_ACCESS_DENIED    ? "in use by another program"
                : e == ERROR_FILE_NOT_FOUND ? "no such port"
                                            : "error " + std::to_string(e);
        return nullptr;
    }
    DCB dcb = {};
    dcb.DCBlength = sizeof(dcb);
    bool ok = GetCommState(h, &dcb);
    dcb.BaudRate = baud;
    dcb.fBinary = TRUE;
    dcb.ByteSize = (BYTE)(mode[0] >= '5' && mode[0] <= '8' ? mode[0] - '0' : 8);
    dcb.Parity = mode[1] == 'O' ? ODDPARITY : mode[1] == 'E' ? EVENPARITY : NOPARITY;
    dcb.fParity = dcb.Parity != NOPARITY;
    dcb.StopBits = mode[2] == '2' ? TWOSTOPBITS : ONESTOPBIT;
    dcb.fOutxCtsFlow = dcb.fOutxDsrFlow = dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = dcb.fInX = dcb.fErrorChar = dcb.fNull = dcb.fAbortOnError = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE; // both raised by opening a tty
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    COMMTIMEOUTS t = {};
    t.ReadIntervalTimeout = MAXDWORD;
    ok = ok && SetCommState(h, &dcb) && SetCommTimeouts(h, &t);
    if (!ok) {
        error = "it does not take " + std::to_string(baud) + " baud, " + mode;
        CloseHandle(h);
        return nullptr;
    }
    return new WinSerialPort(h);
}
