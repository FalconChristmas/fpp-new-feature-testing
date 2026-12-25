/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "fpp-pch.h"

#include "../common_mini.h" // FPPstrerror() -- needed directly for NOPCH builds

#include <sys/ioctl.h>
#include <algorithm>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#ifndef PLATFORM_WINDOWS
#include <termios.h>
#endif
#include <unistd.h>

#include "../Warnings.h"
#include "../common.h"
#include "../log.h"
#include "../util/GPIOUtils.h"
#include "serialutil.h"
#include "ChannelOutputSetup.h"

#ifdef PLATFORM_WINDOWS
#include "../win32/WinSerial.h"
#elif defined(PLATFORM_OSX)
#include <IOKit/serial/ioss.h>
#else
// The following is in asm-generic/termios.h, but including that in a C++
// program causes errors.  The Qt developers worked around this by including
// the following struct definition and #define's manually:
// https://codereview.qt-project.org/#/c/125161/6/src/serialport/qserialport_unix.cpp,unified

struct termios2 {
    tcflag_t c_iflag; /* input mode flags */
    tcflag_t c_oflag; /* output mode flags */
    tcflag_t c_cflag; /* control mode flags */
    tcflag_t c_lflag; /* local mode flags */
    cc_t c_line;      /* line discipline */
    cc_t c_cc[19];    /* control characters */
    speed_t c_ispeed; /* input speed */
    speed_t c_ospeed; /* output speed */
};

#ifndef TCGETS2
#define TCGETS2 _IOR('T', 0x2A, struct termios2)
#endif

#ifndef TCSETS2
#define TCSETS2 _IOW('T', 0x2B, struct termios2)
#endif

#ifndef BOTHER
#define BOTHER 0010000
#endif
#endif

/*
 * Portions of code based on work found in xLights/serial_posix.cpp
 * by Matt Brown and Joachim Buermann.
 */

#ifndef PLATFORM_WINDOWS
speed_t SerialGetBaudRate(int baud) {
    switch (baud) {
    case 9600:
        return B9600;
    case 19200:
        return B19200;
    case 57600:
        return B57600;
    case 115200:
        return B115200;
    case 230400:
        return B230400;
#ifdef __linux__
    case 1000000:
        return B1000000;
#endif
    default:
        return B38400;
    }
}
#endif

// Shared, so a write still running on an output's thread when the output
// closes its port (USBDMX closes before stopping the thread) keeps the backend
// alive until it returns.
static std::mutex backendsLock;
static std::map<int, std::shared_ptr<SerialPortBackend>> backends;

static std::shared_ptr<SerialPortBackend> getBackend(int fd) {
    std::lock_guard<std::mutex> l(backendsLock);
    auto it = backends.find(fd);
    return it == backends.end() ? nullptr : it->second;
}

int SerialAttachBackend(SerialPortBackend* backend) {
    // a real descriptor, so the fd >= 0 checks callers make hold and nothing
    // else can be handed the same number while the backend lives; a stray
    // write() to it is discarded
    int fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        delete backend;
        return -1;
    }
    std::lock_guard<std::mutex> l(backendsLock);
    backends[fd].reset(backend);
    return fd;
}

// The kernel console carries boot messages and a login prompt.  On a
// PocketBeagle 2 it is ttyS2, the name a PocketBeagle cape used for DMX, so a
// config carried over from one would otherwise mix lighting data into it.
bool SerialIsConsole(const char* device) {
#ifndef __linux__
    return false;
#else
    char resolved[PATH_MAX];
    if (!realpath(device, resolved)) {
        return false;
    }
    const char* name = strrchr(resolved, '/');
    name = name ? name + 1 : resolved;
    FILE* f = fopen("/sys/class/tty/console/active", "r");
    if (!f) {
        return false;
    }
    char con[64];
    bool found = false;
    while (!found && fscanf(f, "%63s", con) == 1) {
        found = strcmp(con, name) == 0;
    }
    fclose(f);
    return found;
#endif
}

// Opens and sets up a port.  Raises no warning, so a port that went away can be
// tried again and again: on failure it returns -1 with the reason in error.
static int openPort(const char* device, int baud, const char* mode, bool output, std::string& error) {
#ifdef PLATFORM_WINDOWS
    SerialPortBackend* port = OpenWinSerialPort(device, baud, mode, error);
    if (!port) {
        error = "could not open serial port (" + error + ")";
        return -1;
    }
    return SerialAttachBackend(port);
#else
    int fd = 0;
    struct termios tty;
    speed_t adjustedBaud = SerialGetBaudRate(baud);

    fd = open(device, (output ? O_RDWR : O_RDONLY) | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        // errno has to be captured before LogErr, which can clobber it
        int err = errno;
        error = std::string("could not open serial port (") + FPPstrerror(err) + ")";
        return -1;
    }

    if (ioctl(fd, TIOCEXCL) == -1) {
        error = "could not set serial port to exclusive mode (in use by another process?)";
        close(fd);
        return -1;
    }

    if (tcgetattr(fd, &tty) == -1) {
        error = "could not read serial port attributes";
        close(fd);
        return -1;
    }

    if (cfsetspeed(&tty, adjustedBaud) == -1) {
        error = "could not set serial port speed";
        close(fd);
        return -1;
    }

    // Raw mode first: cfmakeraw() resets the character size to 8 bits and
    // clears parity, so applied after the mode below it turned "7E1" or "8E1"
    // into 8N1.
    cfmakeraw(&tty);

    tty.c_cflag &= ~CSIZE;
    switch (mode[0]) {
    case '5':
        tty.c_cflag |= CS5;
        break;
    case '6':
        tty.c_cflag |= CS6;
        break;
    case '7':
        tty.c_cflag |= CS7;
        break;
    default:
        tty.c_cflag |= CS8;
        break;
    }

    switch (mode[1]) {
    case 'N':
        tty.c_cflag &= ~PARENB;
        break;
    case 'O':
        tty.c_cflag |= PARENB;
        tty.c_cflag |= PARODD;
        break;
    case 'E':
        tty.c_cflag |= PARENB;
        tty.c_cflag &= ~PARODD;
        break;
    }

    switch (mode[2]) {
    case '2':
        tty.c_cflag |= CSTOPB;
        break;
    default:
        tty.c_cflag &= ~CSTOPB;
        break;
    }

    tty.c_cc[VMIN] = 0;
    tty.c_cc[VTIME] = 0;
    if (!output) {
        tty.c_iflag |= BRKINT;
    }

    if (tcsetattr(fd, TCSANOW, &tty) == -1) {
        error = "could not set serial port attributes";
        close(fd);
        return -1;
    }

    if ((adjustedBaud == B38400) &&
        (baud != 38400)) {
        LogInfo(VB_CHANNELOUT, "%s: Using custom baud rate of %d\n", device, baud);

#ifdef PLATFORM_OSX
        // The requested rate itself: on macOS B38400 is the number 38400,
        // so passing adjustedBaud ran every non-table rate at 38400.
        speed_t speed = baud;
        if (ioctl(fd, IOSSIOSPEED, &speed) == -1) {
            error = "could not set custom baud rate";
            close(fd);
            return -1;
        }
#else
        struct termios2 tio;

        if (ioctl(fd, TCGETS2, &tio) < 0) {
            error = "could not read serial port attributes";
            close(fd);
            return -1;
        }

        tio.c_cflag &= ~CBAUD;
        tio.c_cflag |= BOTHER;
        tio.c_ispeed = baud;
        tio.c_ospeed = baud;

        if (ioctl(fd, TCSETS2, &tio) < 0) {
            error = "could not set custom baud rate";
            close(fd);
            return -1;
        }
#endif
    }

    return fd;
#endif
}

/*
 *
 * Example: SerialOpen("/dev/ttyUSB0", 115200, "N81");
 */
int SerialOpen(const char* device, int baud, const char* mode, bool output, bool configurePin, const char* desc) {
    if (strlen(mode) != 3) {
        LogErr(VB_CHANNELOUT, "%s: Invalid Serial Port Mode: %s\n", device, mode);
        AddOutputConfigWarning(38, std::string(device) + ": invalid serial port mode '" + mode + "'");
        return -1;
    }
#ifndef PLATFORM_WINDOWS
    if (SerialIsConsole(device)) {
        // the console is set on the kernel command line, so the config has
        // to change; like the other open failures here it comes down when
        // the output's config is next loaded (see AddOutputConfigWarning)
        LogErr(VB_CHANNELOUT, "%s: is the system console, not opening it\n", device);
        AddOutputConfigWarning(38, std::string(device) + ": is the system console and cannot be used for channel data");
        return -1;
    }
    // some devices may multiplex pins and need to
    // specifically configure the output pin as a uart instead of gpio
    char buf[256];
    if (output) {
        snprintf(buf, sizeof(buf), "%s-tx", &device[5]); // "ttyS1-tx" or "ttyUSB0-tx"
    } else {
        snprintf(buf, sizeof(buf), "%s-rx", &device[5]); // "ttyS1-rx" or "ttyUSB0-rx"
    }
    if (configurePin && strncmp(device, "/dev/ttyUSB", 11) != 0) {
        // don't attempt to configure USB uarts  as they wouldn't have a pin.
        // Nor anything else with no UART pin: a USB adapter named by its
        // stable /dev/serial/by-id path, or a ttyACM, finds no pin, and
        // configuring the empty placeholder raises a warning banner.
        const PinCapabilities& pin = PinCapabilities::getPinByUART(buf);
        if (pin.ptr()) {
            pin.configPin("uart", output, desc);
        }
    }
#endif

    std::string error;
    int fd = openPort(device, baud, mode, output, error);
    if (fd < 0) {
        LogErr(VB_CHANNELOUT, "%s: %s\n", device, error.c_str());
        AddOutputConfigWarning(38, std::string(device) + ": " + error);
    }
    return fd;
}
int SerialOpen(const char* device, int baud, const char* mode, bool output) {
    return SerialOpen(device, baud, mode, output, true, "");
}
// Ports that are opened again when their adapter comes back; see
// SerialKeepOpen().  The port's fd keeps its number for as long as the output
// has it.  While the adapter is away it stands for /dev/null: the dead port
// has to be closed, because the kernel gives a returning adapter a new name
// (ttyUSB1) while anything still holds the old one.
struct KeptPort {
    uint64_t opened = 0; // tells one opening of the port from the next
    int reopens = 0;
    std::string device;
    std::string mode;
    std::string desc;
    std::string usbId; // where the adapter is plugged in
    int baud = 0;
    bool rtsReset = false;
    bool lost = false;
    bool released = false;

    std::string warning() const {
        return desc + ": " + device + " is disconnected. It will be used again when it is back.";
    }
};

// Never destroyed: an output may still be sending while fppd exits.
struct KeptPorts {
    std::mutex lock; // everything but threadLock and thread
    std::condition_variable changed;
    std::map<int, KeptPort> ports;
    uint64_t opens = 0;
    bool stop = false;

    std::mutex threadLock; // held to start and stop the thread, before lock
    std::thread thread;
};
static KeptPorts& kept = *new KeptPorts();

static constexpr int REOPEN_INTERVAL_MS = 1000;

// The errors a tty answers with once its adapter is gone.
static bool isGone(int err) {
    return err == EIO || err == ENXIO || err == ENODEV;
}

// False while the port on fd is waiting for its adapter.  opened identifies the
// port for portFailed(), 0 for one that isn't kept.
static bool portUsable(int fd, uint64_t& opened) {
    std::lock_guard<std::mutex> l(kept.lock);
    auto it = kept.ports.find(fd);
    opened = it == kept.ports.end() ? 0 : it->second.opened;
    return it == kept.ports.end() || !it->second.lost;
}

// The kept port was found dead.  opened is what portUsable() gave before it was
// used, so an error from the old port says nothing about a new one on the fd.
static void portFailed(int fd, uint64_t opened) {
    if (!opened) {
        return;
    }
    std::string device, warning;
    {
        std::lock_guard<std::mutex> l(kept.lock);
        auto it = kept.ports.find(fd);
        if (it == kept.ports.end() || it->second.opened != opened || it->second.lost) {
            return;
        }
        it->second.lost = true;
        device = it->second.device;
        warning = it->second.warning();
        // inside the lock, so SerialClose() cannot take it down first
        WarningHolder::AddWarning(38, warning);
    }
    LogWarn(VB_CHANNELOUT, "%s\n", warning.c_str());
    kept.changed.notify_all();
}

// Which USB socket and interface a tty's adapter is on, e.g. "1-1.2:1.0"; empty
// for anything that isn't a USB adapter, and where the system doesn't say.
static std::string usbIdOf(const std::string& device) {
#ifdef __linux__
    std::error_code ec;
    std::string name = std::filesystem::canonical(device, ec).filename();
    if (ec) {
        return "";
    }
    std::filesystem::path sys = std::filesystem::canonical("/sys/class/tty/" + name + "/device", ec);
    if (ec) {
        return "";
    }
    std::string id;
    for (auto& part : sys) {
        std::string p = part;
        size_t dash = p.find('-');
        size_t colon = p.find(':');
        if (!p.empty() && isdigit(p[0]) && dash != std::string::npos && colon != std::string::npos && dash < colon) {
            id = p;
        }
    }
    if (!id.empty()) {
        // some adapters have several ports on one interface
        std::string port = GetFileContents((sys / "port_number").string());
        TrimWhiteSpace(port);
        if (!port.empty()) {
            id += "#" + port;
        }
    }
    return id;
#else
    return "";
#endif
}

// The device to try for a lost port.  ttyUSB names are given out in the order
// adapters appear, so when several drop off together (a hub, a power dip) they
// can come back under each other's names, and the name alone would send one
// output's data to another's fixtures.  Empty if only another port's adapter is
// there.  others are the usbIds of the other kept ports.
static std::string deviceFor(const KeptPort& port, const std::vector<std::string>& others) {
    if (port.usbId.empty() || port.device.compare(0, 12, "/dev/serial/") == 0) {
        return port.device; // this name belongs to the adapter or its socket
    }
#ifdef __linux__
    std::string there = usbIdOf(port.device);
    if (there == port.usbId) {
        return port.device;
    }
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator("/sys/class/tty", ec)) {
        std::string name = e.path().filename();
        if ((name.compare(0, 6, "ttyUSB") == 0 || name.compare(0, 6, "ttyACM") == 0) && usbIdOf("/dev/" + name) == port.usbId) {
            return "/dev/" + name;
        }
    }
    // plugged into another socket, unless that's where another port's belongs
    if (!there.empty() && std::find(others.begin(), others.end(), there) == others.end()) {
        return port.device;
    }
#endif
    return "";
}

// Closes a lost port, keeping its fd number.  kept.lock is held.
static std::shared_ptr<SerialPortBackend> releasePort(int fd) {
    std::shared_ptr<SerialPortBackend> old;
#ifdef PLATFORM_WINDOWS
    // the fd is /dev/null already, see SerialAttachBackend()
    std::lock_guard<std::mutex> l(backendsLock);
    auto it = backends.find(fd);
    if (it != backends.end()) {
        old = std::move(it->second);
        backends.erase(it);
    }
#else
    int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (null >= 0) {
        tcflush(fd, TCOFLUSH);
        dup2(null, fd);
        close(null);
    }
#endif
    return old;
}

// Puts a newly opened port in the place of fd and closes newFd.  kept.lock is
// held.
static void replacePort(int fd, int newFd) {
#ifdef PLATFORM_WINDOWS
    std::lock_guard<std::mutex> l(backendsLock);
    backends[fd] = std::move(backends[newFd]);
    backends.erase(newFd);
#else
    dup2(newFd, fd);
#endif
    close(newFd);
}

static bool portIsGone(int fd) {
    if (auto b = getBackend(fd)) {
        return b->gone();
    }
#ifndef PLATFORM_WINDOWS
    struct termios tty;
    return tcgetattr(fd, &tty) == -1 && isGone(errno);
#else
    return false;
#endif
}

static void reopenPort(int fd, const KeptPort& port, const std::vector<std::string>& others) {
    std::string device = deviceFor(port, others);
    if (device.empty()) {
        return;
    }
    std::string error;
    int newFd = openPort(device.c_str(), port.baud, port.mode.c_str(), true, error);
    if (newFd < 0) {
        LogDebug(VB_CHANNELOUT, "%s: %s\n", device.c_str(), error.c_str());
        return;
    }
    if (port.rtsReset) {
        SerialResetRTS(newFd);
    }
    std::string usbId = usbIdOf(device);
    {
        std::lock_guard<std::mutex> l(kept.lock);
        auto it = kept.ports.find(fd);
        if (it != kept.ports.end() && it->second.opened == port.opened) {
            replacePort(fd, newFd);
            newFd = -1;
            it->second.opened = ++kept.opens;
            it->second.reopens++;
            it->second.usbId = usbId;
            it->second.lost = false;
            it->second.released = false;
            WarningHolder::RemoveWarning(38, port.warning());
        }
    }
    if (newFd >= 0) {
        SerialClose(newFd); // the output was closed meanwhile
        return;
    }
    LogInfo(VB_CHANNELOUT, "%s: %s is back%s%s\n", port.desc.c_str(), port.device.c_str(),
            device == port.device ? "" : " as ", device == port.device ? "" : device.c_str());
}

static void keepPortsOpen() {
    SetThreadName("FPP-SerialPorts");
    std::unique_lock<std::mutex> l(kept.lock);
    while (!kept.stop) {
        // Worked on as a copy: opening a port can take a while, and outputs
        // need the lock to send.
        std::map<int, KeptPort> ports = kept.ports;
        l.unlock();
        for (auto& [fd, port] : ports) {
            if (!port.lost && portIsGone(fd)) {
                portFailed(fd, port.opened);
            }
        }
        std::vector<std::shared_ptr<SerialPortBackend>> old; // closed outside the lock
        l.lock();
        for (auto& [fd, port] : kept.ports) {
            if (port.lost && !port.released) {
                old.push_back(releasePort(fd));
                port.released = true;
            }
        }
        ports = kept.ports;
        l.unlock();
        old.clear();
        for (auto& [fd, port] : ports) {
            if (port.lost) {
                std::vector<std::string> others;
                for (auto& [ofd, o] : ports) {
                    if (ofd != fd && !o.usbId.empty()) {
                        others.push_back(o.usbId);
                    }
                }
                reopenPort(fd, port, others);
            }
        }
        l.lock();
        kept.changed.wait_for(l, std::chrono::milliseconds(REOPEN_INTERVAL_MS), [] {
            return kept.stop || std::any_of(kept.ports.begin(), kept.ports.end(),
                                            [](auto& p) { return p.second.lost && !p.second.released; });
        });
    }
}

void SerialKeepOpen(int fd, const char* device, int baud, const char* mode, const char* desc) {
    if (fd < 0) {
        return;
    }
    KeptPort port;
    port.device = device;
    port.baud = baud;
    port.mode = mode;
    port.desc = desc;
    port.usbId = usbIdOf(device);
    std::lock_guard<std::mutex> t(kept.threadLock);
    {
        std::lock_guard<std::mutex> l(kept.lock);
        port.opened = ++kept.opens;
        kept.ports[fd] = port;
        kept.stop = false;
    }
    if (!kept.thread.joinable()) {
        kept.thread = std::thread(keepPortsOpen);
    }
}

int SerialReopenCount(int fd) {
    std::lock_guard<std::mutex> l(kept.lock);
    auto it = kept.ports.find(fd);
    return it == kept.ports.end() ? 0 : it->second.reopens;
}

// The port is being closed for good.
static void forgetPort(int fd) {
    {
        std::lock_guard<std::mutex> l(kept.lock);
        auto it = kept.ports.find(fd);
        if (it == kept.ports.end()) {
            return;
        }
        if (it->second.lost) {
            WarningHolder::RemoveWarning(38, it->second.warning());
        }
        kept.ports.erase(it);
    }
    std::lock_guard<std::mutex> t(kept.threadLock);
    {
        std::lock_guard<std::mutex> l(kept.lock);
        if (!kept.ports.empty()) {
            return;
        }
        kept.stop = true;
    }
    kept.changed.notify_all();
    if (kept.thread.joinable()) {
        kept.thread.join();
    }
}

int SerialClose(int fd) {
    if (fd < 0)
        return -1;

    forgetPort(fd);

    bool isBackend = false;
    {
        std::lock_guard<std::mutex> l(backendsLock);
        isBackend = backends.erase(fd) != 0;
    }
#ifndef PLATFORM_WINDOWS
    if (!isBackend) {
        tcflush(fd, TCOFLUSH);
    }
#endif

    return close(fd);
}

int SerialSendBreak(int fd, int duration) {
    uint64_t opened;
    if (!portUsable(fd, opened)) {
        return -1;
    }
    if (auto b = getBackend(fd)) {
        b->sendBreak(duration);
        return 0;
    }
#ifndef PLATFORM_WINDOWS
    ioctl(fd, TIOCSBRK);
    usleep(duration);
    ioctl(fd, TIOCCBRK);
#endif

    return 0;
}

int SerialResetRTS(int fd) {
    {
        std::lock_guard<std::mutex> l(kept.lock);
        auto it = kept.ports.find(fd);
        if (it != kept.ports.end()) {
            it->second.rtsReset = true;
        }
    }
    if (getBackend(fd)) {
        return 0;
    }
#ifndef PLATFORM_WINDOWS
    int CtrlFlag = TIOCM_RTS;
    if (ioctl(fd, TIOCMBIC, &CtrlFlag) < 0) {
        LogErr(VB_CHANNELOUT, "Error clearing RTS \n");
        return -1;
    }
#endif

    return 0;
}

int SerialWriteAll(int fd, const void* data, int len, int timeoutMs) {
    if (fd < 0) {
        return -1;
    }
    uint64_t opened;
    if (!portUsable(fd, opened)) {
        return -1;
    }
    if (auto b = getBackend(fd)) {
        int w = b->write((const uint8_t*)data, len, timeoutMs);
        if (w < 0 && isGone(errno)) {
            portFailed(fd, opened);
        }
        return w;
    }
    const char* buf = (const char*)data;
    uint64_t deadline = GetMonotonicTimeMS() + timeoutMs;
    int sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, buf + sent, len - sent);
        if (w > 0) {
            sent += w;
            continue;
        }
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            if (isGone(errno)) {
                portFailed(fd, opened);
            }
            break;
        }
        long long left = (long long)deadline - (long long)GetMonotonicTimeMS();
        if (left <= 0) {
            break;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        poll(&pfd, 1, (int)std::min<long long>(left, 100));
    }
    return sent;
}

int SerialWrite(int fd, const void* data, int len) {
    uint64_t opened;
    if (!portUsable(fd, opened)) {
        return -1;
    }
    auto b = getBackend(fd);
    int w = b ? b->write((const uint8_t*)data, len, 0) : write(fd, data, len);
    if (w < 0 && isGone(errno)) {
        portFailed(fd, opened);
    }
    return w;
}

int SerialQueuedBytes(int fd) {
    if (auto b = getBackend(fd)) {
        return b->queued();
    }
#ifndef PLATFORM_WINDOWS
    int queued = 0;
    if (ioctl(fd, TIOCOUTQ, &queued) == 0) {
        return queued;
    }
#endif
    return 0;
}

bool SerialWaitDrained(int fd, int timeoutMs) {
    if (auto b = getBackend(fd)) {
        return b->waitDrained(timeoutMs);
    }
    uint64_t deadline = GetMonotonicTimeMS() + timeoutMs;
    while (true) {
        if (SerialQueuedBytes(fd) <= 0) {
            return true;
        }
        if (GetMonotonicTimeMS() >= deadline) {
            return false;
        }
        usleep(500);
    }
}
