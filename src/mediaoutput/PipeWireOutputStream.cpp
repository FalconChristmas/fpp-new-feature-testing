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

#include "PipeWireOutputStream.h"

#ifdef HAS_GSTREAMER

// The stream is a native PipeWire stream (see OpenLocked()).  Without
// libpipewire's headers (macOS) there is no stream: ForSlot() returns none,
// and media plays through a pipewiresink of its own.
#if __has_include(<pipewire/pipewire.h>)
#define FPP_NATIVE_PIPEWIRE 1
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#endif

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#include "common.h"
#include "common_mini.h"
#include "log.h"
#include "settings.h"
#include "StreamSlotManager.h"

namespace {
// How often an opening stream's links are checked (each check runs pw-link).
constexpr int kLinkCheckIntervalMs = 50;
// With no card to watch (a group of network sinks), how long the stream must
// have been linked before it is trusted to be on the real driver.
constexpr int kNoCardSettleMs = 150;
// The card clock (see DisciplineClock()).  How often the card's position is
// read, how much of its history the rate is fitted over, how fast a phase
// error is closed, and how far the clock may be pushed off the system's.
constexpr int kClockSampleMs = 250;
constexpr double kClockWindowS = 120.0;
constexpr double kClockMinFitS = 4.0;
constexpr double kClockPhaseGain = 1.0 / 20.0;   // per second of error, per second
constexpr double kClockMaxPhaseSlew = 500e-6;
constexpr double kClockMaxOffset = 2000e-6;
// A jump this big in the card's position is a restart or an xrun, not drift:
// start again from it rather than chase it.
constexpr double kClockMaxPhaseError = 0.050;
// How long after one of our own flushes the card stopping or restarting is
// put down to the flush.  A flush takes the stream inactive and back, and
// where it is the card's only follower (a Pi 4's headphone jack) PipeWire
// stops the device and starts it again; the samples a few hundred ms later
// see that.
constexpr uint64_t kFlushRestartMs = 1000;
// The card's queue (MeasureCardQueue()): how often it is read, how often for
// the first while after the card starts -- its queue deepens for ~2 s as
// PipeWire settles on the card's pace -- and how many readings are taken the
// median of.  A correction past kCardQueueMaxCorrMs is a misreading.  The fast
// readings are spaced at random: at a fixed interval close to the graph's
// cycle, a run of them all fell at the same point in it.
constexpr int kCardQueueSampleMs = 250;
constexpr int kCardQueueFastMs = 20;      // ...plus up to kCardQueueJitterMs
constexpr int kCardQueueJitterMs = 17;
constexpr uint64_t kCardQueueSettleMs = 3000;
constexpr size_t kCardQueueMedianOf = 5;
constexpr int64_t kCardQueueMaxCorrMs = 250;

uint64_t NowMs() {
    return (uint64_t)GetMonotonicTimeMS(); // holds and timeouts: must not step with the wall clock
}
}

PipeWireOutputStream::PipeWireOutputStream(int slot) :
    AudioOutputStream(slot) {
}

bool PipeWireOutputStream::Available() {
#ifdef FPP_NATIVE_PIPEWIRE
    return isPipeWireBackend();
#else
    return false;
#endif
}

bool PipeWireOutputStream::OpenLocked(std::unique_lock<std::mutex>& lock) {
#ifdef FPP_NATIVE_PIPEWIRE
    std::string target = m_wantTarget;
    int rate = GStreamerOutput::PipeWireGraphRate();

    // Nothing below touches the stream's state until the stream exists, and
    // connecting to the daemon can be slow, so none of it runs under the slot
    // lock, which the feed callback and Acquire() on the playlist thread need.
    lock.unlock();
    GStreamerOutput::EnsureGStreamerInit();
    static std::once_flag pwInit;
    std::call_once(pwInit, [] { pw_init(nullptr, nullptr); });
    std::string cardStatus = GStreamerOutput::AlsaSinkStatusPath(target);
    bool cardWasRunning = !cardStatus.empty() &&
                          GetFileContents(cardStatus).find("state: RUNNING") != std::string::npos;
    std::string loopName = "fpp-pwstream-" + std::to_string(m_slot);
    struct pw_thread_loop* loop = pw_thread_loop_new(loopName.c_str(), nullptr);
    lock.lock();
    if (!loop) {
        LogErr(VB_MEDIAOUT, "PipeWire output stream %d: could not create its thread loop\n", m_slot);
        return false;
    }

    PrepareQueueLocked(rate);
    ResetCardQueue();

    // The identity every per-track pipewiresink used to present, so anything
    // that matches or routes fppd_stream_N sees no difference.  The target is
    // a property: it comes from the PipeWireSinkName setting.
    std::string nodeName = StreamSlotManager::GetNodeName(m_slot);
    std::string nodeDesc = StreamSlotManager::GetNodeDescription(m_slot);
    struct pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
                                                    PW_KEY_MEDIA_CATEGORY, "Playback",
                                                    PW_KEY_NODE_NAME, nodeName.c_str(),
                                                    PW_KEY_NODE_DESCRIPTION, nodeDesc.c_str(),
                                                    nullptr);
    if (!target.empty()) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target.c_str());
    }
    // (Lambdas here, inside a member, may call its private statics.)
    static const struct pw_stream_events events = [] {
        struct pw_stream_events e = {};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = [](void* data, enum pw_stream_state, enum pw_stream_state state, const char* error) {
            if (state == PW_STREAM_STATE_ERROR) {
                OnStreamError(data, error);
            }
        };
        e.process = [](void* data) { OnProcess(data); };
        return e;
    }();
    pw_thread_loop_lock(loop);
    // Nothing calls back before the stream connects and the loop runs, so
    // m_pwStream is set by the time OnProcess() first reads it.
    struct pw_stream* stream = pw_stream_new_simple(pw_thread_loop_get_loop(loop), nodeName.c_str(), props,
                                                    &events, this);
    bool ok = stream != nullptr;
    if (ok) {
        m_pwStream = stream;
        m_pwLoop = loop;
        m_streamOpen = true;
        uint8_t podBuffer[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
        struct spa_audio_info_raw info = {};
        info.format = SPA_AUDIO_FORMAT_F32;
        info.channels = kChannels;
        info.rate = (uint32_t)rate;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const struct spa_pod* params[1] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
        ok = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                               (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                                      PW_STREAM_FLAG_RT_PROCESS),
                               params, 1) == 0;
    }
    // (pw_stream_new_simple() owns the properties, created or not.)
    pw_thread_loop_unlock(loop);
    if (ok) {
        ok = pw_thread_loop_start(loop) == 0;
    }
    if (!ok) {
        LogErr(VB_MEDIAOUT, "PipeWire output stream %d: could not connect to '%s'\n", m_slot, target.c_str());
        // Once the stream exists, m_pwLoop owns the loop and CloseLocked()
        // destroys it (and clears m_pwLoop, so it can't be asked afterwards).
        // Only a loop that never got that far is still ours to destroy.
        bool loopHandedOver = m_pwLoop == loop;
        CloseLocked("could not connect");
        if (!loopHandedOver) {
            pw_thread_loop_destroy(loop);
        }
        return false;
    }

    m_cardStatusPath = cardStatus;
    m_cardWasRunning = cardWasRunning;
    m_linked = false;
    m_linkedMs = 0;
    m_lastLinkCheckMs = 0;
    OpenedLocked(target);
    LogDebug(VB_MEDIAOUT, "PipeWire output stream %d opening on '%s' (card status %s)\n", m_slot,
            target.empty() ? "(default)" : target.c_str(), cardStatus.empty() ? "n/a" : cardStatus.c_str());
    return true;
#else
    return false;
#endif
}

void PipeWireOutputStream::OnStreamError(void* data, const char* error) {
    PipeWireOutputStream* self = static_cast<PipeWireOutputStream*>(data);
    LogWarn(VB_MEDIAOUT, "PipeWire output stream %d: %s\n", self->m_slot, error ? error : "error");
    self->m_streamError = true;
    WakeWorker();
}

// PipeWire's data thread, once a graph cycle: the next `requested` frames
// from the queue (silence for whatever isn't there), and a record of where
// they came from and when PipeWire says they will be heard.
void PipeWireOutputStream::OnProcess(void* data) {
#ifdef FPP_NATIVE_PIPEWIRE
    PipeWireOutputStream* self = static_cast<PipeWireOutputStream*>(data);
    struct pw_buffer* b = pw_stream_dequeue_buffer(self->m_pwStream);
    if (!b) {
        return;
    }
    struct spa_data& d = b->buffer->datas[0];
    if (!d.data) {
        pw_stream_queue_buffer(self->m_pwStream, b);
        return;
    }
    uint32_t n = d.maxsize / kBytesPerFrame;
    if (b->requested && b->requested < n) {
        n = (uint32_t)b->requested;
    }
    // The time this cycle's samples reach the device: the graph's delay to
    // it, and anything the stream's own converter holds or we queued before.
    struct pw_time t = {};
    pw_stream_get_time_n(self->m_pwStream, &t, sizeof(t));
    // t.delay is the latency the nodes downstream declare, the same in every
    // cycle; how far the card's queue really is from that is measured apart
    // (MeasureCardQueue()) and applied when the records are read.
    int64_t heardNs = 0;
    int64_t deviceNs = 0;
    if (t.rate.denom > 0 && t.now > 0) {
        deviceNs = t.now + t.delay * (int64_t)GST_SECOND * t.rate.num / t.rate.denom;
        heardNs = deviceNs + ((int64_t)t.buffered + (int64_t)(t.queued / kBytesPerFrame)) * (int64_t)GST_SECOND / self->m_rate;
    }

    self->Pull(static_cast<float*>(d.data), n, heardNs, deviceNs);
    d.chunk->offset = 0;
    d.chunk->stride = kBytesPerFrame;
    d.chunk->size = n * kBytesPerFrame;

    pw_stream_queue_buffer(self->m_pwStream, b);
#else
    (void)data;
#endif
}

bool PipeWireOutputStream::OutputReadyLocked(std::unique_lock<std::mutex>& lock, bool* ready) {
    // Opening.  Two things have to be true, and neither implies the other.
    // Our stream must be linked into the graph -- until it is, what it plays
    // goes nowhere.  And the card must be RUNNING: PipeWire runs
    // a newly linked chain on a placeholder driver for ~100 ms while the ALSA
    // node is still opening, and audio fed then is consumed into nothing.
    //
    // If the card was idle when we opened, it starting is the proof of both:
    // nothing else woke it.  If something else (AES67, an input mix) already
    // had it running, that proves nothing about us, so ask pw-link -- as for a
    // sink that reaches no card at all (a group of network senders only),
    // where there is nothing to watch but the link.
    //
    // (The stream's GstPipeWireClock would be the natural thing to watch, but
    // it does not advance at all for a follower of an ALSA-driven graph --
    // pw_stream_get_time_n() reports a zero rate and the clock returns its last
    // value -- so nothing here runs on it.)
    //
    // No settling time after the card starts is needed: a cold-start sweep on
    // an AM335x with a USB card, checking what actually crossed the bus to the
    // card, kept the head of the track intact with none, and 25-400 ms bought
    // nothing.
    if (!m_cardStatusPath.empty() && !m_cardWasRunning) {
        *ready = CardRunning();
    } else {
        if (!m_linked && NowMs() - m_lastLinkCheckMs >= (uint64_t)kLinkCheckIntervalMs) {
            // pw-link talks to the daemon; don't hold the lock the feed and
            // Acquire() need while it does.
            struct pw_stream* stream = m_pwStream;
            lock.unlock();
            bool linked = StreamLinked();
            lock.lock();
            if (m_pwStream != stream || m_state != State::Opening) {
                return false;
            }
            m_lastLinkCheckMs = NowMs();
            if (linked) {
                m_linked = true;
                m_linkedMs = NowMs();
            }
        }
        *ready = m_linked && NowMs() - m_linkedMs >= (uint64_t)kNoCardSettleMs &&
                (m_cardStatusPath.empty() || CardRunning());
    }
    return true;
}

std::string PipeWireOutputStream::NotReadyWhyLocked() {
    return std::string("linked ") + (m_linked ? "yes" : "no") + ", card " +
           (m_cardStatusPath.empty() ? "n/a" : (CardRunning() ? "running" : "not running"));
}

bool PipeWireOutputStream::CardWatchedLocked() {
    return !m_cardStatusPath.empty() && m_syncAnchored;
}

// Whether this slot's stream has an output port linked to anything, per
// pw-link.  Only run while a stream is opening, every kLinkCheckIntervalMs.
// Time-limited, like the other PipeWire tools fppd runs: a pw-link that never
// answers (a wedged daemon) would otherwise hold this worker for good, and
// shutdown joins it.
bool PipeWireOutputStream::StreamLinked() {
    std::string prefix = StreamSlotManager::GetNodeName(m_slot) + ":";
    FILE* f = popen("timeout -k 1 2 pw-link -o -l 2>/dev/null", "r");
    if (!f) {
        return false;
    }
    // Output ports are listed at column 0, each followed by its links
    // indented as "  |-> peer:port".
    bool ours = false;
    bool linked = false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] != ' ') {
            ours = strncmp(line, prefix.c_str(), prefix.size()) == 0;
        } else if (ours && strstr(line, "|->")) {
            linked = true;
        }
    }
    pclose(f);
    return linked;
}

// ---------------------------------------------------------------------------
// The card clock
//
// Nothing in this stream resamples: PipeWire takes the stream's samples at
// the card's pace, which is whatever the card's crystal makes it -- 432 ppm
// fast on an AM62x I2S cape, 47 ppm slow on a Pi 5 HAT, tens of ppm either way
// for USB.  A feed paced by the system clock delivers at the system's pace
// instead.  A fast card then drains the stream's cushion (one quantum) and
// plays a quantum of silence: on the 432 ppm cape, 12 ms every 27 s.  A slow
// one builds a queue that delays the sound further behind the lights for as
// long as the stream is fed.
//
// So every pipeline feeding the stream runs on this clock, which is held to
// the card.  Its rate is fitted to the card's own hardware pointer (hw_ptr in
// /proc/asound/.../status, which ALSA updates from the DMA position when the
// file is read) against CLOCK_MONOTONIC, the clock's internal time, over the
// last two minutes.  On top of that, any accumulated phase error is closed
// over ~20 s, so the queue between the feed and the card stays where it
// started instead of wandering with every error in the fit.  The media
// position the lights follow comes from the feed, so it is card time too;
// ClockRate() lets the channel output thread run its frames at the same pace.
//
// Without a card (a group of network sinks) the clock is left at the system
// rate.
// ---------------------------------------------------------------------------

void PipeWireOutputStream::ResetClockSyncLocked() {
    m_syncAnchored = false;
    m_syncWindow.clear();
}

// `trigger` is when the stream was last started (trigger_time), "" if the
// file has none: a restart changes it, hw_ptr wrapping doesn't.
static bool ReadCardPosition(const std::string& path, int64_t& hw, std::string& trigger) {
    std::string status = GetFileContents(path);
    if (status.find("state: RUNNING") == std::string::npos) {
        return false;
    }
    std::size_t p = status.find("hw_ptr");
    if (p == std::string::npos || (p = status.find(':', p)) == std::string::npos) {
        return false;
    }
    hw = strtoll(status.c_str() + p + 1, nullptr, 10);
    trigger.clear();
    std::size_t t = status.find("trigger_time");
    if (t != std::string::npos && (t = status.find(':', t)) != std::string::npos) {
        std::size_t e = status.find('\n', t);
        trigger = status.substr(t + 1, e == std::string::npos ? std::string::npos : e - t - 1);
        TrimWhiteSpace(trigger);
    }
    return true;
}

// Where the card's hw_ptr wraps back to 0 (sw_params "boundary"), 0 if it
// can't be read.  ALSA picks the largest power-of-two multiple of the buffer
// below LONG_MAX: 2^62 frames with a 64-bit kernel, but 2^30 with a 32-bit
// one (a BBB) -- about 6 h at 48 kHz, which a card kept running across songs
// reaches in a long show.
static int64_t ReadCardBoundary(const std::string& statusPath) {
    std::string text = GetFileContents(statusPath.substr(0, statusPath.rfind('/')) + "/sw_params");
    std::size_t p = text.find("boundary");
    if (p == std::string::npos || (p = text.find(':', p)) == std::string::npos) {
        return 0;
    }
    return strtoll(text.c_str() + p + 1, nullptr, 10);
}

bool PipeWireOutputStream::DisciplineClock() {
    std::string path;
    {
        std::unique_lock<std::mutex> lock(m_lock);
        if (!m_clock || m_state != State::Ready || m_cardStatusPath.empty()) {
            ResetClockSyncLocked();
            return false;
        }
        GstClockTime nowInt = gst_clock_get_internal_time(m_clock);
        if (m_syncAnchored && nowInt - m_syncLastInt < (GstClockTime)kClockSampleMs * GST_MSECOND) {
            return false;
        }
        path = m_cardStatusPath;
        if (path != m_syncPath) {
            // Another card: what was learnt about the last one doesn't apply.
            m_syncPath = path;
            m_syncCardRate = 0;
            m_clockRate = 1.0;
            ResetClockSyncLocked();
        }
    }
    if (m_syncCardRate <= 0) {
        std::string hwParams = path.substr(0, path.rfind('/')) + "/hw_params";
        std::string text = GetFileContents(hwParams);
        std::size_t p = text.find("rate:");
        m_syncCardRate = p == std::string::npos ? 0 : atoi(text.c_str() + p + 5);
        if (m_syncCardRate <= 0) {
            return false;
        }
    }
    // The card's position and the clock's internal time, as close together
    // as they can be read: the midpoint of the read.
    GstClockTime before = gst_clock_get_internal_time(m_clock);
    int64_t hw = 0;
    std::string trigger;
    bool running = ReadCardPosition(path, hw, trigger);
    GstClockTime after = gst_clock_get_internal_time(m_clock);
    GstClockTime internal = before + (after - before) / 2;

    std::unique_lock<std::mutex> lock(m_lock);
    if (path != m_cardStatusPath || m_state != State::Ready) {
        return false;
    }
    // The card stopping, or restarting, while a track feeds the stream is an
    // xrun: PipeWire restarted the device, and what the feed delivered
    // meanwhile is now queued behind it (see Flush()).
    //
    // A stop or restart right after one of our own flushes is the flush's
    // doing, not lost time.  Taken for an xrun, it was flushed again, which
    // restarted the card again: on a card that restarts on a flush, one xrun
    // -- or the flush before a track -- had the stream flushed every 250 ms
    // for as long as it played.
    bool lostTime = false;
    bool ownRestart = NowMs() - m_lastFlushMs < kFlushRestartMs;
    if (!running) {
        // The card stopped under a feed: an xrun.  Flushed only once the card
        // runs again.  Seen stopped, the graph usually still is (the stall
        // that caused it hasn't ended), and a flush then dropped only what was
        // queued so far: what the feed handed over for the rest of the stall
        // queued up behind it, and the sound stayed that far behind the lights
        // -- up to the whole stall, by where in it the card was read.
        if (m_syncAnchored && m_feed && !ownRestart) {
            m_xrunPending = true;
        }
        ResetClockSyncLocked();
        return false;
    }
    if (m_xrunPending) {
        m_xrunPending = false;
        lostTime = m_feed != nullptr;
    }
    // A restart resets hw_ptr and changes trigger_time.  hw_ptr also goes back
    // when it wraps at the ALSA boundary, with the card running on -- on a
    // 32-bit kernel every ~6 h -- and taking that for an xrun flushed a song
    // in mid-play.  A wrap is told apart by an unchanged trigger_time and an
    // advance across the boundary no longer than the time since the last
    // sample allows; the position is then carried on past it.
    bool restarted = m_syncAnchored && trigger != m_syncTrigger;
    if (m_syncAnchored && !restarted && hw < m_syncLastHw) {
        int64_t boundary = trigger.empty() ? 0 : ReadCardBoundary(path);
        double sinceS = (double)(internal - m_syncLastInt) / GST_SECOND;
        double advanceS = boundary > m_syncLastHw ? (double)(hw + boundary - m_syncLastHw) / m_syncCardRate : -1.0;
        if (advanceS >= 0.0 && advanceS <= sinceS + 1.0) {
            m_syncWrap += boundary;
            LogDebug(VB_MEDIAOUT, "PipeWire output stream %d: card position wrapped at %lld\n",
                     m_slot, (long long)boundary);
        } else {
            restarted = true;
        }
    }
    m_syncTrigger = trigger;
    int64_t pos = hw + m_syncWrap;

    GstClockTime cInt, cExt, num, den;
    gst_clock_get_calibration(m_clock, &cInt, &cExt, &num, &den);
    GstClockTime external = gst_clock_adjust_with_calibration(m_clock, internal, cInt, cExt, num, den);

    double cardS = m_syncAnchored ? (double)(pos - m_syncHw0) / m_syncCardRate : 0.0;
    double clockS = m_syncAnchored ? (double)(GstClockTimeDiff)(external - m_syncExt0) / GST_SECOND : 0.0;
    double phase = cardS - clockS;  // > 0: the card is ahead of the clock
    if (!m_syncAnchored || restarted || std::fabs(phase) > kClockMaxPhaseError) {
        lostTime = lostTime || (m_syncAnchored && m_feed && (restarted ? !ownRestart : phase < -kClockMaxPhaseError));
        if (m_syncAnchored) {
            LogDebug(VB_MEDIAOUT, "PipeWire output stream %d: card clock re-anchored (phase %.1f ms)\n",
                     m_slot, phase * 1000.0);
        }
        // Start (again) from here, keeping the rate learnt so far.
        m_syncAnchored = true;
        m_syncHw0 = pos;
        m_syncInt0 = internal;
        m_syncExt0 = external;
        m_syncWindow.clear();
        cardS = clockS = phase = 0.0;
    }
    m_syncLastHw = hw;
    m_syncLastInt = internal;

    double intS = (double)(internal - m_syncInt0) / GST_SECOND;
    m_syncWindow.emplace_back(intS, cardS);
    while (m_syncWindow.size() > 2 && intS - m_syncWindow.front().first > kClockWindowS) {
        m_syncWindow.pop_front();
    }
    double rate = m_clockRate.load(std::memory_order_relaxed);
    if (intS - m_syncWindow.front().first >= kClockMinFitS) {
        double mx = 0, my = 0;
        for (auto& [x, y] : m_syncWindow) {
            mx += x;
            my += y;
        }
        mx /= m_syncWindow.size();
        my /= m_syncWindow.size();
        double sxy = 0, sxx = 0;
        for (auto& [x, y] : m_syncWindow) {
            sxy += (x - mx) * (y - my);
            sxx += (x - mx) * (x - mx);
        }
        if (sxx > 0) {
            rate = std::clamp(sxy / sxx, 1.0 - kClockMaxOffset, 1.0 + kClockMaxOffset);
            m_clockRate = rate;
        }
    }
    double applied = rate + std::clamp(phase * kClockPhaseGain, -kClockMaxPhaseSlew, kClockMaxPhaseSlew);
    applied = std::clamp(applied, 1.0 - kClockMaxOffset, 1.0 + kClockMaxOffset);
    // Continuous at `internal`: only the rate from here on changes.
    gst_clock_set_calibration(m_clock, internal, external, (GstClockTime)llround(applied * 1e9), 1000000000ULL);
    RecalibrateFeedClockLocked(internal);
    LogExcess(VB_MEDIAOUT, "PipeWire output stream %d: card %+.1f ppm, phase %+.2f ms, clock %+.1f ppm\n",
              m_slot, (rate - 1.0) * 1e6, phase * 1000.0, (applied - 1.0) * 1e6);
    return lostTime;
}

// How much later than PipeWire says the card really plays what it is given.
//
// PipeWire's delay to the device (pw_stream_get_time_n()) is the latency the
// nodes downstream declare: the same in every cycle, whatever the card's
// queue holds.  The card's queue is deeper.  On a BeagleBone with a USB card,
// PipeWire said 58 ms and the card held 75 ms ahead of each cycle's samples,
// so the media position -- what the lights follow, what MultiSync sends --
// led the sound by 17 ms, measured on the wire.  And the queue isn't steady:
// a card that has just started (every track after a pause, with the card
// suspending when idle) holds a few ms more than PipeWire declares at first
// and deepens to its steady depth over ~2 s, so the lead changed through the
// first seconds of every such song.
//
// The card's own pointers say exactly where each cycle's samples are.
// PipeWire writes each cycle's samples to the card in that cycle, so the
// card's appl_ptr, less the frames handed to the graph so far, is a constant
// offset for as long as the card runs.  Read between one cycle's write and the
// next's, that offset is the one it settled on, and the newest cycle's first
// sample is then `delay` (the frames the card still has to play) less that
// cycle's frames from being heard.  A reading that falls just as the next
// cycle is written gives a different offset and is passed over.
//
// None of this applies to a card the graph resamples for (its frames aren't
// the stream's) or to a group with no card: the correction stays 0 there, and
// PipeWire's figure is used as it was.
void PipeWireOutputStream::ResetCardQueue() {
    m_cqTrigger.clear();
    m_cqCardRate = 0;
    m_cqOffsets.clear();
    m_cqOffsetValid = false;
    m_cqCorr.clear();
    m_cqLogged = false;
    m_cardCorrNs.store(0, std::memory_order_relaxed);
}

static int64_t StatusField(const std::string& status, const char* key) {
    std::size_t p = status.find(key);
    if (p == std::string::npos || (p = status.find(':', p)) == std::string::npos) {
        return INT64_MIN;
    }
    return strtoll(status.c_str() + p + 1, nullptr, 10);
}

int PipeWireOutputStream::MeasureCardQueue(uint64_t nowMs) {
    std::string path;
    int rate;
    {
        std::unique_lock<std::mutex> lock(m_lock);
        if (m_state != State::Ready || m_cardStatusPath.empty() || !m_pwStream) {
            if (!m_cqPath.empty()) {
                m_cqPath.clear();
                ResetCardQueue();
            }
            return INT_MAX;
        }
        path = m_cardStatusPath;
        rate = m_rate;
    }
    if (path != m_cqPath) {
        m_cqPath = path;
        ResetCardQueue();
    }
    if (nowMs < m_cqNextMs) {
        return (int)(m_cqNextMs - nowMs);
    }
    // When to read it next: soon while its queue settles, which is from the
    // moment it is seen to start until a few seconds after.
    auto next = [this, nowMs]() {
        bool settling = !m_cqOffsetValid || nowMs - m_cqStartMs < kCardQueueSettleMs;
        int ms = settling ? kCardQueueFastMs + (int)(random() % (kCardQueueJitterMs + 1)) : kCardQueueSampleMs;
        m_cqNextMs = nowMs + ms;
        return ms;
    };

    uint64_t countBefore = m_cycleCount.load(std::memory_order_acquire);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t before = (int64_t)ts.tv_sec * GST_SECOND + ts.tv_nsec;
    std::string status = GetFileContents(path);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t after = (int64_t)ts.tv_sec * GST_SECOND + ts.tv_nsec;
    uint64_t count = m_cycleCount.load(std::memory_order_acquire);

    if (status.find("state: RUNNING") == std::string::npos) {
        // Stopped, or not started yet: when it starts its queue starts over.
        if (!m_cqTrigger.empty() || m_cqOffsetValid) {
            ResetCardQueue();
        }
        m_cqNextMs = nowMs + kCardQueueSampleMs;
        return kCardQueueSampleMs;
    }
    std::string trigger;
    std::size_t tp = status.find("trigger_time");
    if (tp != std::string::npos && (tp = status.find(':', tp)) != std::string::npos) {
        std::size_t e = status.find('\n', tp);
        trigger = status.substr(tp + 1, e == std::string::npos ? std::string::npos : e - tp - 1);
        TrimWhiteSpace(trigger);
    }
    if (trigger != m_cqTrigger) {
        // (Re)started: a new queue, which starts shallower than it settles.
        ResetCardQueue();
        m_cqTrigger = trigger;
        m_cqStartMs = nowMs;
    }
    if (m_cqCardRate <= 0) {
        std::string hwParams = GetFileContents(path.substr(0, path.rfind('/')) + "/hw_params");
        int64_t r = StatusField(hwParams, "rate");
        m_cqCardRate = r > 0 && r < INT32_MAX ? (int)r : 0;
        if (m_cqCardRate <= 0) {
            return next();
        }
    }
    if (m_cqCardRate != rate) {
        // Resampled on the way: card frames aren't stream frames.
        m_cqNextMs = nowMs + kCardQueueSampleMs;
        return kCardQueueSampleMs;
    }
    int64_t appl = StatusField(status, "appl_ptr");
    int64_t delay = StatusField(status, "delay");
    if (appl == INT64_MIN || delay == INT64_MIN || count == 0 || count != countBefore) {
        return next();  // a cycle went by while it was read: which one is unclear
    }
    CycleRecord& r = m_cycles[(count - 1) % kCycleRecords];
    uint32_t seq = r.seq.load(std::memory_order_acquire);
    uint32_t outFrames = r.outFrames.load(std::memory_order_relaxed);
    uint64_t outEnd = r.outEnd.load(std::memory_order_relaxed);
    int64_t deviceNs = r.deviceNs.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if ((seq & 1) || r.seq.load(std::memory_order_relaxed) != seq || deviceNs == 0 || outFrames == 0) {
        return next();
    }

    // The offset has to agree over a few readings before any is trusted (a
    // reading taken as a cycle is written is off by that cycle), and a new
    // one is only taken up the same way -- appl_ptr wrapping, or a restart
    // that kept its trigger_time.
    int64_t offset = appl - (int64_t)outEnd;
    m_cqOffsets.push_back(offset);
    while (m_cqOffsets.size() > 3) {
        m_cqOffsets.pop_front();
    }
    if (!m_cqOffsetValid || offset != m_cqOffset) {
        if (m_cqOffsets.size() < 3 || m_cqOffsets[0] != offset || m_cqOffsets[1] != offset) {
            return next();
        }
        m_cqOffset = offset;
        m_cqOffsetValid = true;
    }

    int64_t heardNs = before + (after - before) / 2 + (delay - (int64_t)outFrames) * (int64_t)GST_SECOND / m_cqCardRate;
    int64_t corr = heardNs - deviceNs;
    if (corr > kCardQueueMaxCorrMs * (int64_t)GST_MSECOND || corr < -kCardQueueMaxCorrMs * (int64_t)GST_MSECOND) {
        return next();
    }
    m_cqCorr.push_back(corr);
    while (m_cqCorr.size() > kCardQueueMedianOf) {
        m_cqCorr.pop_front();
    }
    std::vector<int64_t> sorted(m_cqCorr.begin(), m_cqCorr.end());
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    int64_t median = sorted[sorted.size() / 2];
    m_cardCorrNs.store(median, std::memory_order_relaxed);
    int ms = next();
    if (!m_cqLogged && ms == kCardQueueSampleMs) {
        m_cqLogged = true;
        LogDebug(VB_MEDIAOUT, "PipeWire output stream %d: the card plays %.1f ms later than PipeWire declares\n",
                 m_slot, (double)median / 1e6);
    }
    LogExcess(VB_MEDIAOUT, "PipeWire output stream %d: card queue correction %+.2f ms (median %+.2f)\n",
              m_slot, (double)corr / 1e6, (double)median / 1e6);
    return ms;
}

bool PipeWireOutputStream::CardRunning() {
    if (m_cardStatusPath.empty()) {
        return false;
    }
    return GetFileContents(m_cardStatusPath).find("state: RUNNING") != std::string::npos;
}

void PipeWireOutputStream::CloseOutputLocked(const char* why) {
#ifdef FPP_NATIVE_PIPEWIRE
    if (m_pwLoop) {
        if (m_pwStream) {
            // Closing when idle is routine -- a playlist that alternates
            // clips with sound and without closes and reopens the stream
            // at every pass -- so only another reason is worth a line at
            // the default level.
            if (strcmp(why, "idle") == 0) {
                LogDebug(VB_MEDIAOUT, "PipeWire output stream %d closing (%s)\n", m_slot, why);
            } else {
                LogInfo(VB_MEDIAOUT, "PipeWire output stream %d closing (%s)\n", m_slot, why);
            }
        }
        // Stopping the loop joins its thread, so OnProcess() is done with the
        // queue before anything below changes it.
        pw_thread_loop_lock(m_pwLoop);
        if (m_pwStream) {
            pw_stream_destroy(m_pwStream);
        }
        pw_thread_loop_unlock(m_pwLoop);
        pw_thread_loop_stop(m_pwLoop);
        pw_thread_loop_destroy(m_pwLoop);
    }
#endif
    m_pwStream = nullptr;
    m_pwLoop = nullptr;
    m_linked = false;
}

#endif
