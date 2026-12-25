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

#include "AudioOutputStream.h"

#ifdef HAS_GSTREAMER

#include <deque>
#include <mutex>
#include <string>
#include <utility>

struct pw_thread_loop;
struct pw_stream;

// A PipeWire playback stream that outlives the media played through it.
//
// Giving every track its own pipewiresink costs ~700 ms on an AM335x before the
// first sample reaches the card, and almost none of it is the card: opening a
// full-speed USB card directly takes ~25 ms.  The rest is the new stream node
// appearing, WirePlumber linking it (~300 ms of policy on one slow core), the
// group and filter-chain nodes waking and the ALSA node starting.  A sequence
// started alongside the media runs ahead of the sound for all of that.
//
// One stream per slot, opened ahead of need and held open between tracks, pays
// that once.  A track fed into a stream that is already open reaches the graph
// in tens of milliseconds.  Media pipelines feed it through an appsink (see
// AttachFeed()), converted to the stream's one fixed format (CapsFields()).
// While open and idle the stream plays silence, which keeps the card running.
//
// It is a native PipeWire stream fed from a queue of our own, so that
// PipeWire's timing for each cycle (pw_stream_get_time_n(): when the samples
// it takes reach the device) says exactly when every sample queued is heard
// (HeardRunningTime()).  Through a pipewiresink, where a track's sound landed
// could only be estimated, and a track started on a drained stream landed
// anywhere within a graph cycle of the estimate.
//
// The stream presents exactly the node a per-track pipewiresink used to --
// node.name fppd_stream_N, same description, same target and stream
// properties -- so routing, input mixing and the graph view are unaffected.
class PipeWireOutputStream : public AudioOutputStream {
public:
    explicit PipeWireOutputStream(int slot);

    // PipeWire is the media backend, and fppd was built with it.
    static bool Available();

private:
    bool OpenLocked(std::unique_lock<std::mutex>& lock) override;
    void CloseOutputLocked(const char* why) override;
    bool OutputReadyLocked(std::unique_lock<std::mutex>& lock, bool* ready) override;
    std::string NotReadyWhyLocked() override;
    bool CardWatchedLocked() override;
    bool DisciplineClock() override;
    int MeasureCardQueue(uint64_t nowMs) override;

    static void OnProcess(void* data);
    static void OnStreamError(void* data, const char* error);
    bool CardRunning();
    bool StreamLinked();
    void ResetCardQueue();
    void ResetClockSyncLocked();

    bool m_linked = false;
    bool m_cardWasRunning = false;     // someone else had the card running when we opened
    uint64_t m_linkedMs = 0;
    uint64_t m_lastLinkCheckMs = 0;
    std::string m_cardStatusPath;      // /proc/asound/.../status of the sink's card, "" if none

    // The native PipeWire stream, and the thread loop it runs on.  OnProcess()
    // runs on PipeWire's data thread and takes no lock: Pull() reads the
    // queue through m_writePos/m_dropTo and publishes m_readPos and the cycle
    // records.
    struct pw_thread_loop* m_pwLoop = nullptr;
    struct pw_stream* m_pwStream = nullptr;

    // DisciplineClock()'s state.
    std::string m_syncPath;            // the card the fields below describe
    int m_syncCardRate = 0;            // its nominal rate
    bool m_syncAnchored = false;
    int64_t m_syncHw0 = 0;             // hw_ptr at the anchor...
    GstClockTime m_syncInt0 = 0;       // ...the clock's internal time then...
    GstClockTime m_syncExt0 = 0;       // ...and its own time then
    int64_t m_syncLastHw = 0;          // hw_ptr as last read
    int64_t m_syncWrap = 0;            // added to hw_ptr for each time it wrapped
    std::string m_syncTrigger;         // the card's trigger_time as last read
    GstClockTime m_syncLastInt = 0;
    // (seconds of internal time, seconds of card time) since the anchor.
    std::deque<std::pair<double, double>> m_syncWindow;
    // MeasureCardQueue()'s state, on the worker thread only.
    std::string m_cqPath;              // the card being measured
    std::string m_cqTrigger;           // its trigger_time: a change is a restart
    int m_cqCardRate = 0;
    uint64_t m_cqStartMs = 0;          // NowMs() when the card was seen to (re)start
    uint64_t m_cqNextMs = 0;           // NowMs() when the next reading is due
    std::deque<int64_t> m_cqOffsets;   // appl_ptr less frames handed over, last few samples
    bool m_cqOffsetValid = false;
    int64_t m_cqOffset = 0;            // ...and the value they agree on
    std::deque<int64_t> m_cqCorr;      // the last few corrections measured
    bool m_cqLogged = false;
};

#endif
