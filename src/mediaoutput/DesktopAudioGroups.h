#pragma once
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

#include <map>
#include <string>

#include "fpp-json.h"

// The audio groups of a desktop computer, for DesktopAudioMixer, from the files
// an appliance builds its PipeWire graph from: the output groups in
// config/pipewire-audio-groups.json, and in config/pipewire-input-groups.json
// the input groups, with the output groups each is routed to.
//
// With no enabled output group, the sound goes to the device the AudioOutput
// setting names.  With no enabled input group, every output group plays
// everything.  As on an appliance, a stream slot that is in no input group goes
// where slot 1 does.
namespace DesktopAudioGroups {
// Load them, and again whenever a file changes.
void Init();
// Load them now, for whoever has just saved one.
void Reload();
// While the calibration sound plays, every output group plays its slot.
void Calibrate(int slot);

// Change how a member of an output group (or with no cardId, the group) plays, until the file says
// something new about it: {"groupId": 1, "cardId": "...", and any of "volume", "mute",
// "delayMs", "eq"}.  False, and why, if there is none such.
bool Update(const Json::Value& change, std::string* error);

// The connected output devices: [{"cardId", "cardName", "default"}].
Json::Value Devices();
// What is playing where: see DesktopAudioMixer::OutputStatus.
Json::Value Status();
// How loud everything was since the last call (0..1), by the name the web
// pages have for it: fpp_group_<name>, fpp_fx_g<id>_<card>, fpp_input_<name>, fppd_stream_<slot>.
std::map<std::string, float> Levels();
}
