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

#include "DesktopAudioGroups.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <mutex>
#include <vector>

#include "FileMonitor.h"
#include "common.h"
#include "config.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"

#include "DesktopAudioMixer.h"
#include "DesktopLiveAudio.h"

namespace {
std::mutex s_lock;
Json::Value s_groups(Json::arrayValue);  // as they play
Json::Value s_saved(Json::arrayValue);   // as the file last had them
Json::Value s_inputs(Json::arrayValue);
int s_calibrating = 0;                   // the slot; 0 for none
const char* const kLive[] = { "volume", "mute", "delayMs", "eq" };

// As the web pages and the PipeWire graph name nodes.
std::string Slug(std::string s) {
    for (char& c : s) {
        c = isalnum((unsigned char)c) ? (char)tolower((unsigned char)c) : '_';
    }
    return s;
}

// Files are edited by hand too: a value of the wrong type is its default.
double Number(const Json::Value& o, const char* key, double otherwise) {
    return o.isObject() && o[key].isNumeric() ? o[key].asDouble() : otherwise;
}
bool Flag(const Json::Value& o, const char* key, bool otherwise) {
    return o.isObject() && (o[key].isBool() || o[key].isNumeric()) ? o[key].asBool() : otherwise;
}
std::string Text(const Json::Value& o, const char* key) {
    return o.isObject() && o[key].isString() ? o[key].asString() : "";
}

// How loud a member of an input group, or a route, is: on an appliance these
// are linear, and go to 100%.
double LinearGain(const Json::Value& o) {
    return Flag(o, "mute", false) ? 0.0 : std::clamp(Number(o, "volume", 100.0), 0.0, 100.0) / 100.0;
}
double Gain(const Json::Value& o) {
    // PipeWire's volumes are on the same cubic scale, and go to 150%.
    double v = std::clamp(Number(o, "volume", 100.0), 0.0, 150.0) / 100.0;
    return Flag(o, "mute", false) ? 0.0 : v * v * v;
}

DesktopAudioMixer::Filter FilterType(const std::string& type) {
    using F = DesktopAudioMixer::Filter;
    static const std::map<std::string, F> types = {
        { "bq_lowshelf", F::LowShelf }, { "bq_highshelf", F::HighShelf }, { "bq_lowpass", F::LowPass }, { "bq_highpass", F::HighPass }, { "bq_notch", F::Notch }, { "bq_bandpass", F::BandPass }, { "bq_allpass", F::AllPass }
    };
    auto it = types.find(type);
    return it == types.end() ? F::Peaking : it->second;
}

DesktopAudioMixer::Side SideOf(const Json::Value& member, int side) {
    using S = DesktopAudioMixer::Side;
    if (Number(member, "channels", 2) == 1) {
        return S::Both;
    }
    const Json::Value& map = member["channelMapping"];
    if (map.isObject() && map["groupChannels"].isArray() && map["groupChannels"].size() > (Json::ArrayIndex)side) {
        const Json::Value& from = map["groupChannels"][side];
        // The mix is stereo, whatever the group is said to have.
        if (from.isString()) {
            const std::string f = from.asString();
            if (f.empty()) {
                return S::None;
            }
            if (f == "MONO" || f == "FC") {
                return S::Both;
            }
            return f == "FR" || f == "RR" || f == "SR" ? S::Right : S::Left;
        }
    }
    return side ? S::Right : S::Left;
}

std::vector<DesktopAudioMixer::Band> Bands(const Json::Value& eq) {
    std::vector<DesktopAudioMixer::Band> bands;
    if (Flag(eq, "enabled", false) && eq["bands"].isArray()) {
        for (const auto& band : eq["bands"]) {
            bands.push_back({ FilterType(Text(band, "type")), Number(band, "freq", 1000.0), Number(band, "q", 1.0), Number(band, "gain", 0.0) });
        }
    }
    return bands;
}

// A mix is known by its output group's id.
std::string MixName(double id) {
    return "g" + std::to_string((int)id);
}

DesktopAudioMixer::Routing RoutingLocked() {
    using Mixer = DesktopAudioMixer;
    Mixer::Routing routing;
    DesktopLiveAudio::BeginSlots();
    std::array<bool, Mixer::SLOTS> routed{};
    for (const auto& group : s_inputs) {
        if (!group.isObject() || !Flag(group, "enabled", false) || !group["members"].isArray()) {
            continue;
        }
        Mixer::Bus bus;
        bool any = false;
        for (const auto& member : group["members"]) {
            const std::string type = Text(member, "type");
            if (type != "fppd_stream") {
                const std::string id = type == "capture" ? Text(member, "cardId") : std::to_string((int)Number(member, "instanceId", 0));
                std::string name = Text(member, "cardName");
                if (name.empty()) {
                    name = Text(member, "name");
                }
                int slot = type == "capture" || type == "opus_rtp_receive" || type == "vban_receive" ? DesktopLiveAudio::SlotFor(type, id, name) : -1;
                if (slot >= 0) {
                    any = true;
                    bus.send[slot] = std::max(bus.send[slot], LinearGain(member));
                }
                continue;
            }
            const std::string source = Text(member, "sourceId");
            int slot = source.empty() ? 1 : atoi(source.substr(source.find_last_of('_') + 1).c_str());
            if (slot >= 1 && slot < Mixer::FIRST_LIVE) {
                routed[slot] = any = true;
                bus.send[slot] = std::max(bus.send[slot], LinearGain(member));
            }
        }
        if (!any) {
            continue;
        }
        bus.key = std::to_string((int)Number(group, "id", 0));
        bus.meter = "fpp_input_" + Slug(Text(group, "name"));
        bus.mono = Number(group, "channels", 2) == 1;
        bus.gain = Gain(group);
        if (group["effects"].isObject()) {
            bus.eq = Bands(group["effects"]["eq"]);
        }
        if (group["outputs"].isArray()) {
            for (const auto& out : group["outputs"]) {
                if (out.isNumeric()) {
                    const Json::Value& paths = group["routing"];
                    const std::string id = std::to_string((int)out.asDouble());
                    bus.to.push_back({ MixName(out.asDouble()), paths.isObject() ? LinearGain(paths[id]) : 1.0 });
                }
            }
        }
        routing.buses.push_back(std::move(bus));
    }
    DesktopLiveAudio::EndSlots();
    if (routed[1]) {
        for (int slot = 2; slot < Mixer::FIRST_LIVE; slot++) {
            for (auto& bus : routing.buses) {
                if (!routed[slot]) {
                    bus.send[slot] = bus.send[1];
                }
            }
            routed[slot] = true;
        }
    }
    for (int slot = 0; slot < Mixer::FIRST_LIVE; slot++) {
        routing.direct[slot] = !routed[slot];
    }
    if (s_calibrating > 0 && s_calibrating < Mixer::FIRST_LIVE) {
        routing.direct[s_calibrating] = true;
        for (auto& bus : routing.buses) {
            bus.send[s_calibrating] = 0.0;
        }
    }
    return routing;
}

// The group with this id in `groups`, or its member with this card.
Json::Value* Find(Json::Value& groups, double id, const std::string& card) {
    for (auto& group : groups) {
        if (!group.isObject() || Number(group, "id", 0) != id) {
            continue;
        }
        if (card.empty()) {
            return &group;
        }
        if (group["members"].isArray()) {
            for (auto& member : group["members"]) {
                if (Text(member, "cardId") == card) {
                    return &member;
                }
            }
        }
    }
    return nullptr;
}

// What was changed with Update() stays when the file is saved for some other
// reason: `to`, just loaded, gets it wherever the file says what it did before.
void KeepLive(Json::Value& to, double id, const std::string& card) {
    Json::Value* before = Find(s_saved, id, card);
    Json::Value* live = Find(s_groups, id, card);
    if (!before || !live) {
        return;
    }
    for (const char* key : kLive) {
        if (live->isMember(key) && to[key] == (*before)[key]) {
            to[key] = (*live)[key];
        }
    }
}

void ConfigureLocked() {
    std::vector<DesktopAudioMixer::Member> members;
    for (const auto& group : s_groups) {
        if (!group.isObject() || !Flag(group, "enabled", false) || !group["members"].isArray()) {
            continue;
        }
        const std::string prefix = "fpp_fx_g" + std::to_string((int)Number(group, "id", 0)) + "_";
        for (const auto& member : group["members"]) {
            std::string card = Text(member, "cardId");
            if (card.empty()) {
                continue;
            }
            DesktopAudioMixer::Member m;
            m.card = card;
            m.mix = MixName(Number(group, "id", 0));
            m.name = Text(member, "cardName");
            m.gain = Gain(group) * Gain(member);
            m.delayMs = Number(member, "delayMs", 0.0);
            m.left = SideOf(member, 0);
            m.right = SideOf(member, 1);
            m.meter = prefix + Slug(card);
            m.eq = Bands(member["eq"]);
            members.push_back(std::move(m));
        }
    }
    DesktopAudioMixer::Instance().Configure(std::move(members), RoutingLocked());
}

std::string OutputsFile() {
    return FPP_DIR_CONFIG("/pipewire-audio-groups.json");
}
std::string InputsFile() {
    return FPP_DIR_CONFIG("/pipewire-input-groups.json");
}

// False, and nothing changes, when it is half-written or broken by hand.
bool Read(const std::string& file, Json::Value& root) {
    if (FileExists(file) && !LoadJsonFromFile(file, root)) {
        LogWarn(VB_MEDIAOUT, "Can't read %s; the audio groups stay as they were\n", file.c_str());
        return false;
    }
    return true;
}

void LoadInputsLocked() {
    Json::Value root;
    if (Read(InputsFile(), root)) {
        s_inputs = root.isObject() && root["inputGroups"].isArray() ? root["inputGroups"] : Json::Value(Json::arrayValue);
    }
}

void LoadOutputsLocked() {
    Json::Value root;
    if (!Read(OutputsFile(), root)) {
        return;
    }
    Json::Value saved = root.isObject() && root["groups"].isArray() ? root["groups"] : Json::Value(Json::arrayValue);
    Json::Value groups = saved;
    for (auto& group : groups) {
        if (!group.isObject()) {
            continue;
        }
        double id = Number(group, "id", 0);
        KeepLive(group, id, "");
        if (group["members"].isArray()) {
            for (auto& member : group["members"]) {
                if (std::string card = Text(member, "cardId"); !card.empty()) {
                    KeepLive(member, id, card);
                }
            }
        }
    }
    s_groups = groups;
    s_saved = saved;
}
}

void DesktopAudioGroups::Init() {
    FileMonitor::INSTANCE.AddFile("DesktopAudioGroups", OutputsFile(), Reload);
    FileMonitor::INSTANCE.AddFile("DesktopAudioGroups", InputsFile(), Reload);
    FileMonitor::INSTANCE.AddFile("DesktopAudioGroups", FPP_DIR_CONFIG("/pipewire-opus-rtp-instances.json"), Reload);
    FileMonitor::INSTANCE.AddFile("DesktopAudioGroups", FPP_DIR_CONFIG("/pipewire-vban-instances.json"), Reload);
    DesktopLiveAudio::Init();
    Reload();
}

void DesktopAudioGroups::Reload() {
    std::lock_guard<std::mutex> lock(s_lock);
    LoadOutputsLocked();
    LoadInputsLocked();
    DesktopLiveAudio::Reload();
    ConfigureLocked();
}

void DesktopAudioGroups::Calibrate(int slot) {
    std::lock_guard<std::mutex> lock(s_lock);
    s_calibrating = slot;
    ConfigureLocked();
}

bool DesktopAudioGroups::Update(const Json::Value& change, std::string* error) {
    if (!change.isObject()) {
        *error = "not an object";
        return false;
    }
    std::lock_guard<std::mutex> lock(s_lock);
    const std::string card = Text(change, "cardId");
    if (Json::Value* target = Find(s_groups, Number(change, "groupId", 0), card)) {
        for (const char* key : kLive) {
            if (change.isMember(key)) {
                (*target)[key] = change[key];
            }
        }
        ConfigureLocked();
        return true;
    }
    *error = card.empty() ? "no such group" : "no such card in that group";
    return false;
}

Json::Value DesktopAudioGroups::Devices() {
    Json::Value all(Json::arrayValue);
    const std::string standard = DesktopAudioDevice::DefaultId();
    for (auto& [name, id] : DesktopAudioDevices()) {
        std::string saved = DesktopAudioDevice::SavedId(id);
        if (!saved.empty()) {
            Json::Value d;
            d["cardId"] = saved;
            d["cardName"] = name;
            d["default"] = id == standard;
            all.append(d);
        }
    }
    return all;
}

Json::Value DesktopAudioGroups::Status() {
    Json::Value all(Json::arrayValue);
    for (auto& s : DesktopAudioMixer::Instance().Status()) {
        Json::Value o;
        // A network stream's is what is before the "#".
        o["cardId"] = startsWith(s.id, "opusrtp_") || startsWith(s.id, "vban_") ? s.id.substr(0, s.id.find('#')) : DesktopAudioDevice::SavedId(s.id);
        o["cardName"] = s.name;
        o["reference"] = s.reference;
        o["errorUs"] = s.errorUs;
        o["speedPpm"] = s.speedPpm;
        o["dropouts"] = (Json::UInt64)s.dropouts;
        all.append(o);
    }
    return all;
}

std::map<std::string, float> DesktopAudioGroups::Levels() {
    std::map<std::string, float> levels;
    for (auto& [name, peak] : DesktopAudioMixer::Instance().PeakLevels()) {
        levels[name] = std::max(levels[name], peak);
    }
    // A group is as loud as the loudest of its cards.
    std::lock_guard<std::mutex> lock(s_lock);
    for (const auto& group : s_groups) {
        if (!group.isObject() || !Flag(group, "enabled", false) || !group["members"].isArray()) {
            continue;
        }
        const std::string prefix = "fpp_fx_g" + std::to_string((int)Number(group, "id", 0)) + "_";
        float loudest = 0.0f;
        for (const auto& member : group["members"]) {
            auto it = levels.find(prefix + Slug(Text(member, "cardId")));
            if (it != levels.end()) {
                loudest = std::max(loudest, it->second);
            }
        }
        levels["fpp_group_" + Slug(Text(group, "name"))] = loudest;
    }
    return levels;
}
