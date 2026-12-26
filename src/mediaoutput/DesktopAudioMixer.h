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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "DesktopAudioDevice.h"
#include "DesktopResampler.h"
#include "StreamSlotManager.h"

// The device AudioOutput names, as the sink wants it: empty for the default
// one, which is also what plays (with a warning) while it isn't connected.
std::string DesktopSinkDevice();

// Plays every stream slot to the output devices of a desktop computer, which
// has no PipeWire to do it.  It is what DesktopOutputStream feeds.
//
// Each output group has a mix of its own: of the streams as they are, or of
// what the input groups routed to it make of them (their level, EQ and volume).
// One open device, the reference, drives them all from its callback: the mixes,
// the media position and so the lights go by its clock.  Every device, that one
// too, plays its group's mix from
// the place that is heard at the right moment.  The others get there by their
// own timestamps and are kept there by playing a few parts per million faster
// or slower, since no two sound cards run at quite the same speed.  The mix is
// made far enough ahead for the device that takes its samples earliest.
//
// Everything but the playing -- opening devices, applying another
// configuration, replacing a device that goes -- happens in Service(), on the
// output streams' worker thread.  With no device at all a timer takes the
// samples instead, so the show, whose position is what is being heard, goes on.
class DesktopAudioMixer {
public:
    // The mix's rate.  A device at another rate gets it resampled.
    static constexpr int RATE = 48000;
    static constexpr int MAX_BANDS = 32;
    static constexpr int MAX_DELAY_MS = 5000;
    static constexpr int MAX_MIXES = 16;
    static constexpr int MAX_BUSES = 16;

    // One slot's sound: the next `frames` frames, on a device's thread.
    class Source {
    public:
        virtual void MixPull(float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) = 0;

    protected:
        ~Source() = default;
    };

    enum class Filter { Peaking,
                        LowShelf,
                        HighShelf,
                        LowPass,
                        HighPass,
                        Notch,
                        BandPass,
                        AllPass };
    struct Band {
        Filter type = Filter::Peaking;
        double freq = 1000.0;
        double q = 1.0;
        double gainDb = 0.0;
        bool operator==(const Band&) const = default;
    };
    // What one side of a card plays.
    enum class Side { Left,
                      Right,
                      Both,
                      None };
    // Slots 1 to MAX_SLOTS are the media streams'.  From FIRST_LIVE on are live
    // inputs: sound that comes in from outside, which only plays where an input
    // group sends it.
    static constexpr int FIRST_LIVE = StreamSlotManager::MAX_SLOTS + 1;
    static constexpr int MAX_LIVE = 16;
    static constexpr int SLOTS = FIRST_LIVE + MAX_LIVE;
    // An input group: slots' sound together, and the output groups it goes to.
    struct Bus {
        std::string key;    // which one this is, across Configure() calls
        std::string meter;  // what PeakLevels() calls it
        std::array<double, SLOTS> send{};  // each slot's gain into it
        bool mono = false;
        std::vector<Band> eq;
        double gain = 1.0;  // 0 when muted
        std::vector<std::pair<std::string, double>> to;  // Member::mix, gain
    };
    // Who hears what.  As it starts out, every output group plays every slot.
    struct Routing {
        std::vector<Bus> buses;
        // The slots every output group plays, whatever the buses do.
        std::array<bool, SLOTS> direct{};
        Routing() { std::fill_n(direct.begin(), FIRST_LIVE, true); }
    };
    // An output group's member: a card, and how it plays the group.
    struct Member {
        std::string mix;    // its output group; "" plays every slot as it is
        std::string card;   // its saved id
        std::string name;   // for people
        double gain = 1.0;  // the group's volume included; 0 when muted
        double delayMs = 0.0;
        Side left = Side::Left;
        Side right = Side::Right;
        std::vector<Band> eq;
        std::string meter;  // what PeakLevels() calls it
    };

    // Outputs besides the computer's devices: streams it sends over the network.
    class Links {
    public:
        // Is this card, saved id or Open()'s id one of them?
        virtual bool Owns(const std::string& id) const = 0;
        // As DesktopAudioDevice's.  The id changes when what it is set to does.
        virtual std::string FromSavedId(const std::string& saved) = 0;
        virtual std::unique_ptr<DesktopAudioDevice> Open(const std::string& id, DesktopAudioDevice::RenderFn render, void* ctx, std::string* error) = 0;

    protected:
        ~Links() = default;
    };

    static DesktopAudioMixer& Instance();
    // The DesktopAudioMixer setting, as it was when fppd started.
    static bool Enabled();

    // Before anything plays.
    void SetLinks(Links* links) { m_links = links; }

    // ---- On the worker thread (Shutdown(): once that has ended).

    // Have the devices open and running.
    void Start();
    // Follow the configuration and the devices; close them when nothing is
    // using them.  Cheap when there is nothing to do.
    void Service();
    void Shutdown();

    // ---- On any thread.

    void AddSource(int slot, Source* source);
    // MixPull() is not running, and won't, once this returns.
    void RemoveSource(int slot);
    // Have the worker look at the devices and links again soon.
    void Refresh();
    // FPP's volume, as a gain.
    void SetGain(double gain) { m_gain.store((float)gain, std::memory_order_relaxed); }
    // Which cards play, and what.  Only what differs from the last call
    // changes, without a break or a click in what plays.  With no members, it
    // is the one device the AudioOutput setting names, and all the slots.
    void Configure(std::vector<Member> members, Routing routing = {});

    // How far the reference device has got: it takes frame `frame` of the mix
    // at `ns` (CLOCK_MONOTONIC).  `device` changes whenever another one is the
    // reference, and frames don't follow on across that.  False before it has
    // started.
    struct Position {
        int64_t frame;
        int64_t ns;
        uint32_t device;
    };
    bool GetPosition(Position* p) const;

    // The loudest sample each member and bus played since the last call
    // (0..1), by its meter, and each slot's by the name of its stream.
    std::vector<std::pair<std::string, float>> PeakLevels();

    // For the log and tests.
    struct OutputStatus {
        std::string id;
        std::string name;
        bool reference;
        double errorUs;     // how far from the reference it plays now
        double speedPpm;    // what that takes
        uint64_t dropouts;
    };
    std::vector<OutputStatus> Status();

private:
    static constexpr uint32_t BLOCK = 512;

    // A gain that goes to where the worker sets it without a click.
    struct Level {
        std::atomic<float> target{ 0.0f };
        float cur = 0.0f;                  // the mixing thread's
        bool Settled() const { return cur == target.load(std::memory_order_relaxed); }
    };

    // Filters the worker sets and one device's thread runs.
    class Equalizer {
    public:
        void Set(const std::vector<Band>& bands, int rate);  // worker
        void Run(float* stereo, uint32_t frames);

    private:
        struct Chain {
            int bands = 0;
            std::array<double, MAX_BANDS * 5> coef{};
            std::array<double, MAX_BANDS * 4> state{};
            void Run(const float* in, float* out, uint32_t frames);
        };
        std::vector<Band> m_set;           // worker: what m_coef was made from
        std::atomic<uint32_t> m_seq{ 0 };  // odd while the filters change
        std::atomic<int> m_bands{ 0 };
        std::array<std::atomic<double>, MAX_BANDS * 5> m_coef{};
        // The thread's.
        uint32_t m_seen = 0;
        bool m_ran = false;
        Chain m_now, m_old;                // the old filters fade out
        int m_fadeLeft = 0;
        std::array<float, BLOCK * 2> m_part;
    };

    // What an output group plays, for all its cards to read.
    struct MixSlot {
        std::string key;                   // worker's
        bool used = false;                 // worker's
        std::atomic<bool> active{ false };
        std::vector<float> ring;           // frame n is at n % RING; kept once made
    };
    struct BusSlot {
        std::string key;                   // worker's
        std::string meter;
        uint64_t goneMs = 0;               // worker: since when it has only been fading out
        std::atomic<bool> active{ false };
        std::array<Level, SLOTS> send;
        std::array<Level, MAX_MIXES> to;          // by mix
        Level mono, gain;
        Equalizer eq;
        std::atomic<float> peak{ 0.0f };
        std::vector<float> part;           // its sound
    };

    // A member as its card's thread plays it.  The worker sets what is
    // atomic; the rest is that thread's.
    struct Feed {
        std::string key;    // which member this is, across Configure() calls
        std::string meter;
        std::atomic<float> gain{ 1.0f };
        std::atomic<int64_t> delay{ 0 };  // frames of the mix
        std::atomic<Side> left{ Side::Left };
        std::atomic<Side> right{ Side::Right };
        Equalizer eq;
        std::atomic<float> peak{ 0.0f };

        const float* ring = nullptr;       // what it plays

        bool fresh = true;                 // nothing played yet
        float curGain = 0.0f;
        int64_t curDelay = 0;
        // A change of place in the mix fades over from the old one, which is
        // this far behind the device's.
        double fadeFrom = 0.0;
        int fadeLeft = 0;
    };
    using Feeds = std::vector<std::shared_ptr<Feed>>;

    // An open device.  One of a fixed set, so that the devices' threads can
    // look at each other's without one going away.
    struct Output {
        DesktopAudioMixer* mixer = nullptr;
        std::atomic<bool> rendering{ false };
        std::atomic<const Feeds*> feeds{ nullptr };
        // How far past now what it asks for is heard, at most; 0 while it has
        // not asked.
        std::atomic<int64_t> reachNs{ 0 };
        std::atomic<int64_t> lastNs{ 0 };  // when it last asked
        std::atomic<bool> served{ false }; // the mix is made far enough ahead for it
        std::atomic<float> errorFrames{ 0.0f };
        std::atomic<float> speed{ 0.0f };
        std::atomic<uint64_t> dropouts{ 0 };

        // The worker's.
        std::unique_ptr<DesktopAudioDevice> device;
        std::unique_ptr<const Feeds> ownFeeds;
        std::string id;
        bool timer = false;
        bool link = false;
        uint64_t openedMs = 0;
        uint64_t lossesSeen = 0;

        // The device's thread's, while it is open.
        bool started = false;
        double pos = 0.0;                  // the mix frame it plays next
        double nominal = 1.0;              // mixed frames per device frame
        double error = 0.0;                // smoothed, in frames
        double trim = 0.0;                 // the lasting part of its speed correction
        int farOff = 0;                    // blocks in a row
        int64_t lastReachNs = 0;
        float curGain = 1.0f;
        DesktopResampler resampler;
        std::vector<float> span;           // the piece of the mix being resampled
        std::vector<float> part;           // one feed's sound
        std::vector<float> old;            // the same from where it fades over from
    };

    // What the configuration comes to with the devices there are now.
    struct Want {
        std::string id;
        std::vector<Member> members;
    };

    DesktopAudioMixer();

    static void Render(void* ctx, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    void RenderOutput(Output& out, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    double Follow(Output& out, uint32_t frames, int64_t nowNs, int64_t heardNs);
    void MixUpTo(int64_t end, double pos, int64_t deviceNs, int64_t heardNs);
    void Mix(int64_t at, uint32_t frames, int64_t deviceNs, int64_t heardNs);
    void Read(Output& out, const float* ring, float* stereo, uint32_t frames, double pos, double step, bool* missing);
    void RenderFeed(Output& out, Feed& feed, float* stereo, uint32_t frames, uint32_t left, double pos, double step, bool* missing);

    std::vector<Want> Wanted();
    MixSlot* MixFor(const std::string& key);
    void SetRouting();
    void Retire(uint64_t now);
    static void Add(float* to, const float* from, uint32_t frames, Level& level);
    static void Snap(Level& level) { level.cur = level.target.load(std::memory_order_relaxed); }
    bool OpenOutput(const std::string& id, std::string* error);
    void OpenTimer();
    void CloseOutput(Output& out, const char* why);
    void CloseAll(const char* why);
    void SetReference(Output* out);
    void SetFeeds(Output& out, const std::vector<Member>& members);
    void PrepareOutput(Output& out, int deviceRate);
    void Reconcile();
    void SetWarnings(std::vector<std::string> warnings);
    static void WaitNotRendering(const Output& out);

    // Twice what the longest delay takes, and more than 5 s of mix ahead.
    static constexpr int64_t RING = 1 << 19;
    static constexpr int MAX_OUTPUTS = 16;

    std::array<std::atomic<Source*>, SLOTS> m_sources{};
    std::array<std::atomic<float>, SLOTS> m_sourcePeaks{};
    std::atomic<float> m_gain{ 1.0f };
    std::array<Output, MAX_OUTPUTS> m_outputs;
    std::atomic<Output*> m_reference{ nullptr };

    // The mixes, all made to the same frame by the reference's thread.
    std::array<MixSlot, MAX_MIXES> m_mixes;
    std::array<BusSlot, MAX_BUSES> m_buses;
    std::array<Level, SLOTS> m_direct;
    std::atomic<bool> m_snap{ true };      // nothing plays yet, so levels needn't fade
    std::atomic<int64_t> m_head{ 0 };      // the frame mixed next
    std::vector<float> m_scratch;          // one source's block
    int64_t m_leadFrames = 0;              // how far ahead of the reference it is made

    // Where the reference is.
    std::atomic<uint32_t> m_posSeq{ 0 };   // odd while the fields below change
    std::atomic<double> m_posFrame{ 0.0 };
    std::atomic<int64_t> m_posNs{ 0 };
    std::atomic<int64_t> m_posHeardNs{ 0 };
    std::atomic<uint32_t> m_posDevice{ 0 };
    std::atomic<uint32_t> m_deviceCount{ 0 };
    bool ReadLine(double* frame, int64_t* ns, int64_t* heardNs, uint32_t* device) const;

    // Worker thread.
    Links* m_links = nullptr;
    uint64_t m_lastCheckMs = 0;
    std::map<std::string, std::pair<uint64_t, uint64_t>> m_failed;  // id: when it did, when to retry
    std::vector<std::string> m_warnings;

    std::mutex m_configLock;
    std::vector<Member> m_config;
    Routing m_routing;
    std::mutex m_statusLock;               // over m_outputs' coming and going
};
