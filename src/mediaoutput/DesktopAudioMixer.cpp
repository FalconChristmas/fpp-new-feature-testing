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

#include "DesktopAudioMixer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <thread>
#include <utility>

#include "Warnings.h"
#include "common.h"
#include "common_mini.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"

#include "AudioOutputStream.h"

namespace {
// How often the open device is looked at when nothing says it changed.
constexpr uint64_t kCheckMs = 1000;
// After a device couldn't be opened, or stopped taking samples.
constexpr uint64_t kRetryMs = 5000;
constexpr uint64_t kStalledMs = 2000;
// The resampler: a Kaiser-windowed sinc this many frames long (longer by as
// much as the device is slower), between this many phases of which it
// interpolates.
constexpr int kTaps = 32;
constexpr int kPhases = 256;
constexpr double kBeta = 8.0;

// Holding a device to the reference: what it is off by is smoothed over the
// first time and made up over the second (seconds), at no more than this speed.
constexpr double kSmoothS = 0.5;
constexpr double kCatchUpS = 2.0;
constexpr double kMaxSpeed = 0.002;
// Further off than this (frames) for a few blocks, it goes there at once.
constexpr double kFarOff = 240.0;
constexpr int kFarOffBlocks = 3;
// A change of place in the mix fades over this many frames of the device.
constexpr int kFade = 480;
// A level goes this much of the rest of the way to a new one each frame (3 ms),
// and is there when it is this close.
constexpr float kLevelStep = 1.0f / 144.0f;
constexpr float kLevelThere = 1e-5f;
// An input group that was taken away has faded out by then.
constexpr uint64_t kGoneMs = 200;
// The reference's times still say where it is for this long.
constexpr int64_t kLineNs = 200000000;
// The mix is made this much further ahead than the devices' times ask for.
constexpr int64_t kLeadMarginNs = 10000000;
constexpr int64_t kMaxReachNs = 1000000000;
// How long Start() waits for the devices to ask for their first samples.
constexpr int kFirstBlockMs = 500;

constexpr const char* kNoDeviceWarning = "This computer has no audio output device FPP can use, so there is no sound.";

std::atomic<bool> s_changed{ false };

uint64_t NowMs() {
    return (uint64_t)GetMonotonicTimeMS();
}
int64_t MonoNs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

// Takes the samples when there is no device, at the pace of the system clock.
class TimerDevice : public DesktopAudioDevice {
public:
    TimerDevice(RenderFn render, void* ctx) :
        m_render(render), m_ctx(ctx) {
    }
    bool Start(std::string*) override {
        m_thread = std::thread([this] {
            SetThreadName("FPP-NoAudio");
            constexpr int64_t kPeriodNs = 10000000;
            constexpr uint32_t kFrames = DesktopAudioMixer::RATE / 100;
            std::vector<float> block(kFrames * 2);
            int64_t next = MonoNs();
            while (!m_stop) {
                m_render(m_ctx, block.data(), kFrames, next + kPeriodNs, next + kPeriodNs);
                next += kPeriodNs;
                int64_t wait = next - MonoNs();
                if (wait > 0) {
                    std::this_thread::sleep_for(std::chrono::nanoseconds(wait));
                } else if (wait < -50 * kPeriodNs) {
                    next = MonoNs();  // the computer slept
                }
            }
        });
        return true;
    }
    ~TimerDevice() override {
        m_stop = true;
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }
    const std::string& Id() const override { return m_id; }
    const std::string& Name() const override { return m_name; }
    int Rate() const override { return DesktopAudioMixer::RATE; }
    bool StillGood() override { return true; }
    uint64_t Overloads() const override { return 0; }
    double LatencyMs() const override { return 0.0; }

private:
    const RenderFn m_render;
    void* const m_ctx;
    const std::string m_id;
    const std::string m_name = "(no device)";
    std::atomic<bool> m_stop{ false };
    std::thread m_thread;
};
// The cookbook filters (R. Bristow-Johnson), as b0 b1 b2 a1 a2 over a0.
std::array<double, 5> Biquad(const DesktopAudioMixer::Band& band, int rate) {
    using Filter = DesktopAudioMixer::Filter;
    const double w = 2.0 * M_PI * std::clamp(band.freq, 1.0, rate * 0.49) / rate;
    const double c = std::cos(w), alpha = std::sin(w) / (2.0 * std::clamp(band.q, 0.01, 100.0));
    const double a = std::pow(10.0, std::clamp(band.gainDb, -60.0, 60.0) / 40.0), root = 2.0 * std::sqrt(a) * alpha;
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = -2 * c, a2 = 0;
    switch (band.type) {
    case Filter::Peaking:
        b0 = 1 + alpha * a, b1 = -2 * c, b2 = 1 - alpha * a;
        a0 = 1 + alpha / a, a2 = 1 - alpha / a;
        break;
    case Filter::LowShelf:
    case Filter::HighShelf: {
        // A high shelf is a low one seen from the other end.
        const double m = band.type == Filter::LowShelf ? 1.0 : -1.0;
        b0 = a * ((a + 1) - m * (a - 1) * c + root);
        b1 = m * 2 * a * ((a - 1) - m * (a + 1) * c);
        b2 = a * ((a + 1) - m * (a - 1) * c - root);
        a0 = (a + 1) + m * (a - 1) * c + root;
        a1 = -m * 2 * ((a - 1) + m * (a + 1) * c);
        a2 = (a + 1) + m * (a - 1) * c - root;
        break;
    }
    case Filter::LowPass:
        b1 = 1 - c, b0 = b2 = b1 / 2;
        a0 = 1 + alpha, a2 = 1 - alpha;
        break;
    case Filter::HighPass:
        b1 = -(1 + c), b0 = b2 = -b1 / 2;
        a0 = 1 + alpha, a2 = 1 - alpha;
        break;
    case Filter::Notch:
        b0 = b2 = 1, b1 = -2 * c;
        a0 = 1 + alpha, a2 = 1 - alpha;
        break;
    case Filter::BandPass:
        b0 = alpha, b2 = -alpha;
        a0 = 1 + alpha, a2 = 1 - alpha;
        break;
    case Filter::AllPass:
        b0 = 1 - alpha, b1 = -2 * c, b2 = 1 + alpha;
        a0 = 1 + alpha, a2 = 1 - alpha;
        break;
    }
    return { b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0 };
}
}

DesktopAudioMixer& DesktopAudioMixer::Instance() {
    // Never destroyed: a device's thread may outlive static destructors.
    static DesktopAudioMixer* mixer = new DesktopAudioMixer();
    return *mixer;
}

bool DesktopAudioMixer::Enabled() {
    static const bool enabled = getSettingInt("DesktopAudioMixer") == 1;
    return enabled;
}

DesktopAudioMixer::DesktopAudioMixer() :
    m_scratch(BLOCK * 2) {
    for (auto& level : m_direct) {
        level.target = 1.0f;
    }
    for (auto& out : m_outputs) {
        out.mixer = this;
    }
    DesktopAudioDevice::Watch([] {
        s_changed = true;
        AudioOutputStream::WakeWorker();
    });
}

void DesktopAudioMixer::WaitNotRendering(const Output& out) {
    // What a device's thread uses is taken away by storing null and then
    // waiting here.  Both sides are sequentially consistent: either the
    // callback has yet to read it and finds it gone, or it is seen here to be
    // running.
    while (out.rendering.load()) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

void DesktopAudioMixer::AddSource(int slot, Source* source) {
    m_sources[slot].store(source);
}

void DesktopAudioMixer::RemoveSource(int slot) {
    m_sources[slot].store(nullptr);
    for (auto& out : m_outputs) {
        WaitNotRendering(out);
    }
}

void DesktopAudioMixer::Configure(std::vector<Member> members, Routing routing) {
    {
        std::lock_guard<std::mutex> lock(m_configLock);
        m_config = std::move(members);
        m_routing = std::move(routing);
    }
    s_changed = true;
    AudioOutputStream::WakeWorker();
}

// ---------------------------------------------------------------------------
// The worker thread

std::vector<DesktopAudioMixer::Want> DesktopAudioMixer::Wanted() {
    std::vector<Member> members;
    {
        std::lock_guard<std::mutex> lock(m_configLock);
        members = m_config;
    }
    std::vector<Want> wants;
    std::vector<std::string> warnings;
    for (auto& m : members) {
        std::string id = DesktopAudioDevice::FromSavedId(m.card);
        if (id.empty()) {
            std::string text = "Audio output device '" + (m.name.empty() ? m.card : m.name) + "' is not connected.";
            if (std::find(warnings.begin(), warnings.end(), text) == warnings.end()) {
                warnings.push_back(text);
            }
            continue;
        }
        auto it = std::find_if(wants.begin(), wants.end(), [&](auto& w) { return w.id == id; });
        if (it == wants.end()) {
            it = wants.insert(wants.end(), Want{ id, {} });
        }
        it->members.push_back(std::move(m));
    }
    if (wants.empty()) {
        std::string id = members.empty() ? DesktopSinkDevice() : "";
        if (id.empty()) {
            id = DesktopAudioDevice::DefaultId();
        }
        if (!id.empty()) {
            wants.push_back({ id, { Member{} } });
            for (auto& text : warnings) {
                text += " The sound plays on this computer's default output instead.";
            }
        }
    }
    SetWarnings(std::move(warnings));
    return wants;
}

void DesktopAudioMixer::SetWarnings(std::vector<std::string> warnings) {
    for (auto& w : m_warnings) {
        if (std::find(warnings.begin(), warnings.end(), w) == warnings.end()) {
            WarningHolder::RemoveWarning(AUDIO_CARD_MISSING_WARNING_ID, w);
        }
    }
    for (auto& w : warnings) {
        if (std::find(m_warnings.begin(), m_warnings.end(), w) == m_warnings.end()) {
            LogWarn(VB_MEDIAOUT, "%s\n", w.c_str());
            WarningHolder::AddWarning(AUDIO_CARD_MISSING_WARNING_ID, w);
        }
    }
    m_warnings = std::move(warnings);
}

void DesktopAudioMixer::Equalizer::Set(const std::vector<Band>& bands, int rate) {
    if (m_set == bands) {
        return;
    }
    m_set = bands;
    int n = std::min((int)bands.size(), MAX_BANDS);
    m_seq.fetch_add(1);
    for (int b = 0; b < n; b++) {
        auto c = Biquad(bands[b], rate);
        for (int k = 0; k < 5; k++) {
            m_coef[b * 5 + k].store(c[k]);
        }
    }
    m_bands.store(n);
    m_seq.fetch_add(1);
}

// The mix with this name, made if there is none yet.  Null when there are too many.
DesktopAudioMixer::MixSlot* DesktopAudioMixer::MixFor(const std::string& key) {
    MixSlot* slot = nullptr;
    for (auto& mix : m_mixes) {
        if (mix.used && mix.key == key) {
            return &mix;
        }
        if (!mix.used && !slot) {
            slot = &mix;
        }
    }
    if (!slot) {
        LogWarn(VB_MEDIAOUT, "Audio mixer: more than %d output groups play; the rest are silent\n", MAX_MIXES);
        return nullptr;
    }
    slot->ring.resize((size_t)RING * 2);
    slot->key = key;
    slot->used = true;
    // What goes into it is set before it is made, so it starts right.
    SetRouting();
    slot->active.store(true);
    return slot;
}

// Have the buses and what they feed be what the configuration says.
void DesktopAudioMixer::SetRouting() {
    Routing routing;
    {
        std::lock_guard<std::mutex> lock(m_configLock);
        routing = m_routing;
    }
    auto set = [](Level& level, double gain) {
        level.target.store((float)std::max(0.0, gain), std::memory_order_relaxed);
    };
    for (int slot = 0; slot < SLOTS; slot++) {
        set(m_direct[slot], routing.direct[slot] ? 1.0 : 0.0);
    }
    for (auto& bus : m_buses) {
        if (bus.active.load() && !bus.goneMs &&
            std::none_of(routing.buses.begin(), routing.buses.end(), [&](auto& b) { return b.key == bus.key; })) {
            for (auto& to : bus.to) {
                set(to, 0.0);
            }
            bus.goneMs = NowMs();
        }
    }
    for (const Bus& b : routing.buses) {
        BusSlot* bus = nullptr;
        for (auto& other : m_buses) {
            if (other.active.load() ? other.key == b.key : !bus) {
                bus = &other;
                if (other.active.load()) {
                    break;
                }
            }
        }
        if (!bus) {
            LogWarn(VB_MEDIAOUT, "Audio mixer: more than %d input groups; the rest are silent\n", MAX_BUSES);
            break;
        }
        const bool fresh = !bus->active.load();
        {
            std::lock_guard<std::mutex> lock(m_statusLock);
            bus->key = b.key;
            bus->meter = b.meter;
        }
        bus->goneMs = 0;
        for (int slot = 0; slot < SLOTS; slot++) {
            set(bus->send[slot], b.send[slot]);
        }
        set(bus->mono, b.mono ? 1.0 : 0.0);
        set(bus->gain, b.gain);
        bus->eq.Set(b.eq, RATE);
        for (int m = 0; m < MAX_MIXES; m++) {
            double gain = 0.0;
            for (auto& [key, g] : b.to) {
                if (m_mixes[m].used && m_mixes[m].key == key) {
                    gain = g;
                }
            }
            set(bus->to[m], gain);
        }
        if (fresh) {
            bus->part.resize(BLOCK * 2);
            for (auto& to : bus->to) {
                to.cur = 0.0f;  // it fades in as it is, once
            }
            for (auto& send : bus->send) {
                Snap(send);
            }
            Snap(bus->mono);
            Snap(bus->gain);
            bus->active.store(true);
        }
    }
}

// Free the mixes no card plays any more, and the buses that have faded out.
void DesktopAudioMixer::Retire(uint64_t now) {
    std::vector<MixSlot*> mixes;
    std::vector<BusSlot*> buses;
    for (auto& mix : m_mixes) {
        if (mix.used && std::none_of(m_outputs.begin(), m_outputs.end(), [&](auto& out) {
                return out.ownFeeds && std::any_of(out.ownFeeds->begin(), out.ownFeeds->end(), [&](auto& f) { return f->ring == mix.ring.data(); });
            })) {
            mix.active.store(false);
            mixes.push_back(&mix);
        }
    }
    for (auto& bus : m_buses) {
        if (bus.goneMs && now - bus.goneMs >= kGoneMs) {
            bus.active.store(false);
            buses.push_back(&bus);
        }
    }
    if (mixes.empty() && buses.empty()) {
        return;
    }
    for (auto& out : m_outputs) {
        WaitNotRendering(out);
    }
    for (auto* mix : mixes) {
        std::fill(mix->ring.begin(), mix->ring.end(), 0.0f);
        mix->used = false;
    }
    std::lock_guard<std::mutex> lock(m_statusLock);
    for (auto* bus : buses) {
        bus->goneMs = 0;
        bus->key.clear();
        bus->meter.clear();
    }
}

void DesktopAudioMixer::SetFeeds(Output& out, const std::vector<Member>& members) {
    auto feeds = std::make_unique<Feeds>();
    bool same = out.ownFeeds && out.ownFeeds->size() == members.size();
    for (size_t i = 0; i < members.size(); i++) {
        const Member& m = members[i];
        // The meter's name tells the groups a card is in apart.
        std::string key = m.mix + "\n" + m.meter + "\n" + m.card;
        while (std::any_of(feeds->begin(), feeds->end(), [&](auto& f) { return f->key == key; })) {
            key += "\n";
        }
        std::shared_ptr<Feed> feed;
        if (out.ownFeeds) {
            for (auto& f : *out.ownFeeds) {
                if (f->key == key) {
                    feed = f;
                }
            }
        }
        if (!feed) {
            feed = std::make_shared<Feed>();
            feed->key = key;
            feed->meter = m.meter;
            if (MixSlot* mix = MixFor(m.mix)) {
                feed->ring = mix->ring.data();
            }
        }
        same = same && (*out.ownFeeds)[i] == feed;
        feed->gain.store((float)std::max(0.0, m.gain), std::memory_order_relaxed);
        feed->delay.store((int64_t)std::llround(std::clamp(m.delayMs, 0.0, (double)MAX_DELAY_MS) * RATE / 1000.0), std::memory_order_relaxed);
        feed->left.store(m.left, std::memory_order_relaxed);
        feed->right.store(m.right, std::memory_order_relaxed);
        feed->eq.Set(m.eq, out.device->Rate());
        feeds->push_back(std::move(feed));
    }
    if (!same) {
        // Those that leave fade out first.
        bool leaving = false;
        for (size_t i = 0; out.ownFeeds && i < out.ownFeeds->size(); i++) {
            auto& f = (*out.ownFeeds)[i];
            if (std::find(feeds->begin(), feeds->end(), f) == feeds->end()) {
                f->gain.store(0.0f, std::memory_order_relaxed);
                leaving = true;
            }
        }
        if (leaving) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        std::unique_ptr<const Feeds> before = std::move(out.ownFeeds);
        {
            std::lock_guard<std::mutex> lock(m_statusLock);
            out.ownFeeds = std::move(feeds);
        }
        out.feeds.store(out.ownFeeds.get());
        WaitNotRendering(out);
    }
}

void DesktopAudioMixer::SetReference(Output* out) {
    Output* before = m_reference.exchange(nullptr);
    if (before) {
        WaitNotRendering(*before);
    }
    m_deviceCount.fetch_add(1);
    m_reference.store(out);
    if (out && before) {
        LogInfo(VB_MEDIAOUT, "Audio mixer: the show now follows '%s'\n", out->device->Name().c_str());
    }
}

bool DesktopAudioMixer::OpenOutput(const std::string& id, std::string* error) {
    auto it = std::find_if(m_outputs.begin(), m_outputs.end() - 1, [](auto& o) { return !o.device; });
    if (it == m_outputs.end() - 1) {  // the last is the timer's
        *error = "too many are in use";
        return false;
    }
    Output& out = *it;
    auto device = DesktopAudioDevice::Open(id, Render, &out, error);
    if (!device) {
        return false;
    }
    PrepareOutput(out, device->Rate());
    {
        std::lock_guard<std::mutex> lock(m_statusLock);
        out.device = std::move(device);
        out.id = id;
    }
    out.timer = false;
    out.openedMs = NowMs();
    return true;
}

void DesktopAudioMixer::OpenTimer() {
    Output& out = m_outputs.back();
    PrepareOutput(out, RATE);
    {
        std::lock_guard<std::mutex> lock(m_statusLock);
        out.device = std::make_unique<TimerDevice>(Render, &out);
        out.id.clear();
    }
    out.timer = true;
    out.openedMs = NowMs();
    SetFeeds(out, { Member{} });
    out.device->Start(nullptr);
    SetReference(&out);
}

void DesktopAudioMixer::CloseOutput(Output& out, const char* why) {
    if (!out.device) {
        return;
    }
    LogDebug(VB_MEDIAOUT, "Audio mixer: closing '%s' (%s)\n", out.device->Name().c_str(), why);
    if (m_reference.load() == &out) {
        SetReference(nullptr);
    }
    std::unique_ptr<DesktopAudioDevice> device;
    {
        std::lock_guard<std::mutex> lock(m_statusLock);
        device = std::move(out.device);
    }
    device.reset();
    std::lock_guard<std::mutex> lock(m_statusLock);
    out.feeds.store(nullptr);
    out.ownFeeds.reset();
    out.reachNs.store(0);
    out.id.clear();
}

void DesktopAudioMixer::CloseAll(const char* why) {
    bool any = false;
    for (auto& out : m_outputs) {
        any |= out.device != nullptr;
        CloseOutput(out, why);
    }
    if (any) {
        // What the next sound's delays reach back to is silence, and it starts
        // with no more latency than it needs.
        for (auto& mix : m_mixes) {
            std::fill(mix.ring.begin(), mix.ring.end(), 0.0f);
        }
        m_snap = true;
        m_leadFrames = 0;
        m_posNs.store(0);
    }
}

void DesktopAudioMixer::Reconcile() {
    uint64_t now = NowMs();
    std::vector<Want> wants = Wanted();
    SetRouting();
    auto wanted = [&](const Output& out) {
        return std::any_of(wants.begin(), wants.end(), [&](auto& w) { return w.id == out.id; });
    };
    auto usable = [&](const std::string& id) -> Output* {
        for (auto& out : m_outputs) {
            if (out.device && !out.timer && out.id == id) {
                return &out;
            }
        }
        return nullptr;
    };
    auto pickReference = [&] {
        Output* ref = m_reference.load();
        if (ref && !ref->timer && wanted(*ref)) {
            return;
        }
        for (auto& w : wants) {
            if (Output* out = usable(w.id)) {
                SetReference(out);
                return;
            }
        }
    };

    // Devices that went, or changed what they take.  If the reference is one
    // of them, another that is playing takes over first.
    std::vector<std::pair<Output*, const char*>> bad;
    for (auto& out : m_outputs) {
        if (!out.device || out.timer) {
            continue;
        }
        if (uint64_t n = out.device->Overloads() + out.dropouts.load(); n != out.lossesSeen) {
            LogDebug(VB_MEDIAOUT, "Audio mixer: '%s' had %d drop-outs\n", out.device->Name().c_str(), (int)(n - out.lossesSeen));
            out.lossesSeen = n;
        }
        const char* why = nullptr;
        if (!out.device->StillGood()) {
            why = "it went away or changed its format";
        } else if (now - out.openedMs > kStalledMs && MonoNs() - out.lastNs.load() > (int64_t)kStalledMs * 1000000) {
            why = "it stopped taking samples";
        }
        if (why) {
            LogInfo(VB_MEDIAOUT, "Audio mixer: leaving '%s': %s\n", out.device->Name().c_str(), why);
            bad.push_back({ &out, why });
        }
    }
    for (auto& [out, why] : bad) {
        if (m_reference.load() == out) {
            for (auto& w : wants) {
                Output* other = usable(w.id);
                if (other && std::none_of(bad.begin(), bad.end(), [&](auto& b) { return b.first == other; })) {
                    SetReference(other);
                    break;
                }
            }
        }
    }
    for (auto& [out, why] : bad) {
        CloseOutput(*out, why);
    }

    std::string error = "there is none";
    for (auto& w : wants) {
        Output* out = usable(w.id);
        if (out) {
            SetFeeds(*out, w.members);
            continue;
        }
        auto failed = m_failed.find(w.id);
        if (failed != m_failed.end() && now < failed->second.second) {
            error = "it can't be used";
            continue;
        }
        bool ok = OpenOutput(w.id, &error);
        if (ok) {
            out = usable(w.id);
            SetFeeds(*out, w.members);
            ok = out->device->Start(&error);
            if (!ok) {
                CloseOutput(*out, "it did not start");
            }
        }
        if (!ok) {
            LogWarn(VB_MEDIAOUT, "Audio mixer: can't play on '%s': %s\n",
                    w.members[0].name.empty() ? w.id.c_str() : w.members[0].name.c_str(), error.c_str());
            m_failed[w.id] = { now, now + kRetryMs };
            continue;
        }
        m_failed.erase(w.id);
        LogInfo(VB_MEDIAOUT, "Audio mixer: playing on '%s' at %d Hz, %.1f ms latency\n",
                out->device->Name().c_str(), out->device->Rate(), out->device->LatencyMs());
    }
    pickReference();
    bool real = false;
    for (auto& out : m_outputs) {
        real |= out.device && !out.timer && wanted(out);
    }
    for (auto& out : m_outputs) {
        if (out.device && (out.timer ? real : !wanted(out))) {
            CloseOutput(out, out.timer ? "a device is back" : "it is not to be used");
        }
    }
    if (!real && !m_outputs.back().device) {
        LogWarn(VB_MEDIAOUT, "Audio mixer: no output device (%s); the show goes on without sound\n", error.c_str());
        OpenTimer();
    }
    Retire(now);
    if (!real) {
        auto warnings = m_warnings;
        if (std::find(warnings.begin(), warnings.end(), kNoDeviceWarning) == warnings.end()) {
            warnings.push_back(kNoDeviceWarning);
        }
        SetWarnings(std::move(warnings));
    }
}

void DesktopAudioMixer::Start() {
    if (std::any_of(m_outputs.begin(), m_outputs.end(), [](auto& o) { return o.device != nullptr; })) {
        return;
    }
    s_changed = false;
    m_failed.clear();
    Reconcile();
    m_lastCheckMs = NowMs();
    // How far ahead to mix comes from what each of several devices asks for.
    // Found out while sound plays, that would leave a gap in it.
    int open = 0;
    for (auto& out : m_outputs) {
        open += out.device != nullptr;
    }
    for (int ms = 0; open > 1 && ms < kFirstBlockMs; ms += 5) {
        if (std::all_of(m_outputs.begin(), m_outputs.end(), [](auto& o) { return !o.device || o.reachNs.load() != 0; })) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void DesktopAudioMixer::Service() {
    if (std::none_of(m_outputs.begin(), m_outputs.end(), [](auto& o) { return o.device != nullptr; })) {
        return;
    }
    if (std::none_of(m_sources.begin(), m_sources.end(), [](auto& s) { return s.load() != nullptr; })) {
        CloseAll("idle");
        return;
    }
    uint64_t now = NowMs();
    if (!s_changed && now - m_lastCheckMs < kCheckMs) {
        return;
    }
    if (s_changed.exchange(false)) {
        // Perhaps a device is back.  Not at once after a failure, though:
        // trying one that can't be used can itself count as a change.
        for (auto& [id, when] : m_failed) {
            when.second = std::min(when.second, std::max(now, when.first + kCheckMs));
        }
    }
    m_lastCheckMs = now;
    Reconcile();
}

void DesktopAudioMixer::Shutdown() {
    CloseAll("fppd shutting down");
}

// ---------------------------------------------------------------------------
// Any thread

bool DesktopAudioMixer::ReadLine(double* frame, int64_t* ns, int64_t* heardNs, uint32_t* device) const {
    for (int tries = 0; tries < 100; tries++) {
        uint32_t seq = m_posSeq.load();
        *frame = m_posFrame.load();
        *ns = m_posNs.load();
        *heardNs = m_posHeardNs.load();
        *device = m_posDevice.load();
        if (!(seq & 1) && m_posSeq.load() == seq) {
            return *ns != 0;
        }
    }
    return false;
}

bool DesktopAudioMixer::GetPosition(Position* p) const {
    double frame;
    int64_t heardNs;
    uint32_t device;
    bool known = ReadLine(&frame, &p->ns, &heardNs, &device);
    p->frame = (int64_t)std::llround(frame);
    p->device = m_deviceCount.load();
    return known && device == p->device;  // else the new one has yet to start
}

std::vector<std::pair<std::string, float>> DesktopAudioMixer::PeakLevels() {
    std::vector<std::pair<std::string, float>> levels;
    for (int slot = 1; slot <= StreamSlotManager::MAX_SLOTS; slot++) {
        levels.emplace_back("fppd_stream_" + std::to_string(slot), std::min(1.0f, m_sourcePeaks[slot].exchange(0.0f)));
    }
    std::lock_guard<std::mutex> lock(m_statusLock);
    for (auto& bus : m_buses) {
        if (!bus.meter.empty()) {
            levels.emplace_back(bus.meter, std::min(1.0f, bus.peak.exchange(0.0f)));
        }
    }
    for (auto& out : m_outputs) {
        if (out.ownFeeds) {
            for (auto& f : *out.ownFeeds) {
                if (!f->meter.empty()) {
                    levels.emplace_back(f->meter, std::min(1.0f, f->peak.exchange(0.0f)));
                }
            }
        }
    }
    return levels;
}

std::vector<DesktopAudioMixer::OutputStatus> DesktopAudioMixer::Status() {
    std::vector<OutputStatus> all;
    std::lock_guard<std::mutex> lock(m_statusLock);
    for (auto& out : m_outputs) {
        if (out.device) {
            all.push_back({ out.id, out.device->Name(), m_reference.load() == &out, out.errorFrames.load() * 1e6 / RATE,
                            out.speed.load() * 1e6, out.device->Overloads() + out.dropouts.load() });
        }
    }
    return all;
}

// ---------------------------------------------------------------------------
// The devices' threads

void DesktopAudioMixer::Render(void* ctx, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    Output& out = *static_cast<Output*>(ctx);
    out.rendering.store(true);
    out.mixer->RenderOutput(out, stereo, frames, deviceNs, heardNs);
    out.rendering.store(false);
}

// `from` at `level`, added to `to`.
void DesktopAudioMixer::Add(float* to, const float* from, uint32_t frames, Level& level) {
    const float target = level.target.load(std::memory_order_relaxed);
    float cur = level.cur;
    uint32_t f = 0;
    for (; f < frames && cur != target; f++) {
        cur += (target - cur) * kLevelStep;
        if (std::fabs(target - cur) < kLevelThere) {
            cur = target;
        }
        to[2 * f] += from[2 * f] * cur;
        to[2 * f + 1] += from[2 * f + 1] * cur;
    }
    level.cur = cur;
    if (cur == 0.0f) {
        return;
    }
    for (uint32_t i = f * 2; i < frames * 2; i++) {
        to[i] += from[i] * cur;
    }
}

void DesktopAudioMixer::Mix(int64_t at, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    // The callers keep `frames` from running past the ring's end.
    const size_t offset = (size_t)(at & (RING - 1)) * 2, samples = (size_t)frames * 2;
    std::array<MixSlot*, MAX_MIXES> mixes{};
    std::array<BusSlot*, MAX_BUSES> buses{};
    for (int m = 0; m < MAX_MIXES; m++) {
        if (m_mixes[m].active.load()) {
            mixes[m] = &m_mixes[m];
            std::memset(mixes[m]->ring.data() + offset, 0, samples * sizeof(float));
        }
    }
    const bool snap = m_snap.exchange(false);
    if (snap) {
        for (auto& level : m_direct) {
            Snap(level);
        }
    }
    for (int b = 0; b < MAX_BUSES; b++) {
        if (m_buses[b].active.load()) {
            BusSlot& bus = *(buses[b] = &m_buses[b]);
            std::memset(bus.part.data(), 0, samples * sizeof(float));
            if (snap) {
                std::for_each(bus.send.begin(), bus.send.end(), Snap);
                std::for_each(bus.to.begin(), bus.to.end(), Snap);
                Snap(bus.mono);
                Snap(bus.gain);
            }
        }
    }

    for (int slot = 0; slot < SLOTS; slot++) {
        Source* s = m_sources[slot].load();
        if (!s) {
            Snap(m_direct[slot]);
            for (auto* bus : buses) {
                if (bus) {
                    Snap(bus->send[slot]);
                }
            }
            continue;
        }
        s->MixPull(m_scratch.data(), frames, deviceNs, heardNs);
        float peak = m_sourcePeaks[slot].load(std::memory_order_relaxed);
        for (size_t i = 0; i < samples; i++) {
            peak = std::max(peak, std::fabs(m_scratch[i]));
        }
        m_sourcePeaks[slot].store(peak, std::memory_order_relaxed);
        const float direct = m_direct[slot].cur;
        float after = direct;
        for (auto* mix : mixes) {
            if (!mix) {
                continue;
            }
            float* to = mix->ring.data() + offset;
            if (mix->key.empty()) {
                for (size_t i = 0; i < samples; i++) {
                    to[i] += m_scratch[i];
                }
            } else {
                m_direct[slot].cur = direct;  // the same for each
                Add(to, m_scratch.data(), frames, m_direct[slot]);
                after = m_direct[slot].cur;
            }
        }
        m_direct[slot].cur = after;
        for (auto* bus : buses) {
            if (bus) {
                Add(bus->part.data(), m_scratch.data(), frames, bus->send[slot]);
            }
        }
    }

    for (auto* bus : buses) {
        if (!bus) {
            continue;
        }
        float* x = bus->part.data();
        if (bus->mono.cur != 0.0f || !bus->mono.Settled()) {
            // Both sides' half, and from there to what they were.
            for (uint32_t f = 0; f < frames; f++) {
                float target = bus->mono.target.load(std::memory_order_relaxed), &m = bus->mono.cur;
                m += (target - m) * kLevelStep;
                if (std::fabs(target - m) < kLevelThere) {
                    m = target;
                }
                float mid = 0.5f * (x[2 * f] + x[2 * f + 1]);
                x[2 * f] += m * (mid - x[2 * f]);
                x[2 * f + 1] += m * (mid - x[2 * f + 1]);
            }
        }
        bus->eq.Run(x, frames);
        std::memset(m_scratch.data(), 0, samples * sizeof(float));
        Add(m_scratch.data(), x, frames, bus->gain);
        float peak = bus->peak.load(std::memory_order_relaxed);
        for (size_t i = 0; i < samples; i++) {
            peak = std::max(peak, std::fabs(m_scratch[i]));
        }
        bus->peak.store(peak, std::memory_order_relaxed);
        for (int m = 0; m < MAX_MIXES; m++) {
            if (mixes[m] && !mixes[m]->key.empty()) {
                Add(mixes[m]->ring.data() + offset, m_scratch.data(), frames, bus->to[m]);
            } else {
                Snap(bus->to[m]);
            }
        }
    }
}

// Mix up to frame `end`, for a reference that takes frame `pos` at `deviceNs`.
void DesktopAudioMixer::MixUpTo(int64_t end, double pos, int64_t deviceNs, int64_t heardNs) {
    int64_t head = m_head.load(std::memory_order_relaxed);
    auto part = [&](int64_t left, int64_t most) {
        return (uint32_t)std::min({ left, most, RING - (head & (RING - 1)) });
    };
    // Nothing was mixed while there was no reference.  That time has passed:
    // the sources skip what belonged in it by what they are told is heard.
    int64_t resume = (int64_t)pos;
    if (resume - head > RING) {
        head = resume - RING;
    }
    while (head < resume) {
        uint32_t n = part(resume - head, RING);
        for (auto& mix : m_mixes) {
            if (mix.active.load()) {
                std::memset(mix.ring.data() + (size_t)(head & (RING - 1)) * 2, 0, (size_t)n * 2 * sizeof(float));
            }
        }
        head += n;
    }
    while (head < end) {
        uint32_t n = part(end - head, BLOCK);
        int64_t later = (int64_t)(((double)head - pos) * 1e9 / RATE);
        Mix(head, n, deviceNs + later, heardNs + later);
        head += n;
        m_head.store(head, std::memory_order_release);
    }
    m_head.store(head, std::memory_order_release);
}

// Where a device that isn't the reference has to be in the mix, and how fast
// it has to go to get and stay there.  Returns the frames of the mix to play
// per frame of the device; 0 while there is nothing to go by yet.
double DesktopAudioMixer::Follow(Output& out, uint32_t frames, int64_t nowNs, int64_t heardNs) {
    double frame;
    int64_t ns, lineHeardNs;
    uint32_t device;
    if (!ReadLine(&frame, &ns, &lineHeardNs, &device) || nowNs - ns > kLineNs) {
        // The reference is being replaced: carry on.
        return out.started ? out.nominal * (1.0 + out.trim) : 0.0;
    }
    double target = frame + (double)(heardNs - lineHeardNs) * RATE / 1e9;
    double error = out.pos - target;
    out.farOff = std::fabs(error) > kFarOff ? out.farOff + 1 : 0;
    if (!out.started || out.farOff >= kFarOffBlocks) {
        if (out.started) {
            if (const Feeds* feeds = out.feeds.load()) {
                for (auto& f : *feeds) {
                    f->fadeFrom = (double)f->curDelay - error;
                    f->fadeLeft = kFade;
                }
            }
        }
        out.pos = target;
        out.error = error = 0.0;
        out.farOff = 0;
    }
    const double dt = frames * out.nominal / RATE;
    if (!out.farOff) {
        out.error += (error - out.error) * std::min(1.0, dt / kSmoothS);
        out.trim = std::clamp(out.trim - out.error / RATE / (4.0 * kCatchUpS * kCatchUpS) * dt, -kMaxSpeed, kMaxSpeed);
    }
    double speed = std::clamp(out.trim - out.error / RATE / kCatchUpS, -kMaxSpeed, kMaxSpeed);
    out.errorFrames.store((float)out.error, std::memory_order_relaxed);
    out.speed.store((float)speed, std::memory_order_relaxed);
    return out.nominal * (1.0 + speed);
}

// `frames` of the mix from `pos` on, at `step` mixed frames each; silence for
// what isn't in the ring (yet, or any more).
void DesktopAudioMixer::Read(Output& out, const float* ring, float* stereo, uint32_t frames, double pos, double step, bool* missing) {
    const int64_t first = (int64_t)std::floor(pos);
    const bool plain = step == 1.0 && pos == (double)first;
    const int taps = out.taps, half = taps / 2;
    const int64_t from = plain ? first : first - (half - 1);
    const int64_t span = plain ? frames : (int64_t)((pos - first) + (frames - 1) * step) + taps;
    // The ring's oldest part is being written over.
    const int64_t head = m_head.load(std::memory_order_acquire), oldest = head - RING + RING / 8;
    float* x = plain ? stereo : out.span.data();
    for (int64_t done = 0; done < span;) {
        int64_t at = from + done, in = at & (RING - 1);
        int64_t n = std::min(span - done, RING - in);
        if (at < oldest) {
            n = std::min(n, oldest - at);
        } else if (at < head) {
            n = std::min(n, head - at);
            std::memcpy(x + done * 2, ring + in * 2, (size_t)n * 2 * sizeof(float));
            done += n;
            continue;
        } else {
            *missing = true;
        }
        std::memset(x + done * 2, 0, (size_t)n * 2 * sizeof(float));
        done += n;
    }
    if (plain) {
        return;
    }
    const double start = pos - first;
    for (uint32_t f = 0; f < frames; f++) {
        double p = start + f * step;
        uint32_t i = (uint32_t)p;
        double phase = (p - i) * kPhases;
        int ph = std::min((int)phase, kPhases - 1);
        float fr = (float)(phase - ph);
        const float* c0 = out.table.data() + (size_t)ph * taps;
        const float* c1 = c0 + taps;
        const float* y = x + (size_t)i * 2;
        float l = 0.0f, r = 0.0f;
        for (int k = 0; k < taps; k++) {
            float c = c0[k] + fr * (c1[k] - c0[k]);
            l += c * y[2 * k];
            r += c * y[2 * k + 1];
        }
        stereo[2 * f] = l;
        stereo[2 * f + 1] = r;
    }
}

void DesktopAudioMixer::Equalizer::Chain::Run(const float* in, float* out, uint32_t frames) {
    if (in != out) {
        std::memcpy(out, in, (size_t)frames * 2 * sizeof(float));
    }
    for (int b = 0; b < bands; b++) {
        const double* c = &coef[b * 5];
        for (int side = 0; side < 2; side++) {
            double* z = &state[b * 4 + side * 2];
            double z0 = z[0], z1 = z[1];
            for (uint32_t f = 0; f < frames; f++) {
                double x = out[2 * f + side], y = c[0] * x + z0;
                z0 = c[1] * x - c[3] * y + z1;
                z1 = c[2] * x - c[4] * y;
                out[2 * f + side] = (float)y;
            }
            // Too small to hear, but slow to compute with.
            z[0] = std::fabs(z0) < 1e-20 ? 0.0 : z0;
            z[1] = std::fabs(z1) < 1e-20 ? 0.0 : z1;
        }
    }
}

// `frames` is a BLOCK at most.
void DesktopAudioMixer::Equalizer::Run(float* stereo, uint32_t frames) {
    if (uint32_t seq = m_seq.load(); seq != m_seen && !(seq & 1) && !m_fadeLeft) {
        int bands = m_bands.load();
        std::array<double, MAX_BANDS * 5> coef;
        for (int k = 0; k < bands * 5; k++) {
            coef[k] = m_coef[k].load();
        }
        if (m_seq.load() == seq) {
            if (m_ran) {
                m_old = m_now;
                m_fadeLeft = kFade;
            }
            // A band that wasn't there starts from rest.
            for (int k = m_now.bands * 4; k < bands * 4; k++) {
                m_now.state[k] = 0.0;
            }
            m_now.coef = coef;
            m_now.bands = bands;
            m_seen = seq;
        }
    }
    m_ran = true;
    if (m_fadeLeft) {
        m_old.Run(stereo, m_part.data(), frames);
    }
    m_now.Run(stereo, stereo, frames);
    for (uint32_t f = 0; f < frames && m_fadeLeft; f++) {
        float w = (float)m_fadeLeft-- / kFade;
        stereo[2 * f] += w * (m_part[2 * f] - stereo[2 * f]);
        stereo[2 * f + 1] += w * (m_part[2 * f + 1] - stereo[2 * f + 1]);
    }
}

// Add `frames` of what `feed` plays to `stereo`; `left` is how many of the
// device's block are still to come, these included.
void DesktopAudioMixer::RenderFeed(Output& out, Feed& feed, float* stereo, uint32_t frames, uint32_t left, double pos, double step, bool* missing) {
    int64_t delay = feed.delay.load(std::memory_order_relaxed);
    if (feed.fresh) {
        feed.curDelay = delay;
    } else if (delay != feed.curDelay && !feed.fadeLeft) {
        feed.fadeFrom = (double)feed.curDelay;
        feed.fadeLeft = kFade;
        feed.curDelay = delay;
    }
    if (!feed.ring) {
        return;
    }
    float* x = out.part.data();
    Read(out, feed.ring, x, frames, pos - (double)feed.curDelay, step, missing);
    if (feed.fadeLeft) {
        bool ignored = false;
        Read(out, feed.ring, out.old.data(), frames, pos - feed.fadeFrom, step, &ignored);
        for (uint32_t f = 0; f < frames && feed.fadeLeft; f++) {
            float w = (float)feed.fadeLeft-- / kFade;
            x[2 * f] += w * (out.old[2 * f] - x[2 * f]);
            x[2 * f + 1] += w * (out.old[2 * f + 1] - x[2 * f + 1]);
        }
    }

    feed.eq.Run(x, frames);

    const Side sides[2] = { feed.left.load(std::memory_order_relaxed), feed.right.load(std::memory_order_relaxed) };
    float target = feed.gain.load(std::memory_order_relaxed);
    if (feed.fresh && !out.started) {
        feed.curGain = target;  // the device starts with it; a later one fades in
    }
    feed.fresh = false;
    float gain = feed.curGain, ramp = (target - gain) / left, peak = feed.peak.load(std::memory_order_relaxed);
    for (uint32_t f = 0; f < frames; f++) {
        gain += ramp;
        for (int side = 0; side < 2; side++) {
            float v = 0.0f;
            switch (sides[side]) {
            case Side::Left: v = x[2 * f]; break;
            case Side::Right: v = x[2 * f + 1]; break;
            case Side::Both: v = 0.5f * (x[2 * f] + x[2 * f + 1]); break;
            case Side::None: break;
            }
            v *= gain;
            peak = std::max(peak, std::fabs(v));
            stereo[2 * f + side] += v;
        }
    }
    feed.curGain = frames == left ? target : gain;
    feed.peak.store(peak, std::memory_order_relaxed);
}

void DesktopAudioMixer::RenderOutput(Output& out, float* stereo, uint32_t frames, int64_t deviceNs, int64_t heardNs) {
    std::memset(stereo, 0, (size_t)frames * 2 * sizeof(float));
    if (!frames) {
        return;
    }
    const int64_t now = MonoNs();
    const int64_t blockNs = (int64_t)(frames * out.nominal * 1e9 / RATE);
    // The lower of two in a row: one odd time must not add to the latency.
    const int64_t reach = std::clamp<int64_t>(heardNs + blockNs - now, 1, kMaxReachNs);
    if (int64_t sure = std::min(reach, out.lastReachNs); sure > out.reachNs.load()) {
        out.reachNs.store(sure);
    }
    out.lastReachNs = reach;
    out.lastNs.store(now);

    const bool reference = m_reference.load() == &out;
    double step = out.nominal;
    if (reference) {
        if (!out.started) {
            // Where the one before it would be, or a new start.
            double frame;
            int64_t ns, lineHeardNs;
            uint32_t device;
            out.pos = (double)m_head.load();
            if (ReadLine(&frame, &ns, &lineHeardNs, &device)) {
                out.pos = std::max(frame, std::round(frame + (double)(heardNs - lineHeardNs) * RATE / 1e9));
            }
        }
        out.errorFrames.store(0.0f, std::memory_order_relaxed);
        out.speed.store(0.0f, std::memory_order_relaxed);
        m_posSeq.fetch_add(1);
        m_posFrame.store(out.pos);
        m_posNs.store(deviceNs);
        m_posHeardNs.store(heardNs);
        m_posDevice.store(m_deviceCount.load());
        m_posSeq.fetch_add(1);

        // Another device may take, right before this one's next block, what is
        // heard as far ahead as it ever reaches.
        int64_t most = 0;
        for (auto& other : m_outputs) {
            if (&other != &out) {
                most = std::max(most, other.reachNs.load());
            }
        }
        if (most) {
            int64_t lead = most - out.reachNs.load() + blockNs + kLeadMarginNs;
            m_leadFrames = std::max(m_leadFrames, lead * RATE / 1000000000);
        }
        const bool plain = step == 1.0 && out.pos == std::floor(out.pos);
        int64_t need = plain ? (int64_t)out.pos + frames : (int64_t)(out.pos + (frames - 1) * step) + out.taps / 2 + 1;
        MixUpTo(need + m_leadFrames, out.pos, deviceNs, heardNs);
        for (auto& other : m_outputs) {
            if (&other == &out || other.reachNs.load()) {
                other.served.store(true, std::memory_order_relaxed);
            }
        }
    } else {
        step = Follow(out, frames, now, heardNs);
        if (step == 0.0) {
            return;
        }
    }

    const Feeds* feeds = out.feeds.load();
    bool missing = false;
    for (uint32_t done = 0; feeds && done < frames;) {
        uint32_t n = std::min(frames - done, BLOCK);
        for (auto& f : *feeds) {
            RenderFeed(out, *f, stereo + (size_t)done * 2, n, frames - done, out.pos + done * step, step, &missing);
        }
        done += n;
    }
    out.pos += frames * step;
    // Until the reference knows how far ahead a device asks, there is only the
    // silence before the sound to miss.
    if (missing && out.served.load(std::memory_order_relaxed)) {
        out.dropouts.fetch_add(1, std::memory_order_relaxed);
    }

    // FPP's volume, reached over the block so that a change doesn't click.
    float target = m_gain.load(std::memory_order_relaxed);
    float gain = out.started ? out.curGain : target, ramp = (target - gain) / frames;
    for (uint32_t f = 0; f < frames; f++) {
        gain += ramp;
        // Several streams at once can add up to more than full scale.
        stereo[2 * f] = std::clamp(stereo[2 * f] * gain, -1.0f, 1.0f);
        stereo[2 * f + 1] = std::clamp(stereo[2 * f + 1] * gain, -1.0f, 1.0f);
    }
    out.curGain = target;
    out.started = true;
}

void DesktopAudioMixer::PrepareOutput(Output& out, int deviceRate) {
    out.started = false;
    out.served = false;
    out.pos = out.error = out.trim = 0.0;
    out.farOff = 0;
    out.lastReachNs = 0;
    out.reachNs = 0;
    out.lastNs = 0;
    out.errorFrames = 0.0f;
    out.speed = 0.0f;
    out.dropouts = 0;
    out.lossesSeen = 0;
    out.nominal = (double)RATE / deviceRate;
    out.taps = kTaps * (int)std::ceil(std::max(1.0, out.nominal));
    const int taps = out.taps, half = taps / 2;
    out.span.assign(((size_t)(BLOCK * out.nominal * 1.01) + taps + 8) * 2, 0.0f);
    out.part.assign(BLOCK * 2, 0.0f);
    out.old.assign(BLOCK * 2, 0.0f);
    // What a slower device can't carry has to go, or it folds back.
    const double cutoff = std::min(1.0, 1.0 / out.nominal);
    auto bessel0 = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 40; k++) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    out.table.assign((size_t)(kPhases + 1) * taps, 0.0f);
    std::vector<double> row(taps);
    for (int ph = 0; ph <= kPhases; ph++) {
        double frac = (double)ph / kPhases, sum = 0.0;
        for (int k = 0; k < taps; k++) {
            // Tap k reads mixed frame i + k - (half - 1).
            double x = (double)(k - (half - 1)) - frac;
            double a = M_PI * x * cutoff;
            double r = x / half;
            double w = std::fabs(r) >= 1.0 ? 0.0 : bessel0(kBeta * std::sqrt(1.0 - r * r)) / bessel0(kBeta);
            row[k] = (x == 0.0 ? 1.0 : std::sin(a) / a) * w;
            sum += row[k];
        }
        for (int k = 0; k < taps; k++) {
            out.table[(size_t)ph * taps + k] = (float)(row[k] / sum);
        }
    }
}
