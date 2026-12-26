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

// The sound that comes into and goes out of a desktop computer's mixer other
// than by its output devices: Opus RTP and VBAN streams, from the files an
// appliance keeps them in (config/pipewire-opus-rtp-instances.json and
// pipewire-vban-instances.json), and the microphones and line inputs that the
// input groups use.
//
// A stream it sends is a member of an output group, "opusrtp_<id>" or
// "vban_<id>", which the mixer plays to like a card.  One it receives, or a
// microphone, is one of the mixer's live slots.
namespace DesktopLiveAudio {
// Before anything plays.
void Init();
void Shutdown();
// Load the files, now.
void Reload();

// The live slot for the sound an input group's member names, while there is
// such a stream, or -1.  `kind` and `id` are the member's: "opus_rtp_receive"
// or "vban_receive" with the stream's id, "capture" with the device's saved id
// (and `name` is for people).
// Those not asked for between BeginSlots() and EndSlots() are given back, and
// their microphones closed.
void BeginSlots();
int SlotFor(const std::string& kind, const std::string& id, const std::string& name);
void EndSlots();

// On the output streams' worker thread, every pass: open and close what the
// files say, and have the mixer play while something comes in.
void Service();

// What each stream is doing: {"opusrtp": [...], "vban": [...], "captures": [...]}.
Json::Value Status();
// The connected microphones and line inputs: [{"cardId", "cardName"}].
Json::Value Captures();
}
