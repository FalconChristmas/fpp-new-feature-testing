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
#include "fpp-pch.h"

#include "DesktopOpus.h"

#include <algorithm>
#include <arpa/inet.h>
#include <ctime>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "DesktopPacedDevice.h"
#include "GStreamerOut.h"
#include "log.h"

namespace {
constexpr int kPayload = 96;
constexpr int kDscp = 34;
constexpr int kMulticastTtl = 4;
constexpr uint32_t kSendFrames = DesktopOpus::RATE / 100;

int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

bool Address(const std::string& ip, bool* multicast) {
    struct in_addr a;
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) {
        return false;
    }
    *multicast = IN_MULTICAST(ntohl(a.s_addr));
    return true;
}

// A pipeline, playing until it goes.
class Pipeline {
public:
    ~Pipeline() { Close(); }

    bool Parse(const std::string& text, std::string* error) {
        GStreamerOutput::EnsureGStreamerInit();
        LogDebug(VB_MEDIAOUT, "Opus stream: %s\n", text.c_str());
        GError* e = nullptr;
        m_pipeline = gst_parse_launch(text.c_str(), &e);
        if (e) {
            *error = e->message;
            g_error_free(e);
            Close();
            return false;
        }
        GstClock* clock = gst_system_clock_obtain();
        gst_pipeline_use_clock(GST_PIPELINE(m_pipeline), clock);
        gst_object_unref(clock);
        return true;
    }
    // The element with this name, for the caller to unref.
    GstElement* Element(const char* name) { return gst_bin_get_by_name(GST_BIN(m_pipeline), name); }
    void Set(const char* element, const char* property, const std::string& value) {
        if (GstElement* e = Element(element)) {
            g_object_set(e, property, value.c_str(), NULL);
            gst_object_unref(e);
        }
    }
    bool Play(std::string* error) {
        if (gst_element_set_state(m_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
            *error = "it did not start";
            Good(error);
            return false;
        }
        return true;
    }
    bool Good(std::string* why) {
        GstBus* bus = gst_element_get_bus(m_pipeline);
        GstMessage* m = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        gst_object_unref(bus);
        if (!m) {
            return true;
        }
        GError* e = nullptr;
        gst_message_parse_error(m, &e, nullptr);
        *why = e ? e->message : "unknown error";
        g_clear_error(&e);
        gst_message_unref(m);
        return false;
    }
    void Close() {
        if (m_pipeline) {
            gst_element_set_state(m_pipeline, GST_STATE_NULL);
            gst_object_unref(m_pipeline);
            m_pipeline = nullptr;
        }
    }

private:
    GstElement* m_pipeline = nullptr;
};

class OpusSender : public DesktopPacedDevice {
public:
    OpusSender(const DesktopOpus::Settings& s, RenderFn render, void* ctx) :
        DesktopPacedDevice(s.id, s.name, DesktopOpus::RATE, kSendFrames, render, ctx) {
    }
    ~OpusSender() override {
        Stop();
        if (m_src) {
            gst_object_unref(m_src);
        }
    }

    bool Connect(const DesktopOpus::Settings& s, std::string* error) {
        bool multicast = false;
        if (s.port < 1 || s.port > 65535 || !Address(s.destIP, &multicast)) {
            *error = "'" + s.destIP + "' is not an address to send to";
            return false;
        }
        // The times are counted, not measured, so the far end sees no jitter
        // but the network's.
        std::string text = "appsrc name=src format=time is-live=true block=false max-time=200000000 leaky-type=downstream "
                           "caps=audio/x-raw,format=F32LE,layout=interleaved,rate=48000,channels=2 "
                           "! audioconvert ! audio/x-raw,channels=" + std::to_string(s.channels == 1 ? 1 : 2) +
                           " ! opusenc frame-size=20 bitrate=" + std::to_string(std::clamp(s.bitrate, 6000, 512000)) +
                           " dtx=" + (s.dtx ? "true" : "false") + " inband-fec=" + (s.fec ? "true" : "false") +
                           " packet-loss-percentage=" + std::to_string(std::clamp(s.packetLoss, 0, 100)) +
                           " ! rtpopuspay pt=" + std::to_string(kPayload) +
                           " ! udpsink name=sink sync=false async=false port=" + std::to_string(s.port) +
                           " qos-dscp=" + std::to_string(kDscp) + " ttl-mc=" + std::to_string(kMulticastTtl);
        if (!m_pipeline.Parse(text, error)) {
            return false;
        }
        m_pipeline.Set("sink", "host", s.destIP);
        if (multicast && !s.interface.empty()) {
            m_pipeline.Set("sink", "multicast-iface", s.interface);
        }
        m_src = m_pipeline.Element("src");
        return m_pipeline.Play(error);
    }

    bool StillGood() override {
        std::string why;
        if (m_pipeline.Good(&why)) {
            return true;
        }
        LogWarn(VB_MEDIAOUT, "Opus stream '%s' stopped: %s\n", Name().c_str(), why.c_str());
        return false;
    }

private:
    void Send(const float* stereo, uint32_t frames) override {
        GstBuffer* buffer = gst_buffer_new_memdup(stereo, (size_t)frames * 2 * sizeof(float));
        GST_BUFFER_PTS(buffer) = gst_util_uint64_scale(m_sent, GST_SECOND, DesktopOpus::RATE);
        GST_BUFFER_DURATION(buffer) = gst_util_uint64_scale(frames, GST_SECOND, DesktopOpus::RATE);
        m_sent += frames;
        gst_app_src_push_buffer(GST_APP_SRC(m_src), buffer);
    }

    Pipeline m_pipeline;
    GstElement* m_src = nullptr;
    uint64_t m_sent = 0;
};

class OpusReceiver : public DesktopOpus::Receiver {
public:
    OpusReceiver(const DesktopOpus::Settings& s, TakeFn take) :
        m_name(s.name), m_take(std::move(take)) {
    }
    // The callback has returned, and won't come again, once it is stopped.
    ~OpusReceiver() override { m_pipeline.Close(); }

    bool Connect(const DesktopOpus::Settings& s, std::string* error) {
        bool multicast = false;
        if (s.port < 1 || s.port > 65535 || (!s.destIP.empty() && !Address(s.destIP, &multicast))) {
            *error = "'" + s.destIP + "' is not an address to listen on";
            return false;
        }
        std::string text = "udpsrc name=in port=" + std::to_string(s.port) +
                           " caps=application/x-rtp,media=audio,clock-rate=48000,encoding-name=OPUS,payload=" + std::to_string(kPayload) +
                           " ! rtpjitterbuffer latency=" + std::to_string(std::clamp(s.latencyMs, 1, 5000)) +
                           " do-lost=true ! rtpopusdepay ! opusdec plc=true use-inband-fec=true"
                           " ! audioconvert ! audioresample ! audio/x-raw,format=F32LE,layout=interleaved,rate=48000,channels=2"
                           " ! appsink name=out sync=true async=false max-buffers=50 drop=true";
        if (!m_pipeline.Parse(text, error)) {
            return false;
        }
        if (multicast) {
            m_pipeline.Set("in", "address", s.destIP);
            if (!s.interface.empty()) {
                m_pipeline.Set("in", "multicast-iface", s.interface);
            }
        }
        GstElement* out = m_pipeline.Element("out");
        GstAppSinkCallbacks callbacks = {};
        callbacks.new_sample = [](GstAppSink* sink, gpointer self) { return static_cast<OpusReceiver*>(self)->Sample(sink); };
        gst_app_sink_set_callbacks(GST_APP_SINK(out), &callbacks, this, nullptr);
        gst_object_unref(out);
        return m_pipeline.Play(error);
    }

    bool StillGood() override {
        std::string why;
        if (m_pipeline.Good(&why)) {
            return true;
        }
        LogWarn(VB_MEDIAOUT, "Opus stream '%s' stopped: %s\n", m_name.c_str(), why.c_str());
        return false;
    }

private:
    GstFlowReturn Sample(GstAppSink* sink) {
        GstSample* sample = gst_app_sink_pull_sample(sink);
        if (!sample) {
            return GST_FLOW_EOS;
        }
        GstMapInfo map;
        if (GstBuffer* buffer = gst_sample_get_buffer(sample); buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            m_take(reinterpret_cast<const float*>(map.data), (uint32_t)(map.size / (2 * sizeof(float))), MonoNs());
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    const std::string m_name;
    const TakeFn m_take;
    Pipeline m_pipeline;
};
}

std::unique_ptr<DesktopAudioDevice> DesktopOpus::OpenSender(const Settings& s, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error) {
    auto d = std::make_unique<OpusSender>(s, render, ctx);
    if (!d->Connect(s, error)) {
        return nullptr;
    }
    return d;
}

std::unique_ptr<DesktopOpus::Receiver> DesktopOpus::Receiver::Open(const Settings& s, TakeFn take, std::string* error) {
    auto r = std::make_unique<OpusReceiver>(s, std::move(take));
    if (!r->Connect(s, error)) {
        return nullptr;
    }
    return r;
}
