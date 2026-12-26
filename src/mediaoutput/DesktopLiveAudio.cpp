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

#include "DesktopLiveAudio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "FileMonitor.h"
#include "Warnings.h"
#include "common.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"

#include "AudioOutputStream.h"
#include "DesktopAudioDevice.h"
#include "DesktopAudioMixer.h"
#include "DesktopLiveInput.h"
#include "DesktopOpus.h"
#include "DesktopVban.h"

namespace {
constexpr int STREAM_WARNING_ID = 44;      // as OpusRTPManager's
constexpr int64_t kSecond = 1000000000;
// The output devices stay open for this long after the last sound came in.
constexpr int64_t kHoldNs = 5 * kSecond;
constexpr int64_t kLiveNs = kSecond;      // heard from within this: it is coming in
constexpr int64_t kRetryNs = 5 * kSecond;
// What is kept in hand besides a network stream's own buffer.
constexpr int kOpusHandMs = 25;           // its sound comes 20 ms at a time
constexpr int kCaptureHandMs = 12;

int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * kSecond + ts.tv_nsec;
}

// One sound that comes in: the mixer's live slot it is for, if an input group
// uses it.
class Incoming {
public:
    Incoming(int slot, int bufferMs) :
        m_slot(slot), m_bufferMs(bufferMs) {
    }
    // Once nothing calls Take() any more.  Status() may keep it a little longer.
    void Retire() { Play(false); }

    // On the thread it comes in on.
    void Take(const float* stereo, uint32_t frames, int rate, int64_t ns, uint32_t back = 0) {
        std::lock_guard<std::mutex> lock(m_lock);
        if (!m_input || m_input->Rate() != rate) {
            if (m_playing) {
                DesktopAudioMixer::Instance().RemoveSource(m_slot);
            }
            m_input = std::make_unique<DesktopLiveInput>(rate, m_bufferMs);
            if (m_playing) {
                DesktopAudioMixer::Instance().AddSource(m_slot, m_input.get());
            }
        }
        if (back) {
            m_input->Patch(stereo, frames, back);
            return;
        }
        m_input->Write(stereo, frames, ns);
        if (!m_playing && m_slot >= 0) {
            AudioOutputStream::WakeWorker();
        }
    }

    // On the worker thread.  True while the mixer has it.
    bool Service(int64_t now) {
        Play(m_slot >= 0 && now - LastNs() < kHoldNs);
        return m_playing;
    }

    int Slot() const { return m_slot; }
    int64_t LastNs() {
        std::lock_guard<std::mutex> lock(m_lock);
        return m_input && m_input->LastNs() ? m_input->LastNs() : -kHoldNs;
    }
    void Report(Json::Value& o) {
        std::lock_guard<std::mutex> lock(m_lock);
        if (m_input && m_playing) {
            o["dropouts"] = (Json::UInt64)m_input->Dropouts();
            o["delayMs"] = m_input->DelayMs();
        }
        if (m_input) {
            o["peak"] = m_input->Peak();
        }
    }

private:
    void Play(bool play) {
        std::lock_guard<std::mutex> lock(m_lock);
        if (play == m_playing) {
            return;
        }
        m_playing = play;
        if (play) {
            DesktopAudioMixer::Instance().AddSource(m_slot, m_input.get());
        } else {
            DesktopAudioMixer::Instance().RemoveSource(m_slot);
        }
    }

    const int m_slot;
    const int m_bufferMs;
    std::mutex m_lock;
    std::unique_ptr<DesktopLiveInput> m_input;
    bool m_playing = false;
};

// ---- What the files say.  Under s_lock.

struct Stream {
    bool vban = false;
    int id = 0;
    bool send = false, receive = false;
    DesktopOpus::Settings opus;
    DesktopVban::Sender out;               // VBAN's, sending
    std::string listenIP;                  // and receiving
    std::string streamName;
    int latencyMs = 100;
    std::string set;                       // all of it: what it was opened as
    const std::string& Name() const { return vban ? out.name : opus.name; }
    std::string Card() const { return (vban ? "vban_" : "opusrtp_") + std::to_string(id); }
    std::string Key() const { return (vban ? "vban_receive\n" : "opus_rtp_receive\n") + std::to_string(id); }
};
struct Slot {
    std::string key;                       // kind and id; "" is free
    std::string name;
    bool asked = false;
};

std::mutex s_lock;
std::vector<Stream> s_streams;
std::array<Slot, DesktopAudioMixer::MAX_LIVE> s_slots;
std::map<std::string, std::string> s_errors;  // by Card(), or Key() for one that comes in
std::atomic<bool> s_changed{ false };
const std::string kCapture = "capture\n";

// ---- What is open.  The worker thread's.

struct Open {
    std::string set;
    std::vector<std::string> keys;         // the slots' keys it feeds
    std::vector<std::shared_ptr<Incoming>> incoming;
    std::unique_ptr<DesktopVban::Receiver> vban;
    std::unique_ptr<DesktopOpus::Receiver> opus;
    std::unique_ptr<DesktopAudioCapture> capture;
    void Close() {
        vban.reset();
        opus.reset();
        capture.reset();
        for (auto& in : incoming) {
            in->Retire();
        }
    }
    bool Good() { return (!opus || opus->StillGood()) && (!capture || capture->StillGood()); }
};
std::map<std::string, Open> s_open;        // by the port, stream or device
std::map<std::string, int64_t> s_retry;    // and when to try again
std::map<std::string, std::pair<int, std::string>> s_warned;
int64_t s_lastCheckNs = 0;
// For Status(), which isn't on the worker thread: by Key().
std::mutex s_incomingLock;
std::map<std::string, std::shared_ptr<Incoming>> s_incoming;

template <class T>
T Value(const Json::Value& o, const char* key, T otherwise) {
    const Json::Value& v = o[key];
    if constexpr (std::is_same_v<T, std::string>) {
        return v.isString() ? v.asString() : otherwise;
    } else if constexpr (std::is_same_v<T, bool>) {
        return v.isBool() || v.isNumeric() ? v.asBool() : otherwise;
    } else {
        return v.isNumeric() ? (T)v.asDouble() : v.isString() ? (T)atoi(v.asString().c_str()) : otherwise;
    }
}

DesktopVban::Header::Format FormatOf(const std::string& name) {
    using F = DesktopVban::Header::Format;
    return name == "S24LE" ? F::S24 : name == "S32LE" ? F::S32 : name == "F32LE" ? F::F32 : F::S16;
}

void LoadStreams(const std::string& file, bool vban, std::vector<Stream>& to) {
    Json::Value root;
    if (!FileExists(file)) {
        return;
    }
    if (!LoadJsonFromFile(file, root) || !root.isObject()) {
        LogWarn(VB_MEDIAOUT, "Can't read %s; its audio streams stay as they were\n", file.c_str());
        std::copy_if(s_streams.begin(), s_streams.end(), std::back_inserter(to), [&](auto& s) { return s.vban == vban; });
        return;
    }
    for (const auto& i : root["instances"]) {
        // As an appliance, which takes a stream without the word for enabled
        // when it is Opus but not when it is VBAN.
        if (!i.isObject() || !Value(i, "enabled", !vban)) {
            continue;
        }
        Stream s;
        s.vban = vban;
        s.id = Value(i, "id", 0);
        const std::string mode = Value<std::string>(i, "mode", vban ? "receive" : "send");
        s.send = mode == "send" || mode == "both";
        s.receive = mode == "receive" || mode == "both";
        s.set = SaveJsonToString(i);
        if (vban) {
            s.out.id = s.Card() + "#" + std::to_string(std::hash<std::string>()(s.set));
            s.out.name = Value<std::string>(i, "name", "VBAN");
            s.out.destIP = Value<std::string>(i, "destIP", "");
            s.out.port = Value(i, "port", DesktopVban::DEFAULT_PORT);
            s.out.channels = std::clamp(Value(i, "channels", 2), 1, 8);
            s.out.rate = Value(i, "sampleRate", 48000);
            s.out.format = FormatOf(Value<std::string>(i, "format", "S16LE"));
            s.streamName = Value<std::string>(i, "streamName", "").substr(0, 16);
            s.out.stream = s.streamName.empty() ? "FPP" + std::to_string(s.id) : s.streamName;
            s.out.interface = Value<std::string>(i, "interface", "");
            s.out.ttl = Value(i, "ttl", 1);
            s.out.dscp = Value(i, "dscp", 34);
            s.listenIP = Value<std::string>(i, "sourceIP", "0.0.0.0");
            s.latencyMs = std::clamp(Value(i, "latency", 100), 5, 2000);
        } else {
            s.opus.id = s.Card() + "#" + std::to_string(std::hash<std::string>()(s.set));
            s.opus.name = Value<std::string>(i, "name", "Opus RTP");
            s.opus.destIP = Value<std::string>(i, "destIP", "239.69.1.1");
            s.opus.port = Value(i, "port", 5005);
            s.opus.channels = Value(i, "channels", 2);
            s.opus.interface = Value<std::string>(i, "interface", "");
            s.opus.latencyMs = Value(i, "latency", 50);
            s.opus.bitrate = Value(i, "bitrate", 128000);
            s.opus.dtx = Value(i, "dtx", false);
            s.opus.fec = Value(i, "fec", true);
            s.opus.packetLoss = Value(i, "packetLoss", 5);
        }
        to.push_back(std::move(s));
    }
}

// The streams it sends, as outputs of the mixer.
class NetworkOutputs : public DesktopAudioMixer::Links {
public:
    bool Owns(const std::string& id) const override {
        return startsWith(id, "opusrtp_") || startsWith(id, "vban_");
    }
    std::string FromSavedId(const std::string& saved) override {
        std::lock_guard<std::mutex> lock(s_lock);
        for (auto& s : s_streams) {
            if (s.send && s.Card() == saved) {
                return s.vban ? s.out.id : s.opus.id;
            }
        }
        return "";
    }
    std::unique_ptr<DesktopAudioDevice> Open(const std::string& id, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error) override {
        Stream stream;
        {
            std::lock_guard<std::mutex> lock(s_lock);
            auto it = std::find_if(s_streams.begin(), s_streams.end(), [&](auto& s) { return s.send && (s.vban ? s.out.id : s.opus.id) == id; });
            if (it == s_streams.end()) {
                *error = "it was turned off";
                return nullptr;
            }
            stream = *it;
        }
        auto device = stream.vban ? DesktopVban::Open(stream.out, render, ctx, error) : DesktopOpus::OpenSender(stream.opus, render, ctx, error);
        std::lock_guard<std::mutex> lock(s_lock);
        if (device) {
            s_errors.erase(stream.Card());
        } else {
            s_errors[stream.Card()] = *error;
        }
        return device;
    }
};
NetworkOutputs s_outputs;

// Bring what is open to what `streams` and `slots` ask for.
void Reconcile(int64_t now) {
    std::vector<Stream> streams;
    std::array<Slot, DesktopAudioMixer::MAX_LIVE> slots;
    {
        std::lock_guard<std::mutex> lock(s_lock);
        streams = s_streams;
        slots = s_slots;
    }
    auto slotOf = [&](const std::string& key) {
        for (int i = 0; i < DesktopAudioMixer::MAX_LIVE; i++) {
            if (slots[i].key == key) {
                return DesktopAudioMixer::FIRST_LIVE + i;
            }
        }
        return -1;
    };

    // What there should be: one of each stream, port and microphone.
    struct Want {
        std::string set, name;
        std::vector<const Stream*> streams;
        std::string capture;
    };
    std::map<std::string, Want> wants;
    for (auto& s : streams) {
        if (!s.receive) {
            continue;
        }
        const std::string key = s.vban ? "vban " + s.listenIP + " " + std::to_string(s.out.port) : "opus " + std::to_string(s.id);
        Want& w = wants[key];
        w.set += s.set + std::to_string(slotOf(s.Key())) + "\n";
        w.name = s.vban ? "VBAN stream" : "Opus RTP stream";
        w.name += " '" + s.Name() + "'";
        w.streams.push_back(&s);
    }
    for (auto& s : slots) {
        if (startsWith(s.key, kCapture)) {
            Want& w = wants["capture " + s.key.substr(kCapture.size())];
            w.capture = s.key;
            w.set = s.key + std::to_string(slotOf(s.key));
            w.name = "Audio input '" + (s.name.empty() ? s.key.substr(kCapture.size()) : s.name) + "'";
        }
    }

    auto close = [&](std::map<std::string, Open>::iterator it) {
        {
            std::lock_guard<std::mutex> lock(s_incomingLock);
            for (auto& key : it->second.keys) {
                s_incoming.erase(key);
            }
        }
        it->second.Close();
        return s_open.erase(it);
    };
    for (auto it = s_open.begin(); it != s_open.end();) {
        auto w = wants.find(it->first);
        if (w == wants.end() || w->second.set != it->second.set) {
            s_retry.erase(it->first);
            it = close(it);
        } else if (!it->second.Good()) {
            s_retry[it->first] = now + kSecond;
            it = close(it);
        } else {
            ++it;
        }
    }

    std::map<std::string, std::pair<int, std::string>> warn;
    for (auto& [key, w] : wants) {
        if (s_open.count(key)) {
            continue;
        }
        if (auto r = s_retry.find(key); r != s_retry.end() && now < r->second) {
            if (auto old = s_warned.find(key); old != s_warned.end()) {
                warn.insert(*old);
            }
            continue;
        }
        Open open;
        open.set = w.set;
        std::string error;
        bool ok = false;
        auto incoming = [&](const std::string& slotKey, int bufferMs) {
            auto in = std::make_shared<Incoming>(slotOf(slotKey), bufferMs);
            open.keys.push_back(slotKey);
            open.incoming.push_back(in);
            return in.get();  // outlives what feeds it: see Open
        };
        if (!w.capture.empty()) {
            Incoming* in = incoming(w.capture, kCaptureHandMs);
            auto take = [](void* ctx, const float* stereo, uint32_t frames, int rate, int64_t ns) { static_cast<Incoming*>(ctx)->Take(stereo, frames, rate, ns); };
            open.capture = DesktopAudioCapture::Open(w.capture.substr(kCapture.size()), take, in, &error);
            ok = open.capture && open.capture->Start(&error);
        } else if (w.streams[0]->vban) {
            std::vector<DesktopVban::Receiver::Stream> wanted;
            for (auto* s : w.streams) {
                Incoming* in = incoming(s->Key(), s->latencyMs);
                wanted.push_back({ s->streamName, [in](const float* stereo, uint32_t frames, int rate, int64_t ns, uint32_t back) { in->Take(stereo, frames, rate, ns, back); } });
            }
            open.vban = DesktopVban::Receiver::Open(w.streams[0]->listenIP, w.streams[0]->out.port, std::move(wanted), &error);
            ok = open.vban != nullptr;
        } else {
            Incoming* in = incoming(w.streams[0]->Key(), kOpusHandMs);
            open.opus = DesktopOpus::Receiver::Open(w.streams[0]->opus, [in](const float* stereo, uint32_t frames, int64_t ns) { in->Take(stereo, frames, DesktopOpus::RATE, ns); }, &error);
            ok = open.opus != nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(s_lock);
            for (auto& k : open.keys) {
                if (ok) {
                    s_errors.erase(k);
                } else {
                    s_errors[k] = error;
                }
            }
        }
        if (!ok) {
            open.Close();
            LogWarn(VB_MEDIAOUT, "%s can't be received: %s\n", w.name.c_str(), error.c_str());
            s_retry[key] = now + kRetryNs;
            warn[key] = { w.capture.empty() ? STREAM_WARNING_ID : AUDIO_CARD_MISSING_WARNING_ID, w.name + " can't be used: " + error };
            continue;
        }
        LogInfo(VB_MEDIAOUT, "%s: listening\n", w.name.c_str());
        s_retry.erase(key);
        {
            std::lock_guard<std::mutex> lock(s_incomingLock);
            for (size_t i = 0; i < open.keys.size(); i++) {
                s_incoming[open.keys[i]] = open.incoming[i];
            }
        }
        s_open.emplace(key, std::move(open));
    }
    for (auto& [key, w] : s_warned) {
        if (auto it = warn.find(key); it == warn.end() || it->second != w) {
            WarningHolder::RemoveWarning(w.first, w.second);
        }
    }
    for (auto& [key, w] : warn) {
        if (auto it = s_warned.find(key); it == s_warned.end() || it->second != w) {
            WarningHolder::AddWarning(w.first, w.second);
        }
    }
    s_warned = std::move(warn);
}
}

void DesktopLiveAudio::Init() {
    DesktopAudioMixer::Instance().SetLinks(&s_outputs);
}

void DesktopLiveAudio::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(s_incomingLock);
        s_incoming.clear();
    }
    for (auto& [key, open] : s_open) {
        open.Close();
    }
    s_open.clear();
}

void DesktopLiveAudio::Reload() {
    std::lock_guard<std::mutex> lock(s_lock);
    std::vector<Stream> streams;
    LoadStreams(FPP_DIR_CONFIG("/pipewire-opus-rtp-instances.json"), false, streams);
    LoadStreams(FPP_DIR_CONFIG("/pipewire-vban-instances.json"), true, streams);
    s_streams = std::move(streams);
    s_changed = true;
}

void DesktopLiveAudio::BeginSlots() {
    std::lock_guard<std::mutex> lock(s_lock);
    for (auto& s : s_slots) {
        s.asked = false;
    }
}

int DesktopLiveAudio::SlotFor(const std::string& kind, const std::string& id, const std::string& name) {
    std::lock_guard<std::mutex> lock(s_lock);
    const std::string key = kind + "\n" + id;
    if (id.empty() || (kind != "capture" && std::none_of(s_streams.begin(), s_streams.end(), [&](auto& s) { return s.receive && s.Key() == key; }))) {
        return -1;
    }
    Slot* slot = nullptr;
    for (auto& s : s_slots) {
        if (s.key == key) {
            slot = &s;
            break;
        }
        if (s.key.empty() && !slot) {
            slot = &s;
        }
    }
    if (!slot) {
        LogWarn(VB_MEDIAOUT, "The input groups use more than %d live inputs; the rest are silent\n", DesktopAudioMixer::MAX_LIVE);
        return -1;
    }
    slot->key = key;
    slot->name = name;
    slot->asked = true;
    return DesktopAudioMixer::FIRST_LIVE + (int)(slot - s_slots.data());
}

void DesktopLiveAudio::EndSlots() {
    {
        std::lock_guard<std::mutex> lock(s_lock);
        for (auto& s : s_slots) {
            if (!s.asked) {
                s = {};
            }
        }
        if (std::any_of(s_slots.begin(), s_slots.end(), [](auto& s) { return !s.key.empty(); }) || !s_streams.empty()) {
            AudioOutputStream::StartWorker();
        }
    }
    s_changed = true;
    AudioOutputStream::WakeWorker();
}

void DesktopLiveAudio::Service() {
    const int64_t now = MonoNs();
    if (s_changed.exchange(false) || (now - s_lastCheckNs > kSecond && !(s_open.empty() && s_retry.empty()))) {
        s_lastCheckNs = now;
        Reconcile(now);
    }
    bool playing = false;
    for (auto& [key, open] : s_open) {
        for (auto& in : open.incoming) {
            playing |= in->Service(now);
        }
    }
    DesktopAudioMixer& mixer = DesktopAudioMixer::Instance();
    if (playing) {
        mixer.Start();
    }
    mixer.Service();
}

Json::Value DesktopLiveAudio::Status() {
    Json::Value result;
    result["opusrtp"] = result["vban"] = result["captures"] = Json::Value(Json::arrayValue);
    std::vector<std::string> playing;
    for (auto& s : DesktopAudioMixer::Instance().Status()) {
        playing.push_back(s.id);
    }
    std::vector<Stream> streams;
    std::vector<Slot> captures;
    std::map<std::string, std::string> errors;
    {
        std::lock_guard<std::mutex> lock(s_lock);
        streams = s_streams;
        errors = s_errors;
        std::copy_if(s_slots.begin(), s_slots.end(), std::back_inserter(captures), [](auto& s) { return startsWith(s.key, kCapture); });
    }
    auto error = [&](Json::Value& o, const std::string& key) {
        if (auto it = errors.find(key); it != errors.end()) {
            o["error"] = it->second;
        }
    };
    auto incoming = [&](Json::Value& o, const std::string& key) {
        std::shared_ptr<Incoming> in;
        {
            std::lock_guard<std::mutex> lock(s_incomingLock);
            if (auto it = s_incoming.find(key); it != s_incoming.end()) {
                in = it->second;
            }
        }
        o["running"] = in && MonoNs() - in->LastNs() < kLiveNs;
        o["used"] = in && in->Slot() >= 0;
        if (in) {
            in->Report(o);
        }
        error(o, key);
    };
    for (auto& s : streams) {
        Json::Value& to = result[s.vban ? "vban" : "opusrtp"];
        Json::Value o;
        o["id"] = s.id;
        o["name"] = s.Name();
        if (s.send) {
            o["direction"] = "send";
            o["running"] = std::find(playing.begin(), playing.end(), s.vban ? s.out.id : s.opus.id) != playing.end();
            if (!o["running"].asBool()) {
                error(o, s.Card());
            }
            to.append(o);
        }
        if (s.receive) {
            Json::Value r;
            r["id"] = s.id;
            r["name"] = s.Name();
            r["direction"] = "receive";
            incoming(r, s.Key());
            to.append(r);
        }
    }
    for (auto& s : captures) {
        Json::Value o;
        o["cardId"] = s.key.substr(kCapture.size());
        o["name"] = s.name;
        incoming(o, s.key);
        result["captures"].append(o);
    }
    return result;
}

Json::Value DesktopLiveAudio::Captures() {
    Json::Value all(Json::arrayValue);
    for (auto& [id, name] : DesktopAudioCapture::List()) {
        Json::Value c;
        c["cardId"] = id;
        c["cardName"] = name;
        all.append(c);
    }
    return all;
}
