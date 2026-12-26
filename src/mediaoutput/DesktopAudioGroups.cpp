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

namespace {
std::mutex s_lock;
Json::Value s_groups(Json::arrayValue);  // as they play
Json::Value s_saved(Json::arrayValue);   // as the file last had them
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
            m.name = Text(member, "cardName");
            m.gain = Gain(group) * Gain(member);
            m.delayMs = Number(member, "delayMs", 0.0);
            m.left = SideOf(member, 0);
            m.right = SideOf(member, 1);
            m.meter = prefix + Slug(card);
            const Json::Value& eq = member["eq"];
            if (Flag(eq, "enabled", false) && eq["bands"].isArray()) {
                for (const auto& band : eq["bands"]) {
                    m.eq.push_back({ FilterType(Text(band, "type")), Number(band, "freq", 1000.0), Number(band, "q", 1.0), Number(band, "gain", 0.0) });
                }
            }
            members.push_back(std::move(m));
        }
    }
    DesktopAudioMixer::Instance().Configure(std::move(members));
}

void Load(const std::string& file) {
    Json::Value root;
    if (FileExists(file) && !LoadJsonFromFile(file, root)) {
        // Half-written, or broken by hand: keep what plays.
        LogWarn(VB_MEDIAOUT, "Can't read %s; the audio output groups stay as they were\n", file.c_str());
        return;
    }
    std::lock_guard<std::mutex> lock(s_lock);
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
    ConfigureLocked();
}
}

void DesktopAudioGroups::Init() {
    const std::string file = FPP_DIR_CONFIG("/pipewire-audio-groups.json");
    FileMonitor::INSTANCE.AddFile("DesktopAudioGroups", file, [file]() { Load(file); });
    Load(file);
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
        o["cardId"] = DesktopAudioDevice::SavedId(s.id);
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
