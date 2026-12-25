#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#include <string>
#include <vector>
#include "fpp-json-fwd.h"

#include "ThreadedChannelOutput.h"

class UDMXOutput : public ThreadedChannelOutput {
public:
    UDMXOutput(unsigned int startChannel, unsigned int channelCount);
    virtual ~UDMXOutput();

    virtual int Init(Json::Value config) override;

    virtual int Close(void) override;

    virtual int RawSendData(unsigned char* channelData) override;
    virtual void WaitTimedOut() override;

    virtual void DumpConfig(void) override;

    virtual void GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) override;

private:

    char m_outputData[513];
    int m_dataOffset;

    struct libusb_context* m_ctx{nullptr};
    struct libusb_device* m_device{nullptr};
    struct libusb_device_handle* m_handle{nullptr};

    bool isValidDevice(const struct libusb_device_descriptor* desc) const;

    // The dongle was unplugged, or dropped off the bus.  Both run on the output
    // thread, which has the handle to itself from Init() to Close().
    void Disconnected(const char* why);
    void Reconnect();
    std::vector<std::string> ConnectedPaths() const;
    std::string m_wanted;  // configured serial or path, empty for the first found
    std::string m_path;    // of the dongle in use
    std::string m_warning; // up while it is away
    std::vector<std::string> m_others; // paths of those there when it went away
    uint64_t m_nextTry = 0;
    uint64_t m_lastGood = 0; // last transfer that worked on this handle

    void FindDevice(const std::string& wanted);
    std::string GetDevicePath(struct libusb_device* dev) const;
    std::string GetSysfsSerial(const std::string& path) const;
    std::string GetDeviceSerial(struct libusb_device* dev,
                                const struct libusb_device_descriptor* desc) const;
};
