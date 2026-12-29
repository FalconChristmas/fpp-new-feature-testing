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

#include "GStreamerOut.h"

#ifdef HAS_GSTREAMER

#include <gst/gst.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The queue one stream slot's sound goes through, outliving the media played
// through it, and everything about it that doesn't depend on what plays it:
// feeds, the timeline tracks carry on, flushing, what is being heard, and the
// speed a MultiSync remote steers its feed at.  A subclass opens the output,
// takes the samples (Pull()) and holds the clock to the card:
// PipeWireOutputStream, which the comments here describe, or
// DesktopOutputStream on a desktop computer.
class AudioOutputStream {
public:
    // How long a stream stays open after its last track stops feeding it, and
    // how far ahead of a scheduled playlist it is opened.  Matches how long
    // the channel output thread keeps running after output goes idle.
    static constexpr int LINGER_MS = 5000;

    // Whether sound plays through these streams here: PipeWire is the media
    // backend, or a desktop computer's own mixer is in use.
    static bool Available();

    // The slot's stream, or nullptr for a slot outside 1..MAX_SLOTS or when
    // they aren't Available().
    static AudioOutputStream* ForSlot(int slot);

    // Open the slot's stream now if it isn't, and keep it open for at least
    // holdMs.  Never blocks.
    static void Prewarm(int slot, int holdMs);

    // Close every stream immediately (fppd shutdown).
    static void ShutdownAll();

    // Keep slot 1's stream open while set (the PipeWireKeepOutputOpen
    // setting, applied live), so media triggered at any moment -- GPIO, a
    // command, the API -- never waits for it to open.  Costs the CPU of a
    // stream that is always running.  Clearing it lets the stream close after
    // the usual linger.
    static void SetKeepOpen(bool keepOpen);

    // Have the worker look at the streams now.
    static void WakeWorker();
    // Have it run although no slot has a stream yet.
    static void StartWorker();

    // The fixed format every stream carries, as caps fields to append to
    // "audio/x-raw" (",format=F32LE,rate=...,channels=2,layout=interleaved").
    // A feed must deliver exactly this: the stream's PipeWire format is fixed
    // when it connects, so a feed in any other format would be reinterpreted,
    // not converted.
    static std::string CapsFields();

    // A track is about to play through this stream.  Opens it (or reopens it
    // on `target`, if it is open on another sink) and keeps it open until
    // Release().  Never blocks.
    void Acquire(const std::string& target);
    // The track stopped.  Its feed is detached and the stream closes after
    // LINGER_MS unless something acquires it again first.
    void Release(GstElement* feed);

    // Block until audio fed now will reach the card, or timeoutMs passes.
    bool WaitReady(int timeoutMs);
    // The last open failed or the stream died, and it hasn't been opened since:
    // nothing fed to it now will be heard.
    bool Failed();
    // Block until what earlier feeds (and the silence pushed behind them)
    // queued has played out, or maxMs passes.  A track that starts right
    // behind another must not go to PLAYING before then: its position runs
    // from PLAYING, so audio still queued ahead of it would leave the lights
    // ahead of the sound for the whole track.
    //
    // Then flush the stream, unless nothing was handed to it since the last
    // flush: what that wait can't see -- audio held up by a stall in the
    // graph -- would otherwise sit ahead of every track to come, and every
    // track starts from the same empty queue (see Flush()).
    void WaitDrained(int maxMs);
    // Instead of WaitDrained(), for a track that starts right behind another:
    // carry on the stream's timeline rather than wait for it to drain.
    //
    // A stopped track's feed leaves the stream bridged with silence, laid
    // exactly behind its last sample (see Release()), for a few seconds.  If
    // the timeline is still running, nothing is backed up in front of the
    // stream, and a card is watched for xruns (DisciplineClock()), this
    // stops the bridge and returns, in *baseTime, the clock time (on
    // Clock()) where the queue ends.  A pipeline given that base time (and
    // no start time) hands its first sample over so that it plays right after
    // the last one queued, and its position then maps onto the sound exactly
    // as the track before's did.  If the queue is about to run out, it is
    // first extended with silence, just long enough for the pipeline to get
    // going.  Otherwise false, and the caller uses WaitDrained().
    //
    // *earlyNs is how far ahead of `baseTime` the pipeline may hand its first
    // sample over: the feed's lead (FeedLeadNs()), or less when less than
    // that is left queued.  A sink can't render before its base time, so the
    // caller runs the pipeline on baseTime - *earlyNs with its feed's
    // ts-offset at *earlyNs - FeedLeadNs() rather than minus the lead, and
    // allows for that in its position and picture.
    bool ContinueTimeline(GstClockTime* baseTime, int64_t* earlyNs);

    // Whether slot's stream (if it exists; none is created) has a timeline
    // the next track could carry on: a track starting now most likely will.
    // Its sound then runs on behind the last track's without a break, so
    // nothing that only makes sense between drained tracks (flushing an
    // audio group's delay lines) should run.
    static bool SlotMayCarryOn(int slot);

    // How long until the last sample handed over is heard, or -1 if that
    // isn't known (nothing is queued, or PipeWire hasn't timed a cycle yet).
    int64_t QueuedAheadNs();
    // The same for slot's stream, if it exists (none is created).
    static int64_t QueuedAheadNsForSlot(int slot);

    // What `feed` is being heard at: the running time (in the feeding
    // pipeline) of the sample leaving the speaker now.  PipeWire reports for
    // every cycle when the samples it takes from the stream reach the device,
    // and each buffer a feed hands over is kept with its running time and
    // where it went in the queue, so this is measured, not modelled: however
    // the track started, and through any stall in the graph.
    //   1: *runningTime is set.
    //   0: none of `feed`'s sound has been heard yet.
    //  -1: not known (no timing from PipeWire, or `feed` isn't feeding).
    //  -2: all `feed` gave has been heard and nothing more is queued (a seek
    //      flushed it, or it ran dry): nothing of it is being heard now.
    int HeardRunningTime(GstElement* feed, GstClockTime* runningTime);

    // Route `appsink`'s samples into this stream, replacing any previous
    // feed.  Samples from a feed that has since been replaced are dropped, so
    // a track still tearing down can't interleave with the next one.  The
    // appsink must sync (on Clock()): it paces the audio, and this
    // stream forwards each buffer as soon as it arrives.
    void AttachFeed(GstElement* appsink);

    // How far ahead of the clock a feed delivers (see AttachFeed()).
    static int64_t FeedLeadNs();
    // The clock this stream's own pipeline runs on (a new reference).  It runs
    // at the rate the card plays samples, not the system's: see
    // DisciplineClock().
    GstClock* Clock();
    // The clock every pipeline feeding this stream must run on (a new
    // reference): the card clock, run faster or slower by SetFeedSpeed().
    // Until a feed sets a speed it is the card clock exactly.
    GstClock* FeedClock();
    // Play `feed`'s media `speed` times as fast as the card plays samples (1.0
    // is the card's own pace).  A MultiSync remote steers its copy of the
    // show audio onto the master's timeline with this.  The feed clock runs
    // `speed` times as fast, so the feed hands over media at that pace, and
    // each buffer is resampled to the card's rate on the way in: the stream
    // still gets exactly what the card plays, so nothing queues up or runs
    // dry.  A GStreamer rate seek can't do it -- this stream plays at a fixed
    // rate, so a faster feed only builds a queue the position can't see, and
    // mp3 and FLAC refuse instant rate changes anyway (GstBaseParse).  No-op
    // for a feed that isn't the current one; reset for each new feed.
    void SetFeedSpeed(GstElement* feed, double speed);
    // Drop what `feed` has handed over and not yet played, when it seeks:
    // left in place, the sound from before the seek plays out first and
    // everything after it is that much late, by an amount its position can't
    // show.  No-op for a feed that isn't the current one.
    void FlushFeed(GstElement* feed);
    // That rate, relative to the system clock, smoothed over the last couple
    // of minutes (1.000432 for a card 432 ppm fast).  1.0 until measured.
    double ClockRate() const { return m_clockRate.load(std::memory_order_relaxed); }

protected:
    explicit AudioOutputStream(int slot);
    virtual ~AudioOutputStream() = default;

    // Every stream carries F32 stereo at the graph's own rate, so PipeWire never
    // resamples it and a feed only converts what differs.
    static constexpr int kChannels = 2;
    static constexpr int kBytesPerFrame = 4 * kChannels;

    // ---- What the output does.  All on the worker thread (closing also on
    // the one shutting down); "Locked" is with m_lock held.

    // Open the output on m_wantTarget, dropping the lock for what is slow:
    // PrepareQueueLocked() before anything calls Pull(), m_streamOpen once
    // there is something to close, OpenedLocked() when done.
    virtual bool OpenLocked(std::unique_lock<std::mutex>& lock) = 0;
    // Close it.  Pull() is not running, and won't, once this returns.
    virtual void CloseOutputLocked(const char* why) = 0;
    // Whether what is fed to the opening output now reaches the card.  False
    // if the stream changed while the lock was dropped.
    virtual bool OutputReadyLocked(std::unique_lock<std::mutex>& lock, bool* ready) = 0;
    // What an output that never got ready was still waiting for (for the log).
    virtual std::string NotReadyWhyLocked() = 0;
    // Whether a card is watched, so that a stall would be seen.
    virtual bool CardWatchedLocked() = 0;
    // Hold m_clock to the card.  Whether the card lost time (an xrun) while a
    // track was feeding the stream.
    virtual bool DisciplineClock() = 0;
    // Measure m_cardCorrNs from the card's own pointers; how many ms until it
    // wants to be called again (INT_MAX: no card to measure).
    virtual int MeasureCardQueue(uint64_t nowMs) = 0;

    // ---- What the output uses.

    // An empty queue at `rate`.
    void PrepareQueueLocked(int rate);
    // The output is open on `target`: from here on it is State::Opening.
    void OpenedLocked(const std::string& target);
    // The next `n` frames of the queue into `out` (silence for whatever isn't
    // there), and a record of where they came from and when the first is heard
    // and reaches the device (see CycleRecord).  On the output's own thread;
    // takes no lock.
    void Pull(float* out, uint32_t n, int64_t heardNs, int64_t deviceNs);
    // Likewise: pass over the next `frames` of the queue, or what there is.
    void SkipQueued(uint64_t frames);

    enum class State { Closed,
                       Opening,
                       Ready,
                       Failed };

    // Worker-thread side.
    static void WorkerLoop();
    void Service(uint64_t now);  // takes and may drop/retake m_lock
    void CloseLocked(const char* why);
    void ForgetFailureLocked();
    // Queue `frames` frames (silence when `data` is null); the queue position
    // of the first, or UINT64_MAX if the queue had no room for them.
    uint64_t WriteQueueLocked(const float* data, size_t frames);
    // Forget where `feed`'s buffers went (HeardRunningTime()).
    void DropFeedSpansLocked(GstElement* feed);
    // The queue position heard at CLOCK_MONOTONIC `nowNs`, from the cycle
    // records; false while there are none.
    bool FrameHeardAt(int64_t nowNs, uint64_t* frame);
    // Silence laid on the timeline right behind its end, up to `until`.
    void ExtendTimelineLocked(GstClockTime until);
    // Keep a bridged timeline from running out (see Release()); whether it
    // is still bridging.
    bool ServiceBridge();
    void EndTimelineLocked();
    // A feed buffer starting at `start` (on m_clock) and `frames` long was
    // handed over, `lateNs` after its sink was due to hand it over.
    void NoteTimelineLocked(GstClockTime start, size_t frames, GstClockTimeDiff lateNs);
    // Until everything queued has gone to the graph, or the deadline.
    bool WaitQueueEmpty(int64_t deadlineUs);
    // Why the stream is flushed (for the log; the flush itself is the same).
    enum class FlushFor { NextTrack,
                          MidFeed,
                          Seek };
    void Flush(FlushFor why);
    static GstFlowReturn OnFeedSample(GstElement* appsink, gpointer userData);
    void EnsureClocksLocked();
    void ResetClockSyncLocked();
    bool FollowCardLocked(GstClockTime internal, int64_t pos, int cardRate, bool restarted, bool ownRestart, bool lostTime);
    // Re-derive the feed clock from the card clock and m_feedSpeed, continuous
    // at `internal` (called whenever either changes).
    void RecalibrateFeedClockLocked(GstClockTime internal);
    // `in` resampled by m_feedSpeed (a new buffer), carrying m_rs* across calls.
    GstBuffer* ResampleLocked(GstBuffer* in);
    void KeepResampleHistoryLocked(GstBuffer* in);

    const int m_slot;
    std::mutex m_lock;
    std::condition_variable m_stateChanged;

    State m_state = State::Closed;
    std::string m_target;         // sink the stream is (or is being) linked to
    std::string m_wantTarget;     // sink the next Acquire/Prewarm asked for
    bool m_wantOpen = false;
    int m_users = 0;
    uint64_t m_holdUntilMs = 0;
    uint64_t m_openStartedMs = 0;
    uint64_t m_failedMs = 0;           // when the stream last failed (keep-open retry)

    // The output is open: set by OpenLocked() as soon as there is something to
    // close, cleared by CloseLocked().
    bool m_streamOpen = false;
    std::atomic<bool> m_streamError{ false };
    GstCaps* m_caps = nullptr;         // the stream's fixed caps, set at open
    // The queue: a ring of m_ringFrames frames, written under m_lock (feeds,
    // silence), read by Pull().  Positions count frames ever written or
    // read; a flush moves m_dropTo up to m_writePos and Pull() skips to it.
    std::vector<float> m_ring;
    uint64_t m_ringFrames = 0;
    std::atomic<uint64_t> m_writePos{ 0 };
    std::atomic<uint64_t> m_readPos{ 0 };
    std::atomic<uint64_t> m_dropTo{ 0 };
    bool m_warnedFull = false;
    // One per graph cycle, newest at m_cycleCount - 1: the queue position of
    // the first frame given to that cycle, how many were given (the rest was
    // silence), and when (CLOCK_MONOTONIC ns) PipeWire says the first is
    // heard -- before the card correction below.  For that correction, also
    // the frames handed to the graph in the cycle (silence included) and in
    // all cycles up to it, and when PipeWire says the cycle's first sample
    // reaches the device (its time plus its delay, without what the stream
    // itself holds).  `seq` is odd while Pull() writes the record.
    struct CycleRecord {
        std::atomic<uint32_t> seq{ 0 };
        std::atomic<uint64_t> readPos{ 0 };
        std::atomic<uint32_t> frames{ 0 };
        std::atomic<int64_t> heardNs{ 0 };
        std::atomic<uint32_t> outFrames{ 0 };
        std::atomic<uint64_t> outEnd{ 0 };
        std::atomic<int64_t> deviceNs{ 0 };
    };
    static constexpr int kCycleRecords = 64;
    CycleRecord m_cycles[kCycleRecords];
    std::atomic<uint64_t> m_cycleCount{ 0 };
    uint64_t m_outFrames = 0;          // frames handed to the graph (Pull() only)
    // How much later than PipeWire says the card really plays each cycle's
    // samples (MeasureCardQueue()), added to every record's heardNs.
    std::atomic<int64_t> m_cardCorrNs{ 0 };
    // Where each feed buffer went in the queue, and its running time in the
    // feeding pipeline (HeardRunningTime()); `speed` is the feed's media
    // seconds per second of sound (SetFeedSpeed()).  Under m_lock.
    struct FeedSpan {
        uint64_t queuePos;
        uint64_t frames;
        GstClockTime runningTime;
        double speed;
        GstElement* feed;
    };
    std::deque<FeedSpan> m_feedSpans;
    // Nothing has been handed to the stream since it was last flushed.
    bool m_flushed = false;
    // The stream's timeline (ContinueTimeline()).  Valid from the first feed
    // buffer after a flush or an open for as long as what is handed over
    // stays contiguous: m_timelineEnd is the time on m_clock at which the last
    // sample handed over is due, in the terms a feed's position maps by.
    bool m_timelineValid = false;
    GstClockTime m_timelineEnd = 0;
    // No feed is attached and the timeline is kept running with silence
    // until m_bridgeUntilMs (Release()).
    bool m_bridging = false;
    uint64_t m_bridgeUntilMs = 0;
    // When the last track was released, and how much silence the bridge has
    // laid since (logged when the next track carries on).
    int64_t m_releasedUs = 0;
    GstClockTime m_bridgedNs = 0;
    // The feed attached by ContinueTimeline() has handed nothing over yet
    // (NoteTimelineLocked()).  m_flushNow: its sound starts so far into its
    // timeline that it is taken for a fault, and the worker flushes.
    bool m_continuedFirst = false;
    bool m_flushNow = false;
    int m_rate = 0;                    // ...and their rate
    bool m_warnedCaps = false;         // logged a feed in the wrong format
    GstElement* m_feed = nullptr;      // appsink currently allowed to feed (no ref held)

    // The card clock (DisciplineClock()).  Created on first use, never freed.
    GstClock* m_clock = nullptr;
    // The feed clock (FeedClock()), and the speed it runs at against the card
    // clock.  Both are under m_lock.
    GstClock* m_feedClock = nullptr;
    double m_feedSpeed = 1.0;
    // The feed clock has run at a speed other than 1 since the feed attached,
    // so it no longer reads what the card clock does.
    bool m_feedDiverged = false;
    // Resampling the feed (SetFeedSpeed()): on from the first speed other than
    // 1 to the end of the feed.  m_rsPos is where the next output frame falls,
    // in input frames from the start of the next buffer; m_rsHist the last
    // fifteen input frames, the resampler's filter span less one (kept even
    // while not resampling, so starting is seamless), oldest first,
    // m_rsHistFrames of them valid.
    bool m_rsActive = false;
    double m_rsPos = 0.0;
    float m_rsHist[15 * 2] = {};
    int m_rsHistFrames = 0;
    std::atomic<double> m_clockRate{ 1.0 };
    // FollowCardLocked()'s state.
    bool m_syncAnchored = false;
    int64_t m_syncHw0 = 0;             // the card's position at the anchor...
    GstClockTime m_syncInt0 = 0;       // ...the clock's internal time then...
    GstClockTime m_syncExt0 = 0;       // ...and its own time then
    GstClockTime m_syncLastInt = 0;
    // (seconds of internal time, seconds of card time) since the anchor.
    std::deque<std::pair<double, double>> m_syncWindow;
    // The card was seen stopped under a feed (an xrun): flush once it runs
    // again (see DisciplineClock()).
    bool m_xrunPending = false;
    uint64_t m_lastFlushMs = 0;        // NowMs() of the last Flush() (under m_lock)
};

#endif
