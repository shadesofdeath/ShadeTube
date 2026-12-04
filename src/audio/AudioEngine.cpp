// AudioEngine: command queue + render loop on ONE engine thread.
//
// Threads involved in playback:
//   - caller threads (UI): public methods only enqueue commands / store atomics; getters read
//     atomics (lock-free) or take a tiny mutex (bufferedFraction, spectrum).
//   - engine thread ("st-audio-engine", MMCSS "Audio"): owns every Track, the WASAPI client and
//     all playback state. It sleeps in plat::waitAny on {wake event, output event} (WASAPI's event; on Linux the
//     miniaudio output's, set when its callback took audio):
//     the WASAPI event drives rendering (~every 10 ms while the client runs); the wake event is
//     signalled by commands, tracks (format known / data / end / error) and device notifications.
//     It never blocks on the network or on Media Foundation: tracks decode on their own threads
//     and are destroyed only after their threads have exited (retire -> reap).
//     When paused/idle the WASAPI client is stopped and the thread waits with no timeout (0% CPU).
//   - per Track: a download thread (ProgressiveBuffer) and a decode thread (Track).
//
// Discontinuities never click: every pause / seek / open / stop first moves ~10 ms of the current
// audio into a "tail" with a fade-out applied (the action itself then happens immediately); the
// render loop plays the tail and fades new audio in over 10 ms. Volume changes slew over 30 ms.
//
// Audible position: every block written to the device is recorded as a Run (track tag + track
// frame position). played = framesWritten - GetCurrentPadding(); the run containing `played` is
// what is audible now. Gapless transitions (onEnded(finished, next)) and the natural end
// (onEnded(tag, 0)) are fired when they become audible, not when they are decoded.
//
// Crossfade: when the preloaded track asks for one (StreamSource::crossfadeMs) and the current track has that much
// left, the preloaded track becomes `cur` and the old one keeps playing as `fading`, mixed under it with equal-power
// curves until it ends; positions and the transition event follow the incoming track from the first mixed block. A
// pause / seek / open / stop during the mix captures both into the tail and drops the outgoing track. An incoming track
// that ends before the fade does leaves the outgoing one fading under the track after it (at full level), or alone.
//
// AutoMix (StreamSource::transition, audio/AutoMix): a MixJob thread decodes the outgoing song's end and the incoming
// song's start once both are downloaded and finds their beat grids; the engine thread then plans the transition (mix-out
// frame of cur, mix-in frame of next), seeks next to its mix-in point and stops reading cur exactly at the mix-out frame.
// There next becomes cur, read through the stretcher at the plan's tempo (beat anchors keep its beats on the grid), the
// old cur becomes `fading` at 1x, and automix::Mixer mixes the two through their crossovers (curPath / fadingPath). After
// the overlap cur's tempo glides back to 1 and it stays on its crossover's allpass until the next fade boundary. No plan
// (no beat, tempos far apart), a job not done in time, or a missed mix-out point: the smart crossfade instead.
//
// DSP order per block: [time stretch -> silence trimming] -> crossfade mix -> [voice boost] -> equalizer -> headphone
// correction -> spectrum -> volume / fades / loudness gain; then the whole device block (the preview voice mixed in)
// through the crossfeed (audio/Crossfeed, setCrossfeed) and the look-ahead limiter (audio/Limiter: -0.3 dBFS ceiling,
// 5 ms late) instead of hard clipping. Silence trimming and the voice boost run only for a track whose speech settings
// ask for them (podcast episodes); the headphone correction is the open device's profile (setDeviceEq). The crossfeed
// works on the device block, not per track, so the tail, a mix's outgoing song and the preview share one filter state
// (nothing to hand over at a boundary). It is linear and treats both channels alike, so the per-channel equalizers and
// the volume before it commute with it; it keeps L + R, so the spectrum tap before it sees the mono mix it would see
// after it.
//
// Live tracks: (re)starting waits for a jitter margin (kLivePrebufferMs, more after a stall) instead of 0.25 s;
// pause / play tell the track (it keeps only the newest audio while paused and flushes what went stale), seek is
// ignored, and stream titles are fired (onTitle) once the audio they start with is audible.
//
// Preview voice (openPreview): its own Track mixed in at the end of render(), after the current track's block and
// before the limiter: equalizer (a filter state of its own), its loudness gain, the volume and a fade envelope. While it
// plays, the current track's block is scaled by `duck`; once that reached 0 a seekable current track is held (render()
// stops reading it, so positions stay), a live one keeps being read at 0 (it stays live).
#include "audio/AudioEngine.h"

#include "audio/AutoMix.h"
#include "audio/Limiter.h"
#include "audio/LiveStream.h"
#include "audio/ProgressiveBuffer.h"
#include "audio/Spectrum.h"
#include "audio/TimeStretch.h"
#include "audio/Track.h"
#include "audio/Platform.h"
#include "core/Log.h"

#ifdef _WIN32
#include "audio/WasapiOutput.h"

#include <avrt.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#else
#include "audio/MiniaudioOutput.h"

#include <time.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <mutex>
#include <numbers>
#include <optional>
#include <thread>
#include <vector>

namespace st::audio {

#ifdef _WIN32
using Output = WasapiOutput;
#else
using Output = MiniaudioOutput;
#endif

namespace {

constexpr float kFadeSeconds = 0.010f;        // pause / resume / seek / open fades
constexpr float kVolumeRampSeconds = 0.030f;  // full-scale volume slew time
constexpr uint64_t kLoadingDelayMs = 150;    // stalls / seeks shorter than this don't flash "Loading"
constexpr double kPrebufferSeconds = 0.25;    // decoded audio needed before (re)starting after open/seek
constexpr double kRebufferSeconds = 0.75;     // ... after a mid-track stall (avoid stutter)
constexpr int64_t kLivePrebufferMs = 2000;    // live: audio buffered ahead before starting (jitter margin)
constexpr int64_t kLiveRebufferMs = 3000;     // ... after a stall (the network just proved to be slow)
constexpr uint64_t kLiveMaxWaitMs = 10000;   // ... but never wait longer than this once something is decoded
// Smart crossfade: under this peak level (-50 dBFS) audio counts as silence. A song whose last seconds went silent hands
// over at once (after kSilentTailMs of it, within kSilentTailWindowMs of its end), and the incoming song starts at its
// first sound (up to kSkipLeadMs of leading silence dropped).
constexpr float kSilence = 0.00316f;
constexpr int64_t kSilentTailMs = 1500;
constexpr int64_t kSilentTailWindowMs = 20000;
constexpr int64_t kSkipLeadMs = 5000;
// Preview voice: the current track fades out under it and back in after it; the preview's own fades.
constexpr float kDuckOutSeconds = 0.25f;
constexpr float kDuckInSeconds = 0.40f;
constexpr float kPreviewInSeconds = 0.35f;
constexpr float kPreviewOutSeconds = 0.25f;
constexpr double kPreviewPrebufferSeconds = 0.5;   // decoded before it fades in (it never rebuffers: a short sample)
constexpr float kHalfPiF = 1.57079632679f;

// Perceptual volume curve: cubic (~ -18 dB at 50%, close to perceived loudness).
float perceptualGain(float linear) {
    const float v = std::clamp(linear, 0.f, 1.f);
    return v * v * v;
}

float dbToGain(float db) { return db == 0.f ? 1.f : std::pow(10.f, std::clamp(db, -30.f, 15.f) / 20.f); }

struct Command {
    enum class Type {
        Open, Preload, ClearPreload, Play, Pause, Toggle, Stop, Seek, SetDevice, SetSpeed, OpenPreview, StopPreview,
        SetExclusive, SetSpeech
    } type;
    StreamSource source;
    int64_t ms = 0;
    bool autoplay = true;   // OpenPreview: hold the current track (false: it keeps running muted)
    std::wstring device;   // SetDevice
    float speed = 1;       // SetSpeed
};

// A contiguous block of frames written to the device.
struct Run {
    uint64_t start = 0;        // device frame index (since the client was last started)
    uint32_t frames = 0;
    uint64_t tag = 0;
    int64_t pos = -1;          // track frame of the first frame; -1 = silence
    uint32_t rate = 0;
    uint32_t serial = 0;       // position epoch (bumped by seek/open/stop)
    uint64_t finishedTag = 0;  // != 0: first run after a natural transition from this tag
    float speed = 1;           // track frames per device frame (playback speed)
};

enum class Phase { None, Active, Ended, Failed };
enum class Rebuffer { None, Open, Seek, Stall };
enum class PreviewPhase { None, Loading, Playing, Stopping };

// A preview track with its envelope (0..1 towards `target`), its slewed volume and its own equalizer state.
struct Voice {
    std::unique_ptr<Track> track;
    float env = 0.f, target = 0.f;
    float vol = -1.f;   // < 0: not mixed yet (starts at the volume)
    Equalizer eq;
    uint32_t eqApplied = 0, eqRate = 0, eqChannels = 0;
    bool eqSynced = false;
    ParametricEq peq;                 // the device's headphone correction (its own filter state)
    uint32_t peqApplied = 0, peqRate = 0, peqChannels = 0;
    std::wstring peqDevice;
    bool peqSynced = false;
};

// AutoMix analysis of one transition, on its own thread (below normal priority): waits until both songs are downloaded
// (so its reads never block on, or redirect, the playing track's download), decodes the outgoing song's last
// automix::kTailSeconds and the incoming one's first kHeadSeconds and finds their beat grids. The engine thread polls
// `done`; a dropped job is cancelled and destroyed once done (its thread joined then, never waited for).
struct MixJob {
    MixJob(const Track& outTrack, const Track& inTrack, void* wakeEvent)
        : outTag(outTrack.tag()), inTag(inTrack.tag()), outBuf(outTrack.buffer()), inBuf(inTrack.buffer()),
          outMime(outTrack.source().mimeType), inMime(inTrack.source().mimeType), wake(wakeEvent) {
        thread = std::thread([this] { run(); });
    }
    ~MixJob() {
        cancel.store(true);
        if (thread.joinable()) thread.join();
    }
    MixJob(const MixJob&) = delete;
    MixJob& operator=(const MixJob&) = delete;

    const uint64_t outTag, inTag;
    const std::shared_ptr<ProgressiveBuffer> outBuf, inBuf;
    const std::string outMime, inMime;
    void* wake;
    std::atomic<bool> cancel{false}, done{false};
    // Valid once done (written by the job thread before `done`).
    automix::Grid out, in;
    double outDuration = 0, inDuration = 0;
    std::string error;
    double seconds = 0;   // how long the analysis took (log)
    std::thread thread;

private:
    bool downloaded(const std::shared_ptr<ProgressiveBuffer>& b) {
        while (!cancel.load()) {
            if (!b || b->failed()) return false;
            if (b->length() > 0 && b->fraction() >= 0.9999f) return true;
            plat::sleepMs(50);
        }
        return false;
    }
    void run() {
        plat::setThreadName("st-automix");
        plat::lowerThreadPriority();
#ifdef _WIN32
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
#endif
        if (!downloaded(inBuf) || !downloaded(outBuf)) {
            error = cancel.load() ? "cancelled" : "download failed";
        } else {
            const uint64_t t0 = plat::tickMs();
            const automix::Decoded b = automix::decodeMono(inBuf, inMime, 0, automix::kHeadSeconds, &cancel);
            const automix::Decoded a =
                b.error.empty() ? automix::decodeMono(outBuf, outMime, -automix::kTailSeconds, automix::kTailSeconds, &cancel)
                                : automix::Decoded{};
            if (!b.error.empty()) error = "incoming song: " + b.error;
            else if (!a.error.empty()) error = "outgoing song: " + a.error;
            else {
                in = automix::analyze(b.mono.data(), b.mono.size(), b.from, automix::Span::First);
                out = automix::analyze(a.mono.data(), a.mono.size(), a.from, automix::Span::Last);
                inDuration = b.duration;
                outDuration = a.duration;
            }
            seconds = static_cast<double>(plat::tickMs() - t0) / 1000.0;
        }
#ifdef _WIN32
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
#endif
        done.store(true, std::memory_order_release);
        plat::setEvent(wake);
    }
};

} // namespace

struct AudioEngine::Impl {
    explicit Impl(EngineEvents e) : events(std::move(e)) {
        wake = plat::createEvent(false);
        thread = std::thread([this] { threadMain(); });
    }
    ~Impl() {
        quit.store(true);
        plat::setEvent(wake);
        if (thread.joinable()) thread.join();
        plat::closeEvent(wake);
    }

    void post(Command c) {
        {
            std::lock_guard lock(cmdMutex);
            commands.push_back(std::move(c));
        }
        plat::setEvent(wake);
    }

    // ---- shared (any thread) -------------------------------------------------------------------
    EngineEvents events;
    void* wake = nullptr;   // auto-reset event (audio/Platform)
    std::mutex cmdMutex;
    std::deque<Command> commands;
    std::atomic<bool> quit{false};

    std::atomic<float> volume{1.f};
    std::atomic<bool> exclusiveSetting{false};   // the last setExclusive() (read by the thread at start)
    std::atomic<State> state{State::Idle};
    std::atomic<uint64_t> tag{0};
    std::atomic<int64_t> posMs{0};
    std::atomic<int64_t> durMs{0};
    mutable std::mutex clockMutex;     // clockState (AudioEngine::clock)
    AudioEngine::Clock clockState;
    std::atomic<int64_t> memBytes{0};
    mutable std::mutex infoMutex;
    OutputInfo outInfo;                // outputInfo()
    std::mutex eqMutex;
    EqSettings eqPending;                // guarded by eqMutex; eqVersion bumps on every change
    std::atomic<uint32_t> eqVersion{0};
    std::mutex peqMutex;
    std::map<std::wstring, PeqProfile> peqPending;   // guarded by peqMutex; peqVersion bumps on every change
    std::atomic<uint32_t> peqVersion{0};
    std::atomic<CrossfeedPreset> crossfeedSetting{CrossfeedPreset::Off};   // setCrossfeed (read every block)
    std::atomic<int64_t> trimmedUs{0};   // silence trimming's saved time (silenceTrimmedMs)
    mutable std::mutex bufferMutex;
    std::shared_ptr<ProgressiveBuffer> audibleBuffer;
    std::shared_ptr<LiveStream> audibleLive;
    Spectrum spectrum;
    std::thread thread;

    // ---- engine thread only --------------------------------------------------------------------
    std::unique_ptr<Output> out;
    std::unique_ptr<Track> cur, next;
    std::vector<std::unique_ptr<Track>> retired;
    Phase phase = Phase::None;
    bool wantPlay = false;
    Rebuffer rebuffer = Rebuffer::None;
    uint64_t rebufferSince = 0;
    bool endPending = false;          // natural end reached in the writer; fire when audible
    uint64_t pendingFinishedTag = 0;  // natural transition waiting for the next track's first run
    uint32_t serial = 0;
    float fade = 0.f, vol = 0.f;
    int64_t curEndFrame = -1;         // track frame after the last one read from cur (-1: none since open / seek)
    int64_t silentRun = 0;            // frames of cur read in a row that stayed under kSilence
    RatePolicy rates;                 // what tracks decode to: the device's mix rate (shared), their own (exclusive)

    Equalizer eq;
    uint32_t eqApplied = 0, eqRate = 0, eqChannels = 0;
    ParametricEq peq;                 // headphone correction of the open device (setDeviceEq)
    uint32_t peqApplied = 0, peqRate = 0, peqChannels = 0;
    std::wstring peqDevice;
    SilenceTrimmer trim;              // speech: silence trimming of cur (see readCur)
    VoiceBoost voice;                 // speech: voice boost of cur
    uint64_t speechTag = 0;           // setSpeech(): the track whose speech settings were changed, and to what
    SpeechDsp speechSet;
    Limiter limiter;
    Crossfeed crossfeed;              // headphone crossfeed of the whole device block (setCrossfeed)
    TimeStretch stretch;              // playback speed of cur (see readCur)
    float curSpeed = 1;               // cur's speed: its StreamSource::speed, then setSpeed()

    // Crossfade (see the header comment).
    std::unique_ptr<Track> fading;    // the outgoing track, mixed under cur
    bool xfading = false;             // a mix is running (fading, or the incoming track still rising after it ended)
    float fadingGain = 1.f;           // loudness gain of the outgoing track
    float xfadeIn = 1.f;              // current curve value of the incoming track
    int64_t xfadeTotal = 0, xfadeDone = 0;   // frames
    uint64_t xfadeInTag = 0;          // the incoming track (a track after it, when it ended early, plays at full level)
    std::vector<float> mixBuf;

    // AutoMix (see the header comment).
    std::unique_ptr<MixJob> mixJob;                     // analysis for cur -> next
    std::vector<std::unique_ptr<MixJob>> retiredJobs;   // dropped, destroyed once done
    enum class MixPlan { None, Waiting, Armed, Given };   // Given: no AutoMix for this next (fallback / used)
    MixPlan mixPlan = MixPlan::None;
    automix::Plan plan;
    automix::Grid planIn;             // the incoming song's grid (beat anchors)
    int64_t mixOutFrame = -1, mixInFrame = -1;   // cur's frame the mix starts at / next's frame it starts from
    bool nextSeeked = false;          // next was moved to its mix-in point
    bool automixing = false;          // the running mix (xfading) is an AutoMix
    automix::Mixer mixer;             // its gains and tempo (runs on through the tempo ramp after the overlap)
    automix::Crossover curPath, fadingPath;   // cur's / fading's crossover (engaged: their audio runs through it)
    std::atomic<bool> mixAudible{false};      // AudioEngine::automixing()
    std::vector<float> mixOut;
    // The natural end (endPending) of a track that never had a run (it decoded to nothing): the transition into it is
    // fired with its end, onEnded(endFinishedTag, endTag) before onEnded(endTag, 0).
    uint64_t endFinishedTag = 0, endTag = 0;

    // Preview voice (see the header comment).
    Voice pv, pvOut;                  // the preview, and a replaced one still fading out
    PreviewPhase pvPhase = PreviewPhase::None;
    uint64_t pvTag = 0;
    bool pvHoldMain = true;
    float duck = 1.f, duckTarget = 1.f;   // the current track's gain under a preview
    bool mainHeld = false;            // the current track is not read while the preview plays
    std::vector<float> pvBuf, pvMix;
    std::atomic<int64_t> pvPosMs{0};

    std::vector<float> tail;  // faded-out audio of the previous state (see header comment)
    size_t tailDone = 0;
    uint64_t tailTag = 0;
    int64_t tailPos = 0;
    float tailSpeed = 1;
    uint32_t tailSerial = 0;

    uint64_t written = 0;      // frames written since the client was started
    uint64_t lastRealEnd = 0;  // `written` index just after the last non-silent frame
    std::deque<Run> runs;

    bool deviceLost = false;
    bool deviceErrorReported = false;
    uint64_t deviceRetryAt = 0;

    State published = State::Idle;
    uint64_t publishedTag = 0;

    // ---------------------------------------------------------------------------------------------
    void threadMain() {
        plat::setThreadName("st-audio-engine");
#ifdef _WIN32
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(mf)) ST_LOG_ERROR("audio", "MFStartup failed (hr=0x{:08X})", static_cast<uint32_t>(mf));
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &taskIndex);
#endif
        out = std::make_unique<Output>(wake);
        out->setExclusive(exclusiveSetting.load());
        vol = perceptualGain(volume.load());
        // Shared mode: tracks decode to the device's mix rate (Decoder: the Source Reader's / built-in resampler), so
        // songs of different rates never need a device reopen between them: gapless handoffs and crossfades always
        // line up. Exclusive mode: their own rate (refreshRates).
        refreshRates();
        // Warm-up: the first IAudioClient initialisation in a process can take ~0.5-1 s (audio
        // engine / APO loading). Do it now, while nothing plays, in the format tracks will have. The client stays
        // initialised but stopped (no CPU); another format simply reopens it, which is fast once warm. Failures are
        // ignored here. Never in exclusive mode: that would take the device from other apps before anything plays.
        if (!out->exclusiveWanted()) {
            const uint32_t warm = rates.fixed ? rates.fixed : 44100;
            if (FAILED(out->open(warm, 2))) out->close();
        }
        publishOutput();

        while (!quit.load()) {
            void* handles[2] = {wake, out->event()};
            const int r = plat::waitAny(handles, 2, waitTimeout());
            if (r == 1) out->signalled();   // exclusive mode: the device wants its next buffer
            if (quit.load()) break;
            step();
        }

        // Shutdown: stop output, cancel every track, join their threads, then tear down MF.
        out->close();
        retire(cur);
        retire(next);
        retire(fading);
        retire(pv.track);
        retire(pvOut.track);
        dropMixJob();
        retiredJobs.clear();   // ~MixJob joins (quick: cancelled, and its reads fail on the cancelled buffers)
        retired.clear();  // ~Track joins (quick: everything is cancelled)
        out.reset();
        {
            std::lock_guard lock(bufferMutex);
            audibleBuffer.reset();
            audibleLive.reset();
        }
#ifdef _WIN32
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (SUCCEEDED(mf)) MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
#endif
    }

    uint32_t waitTimeout() const {
        uint32_t t = plat::kInfinite;
        if (out->running()) t = 100;  // safety net; the WASAPI event normally fires every ~10 ms
        if (phase == Phase::Active && rebuffer != Rebuffer::None) t = std::min<uint32_t>(t, 40);
        if (!retired.empty()) t = std::min<uint32_t>(t, 15);
        if (!retiredJobs.empty()) t = std::min<uint32_t>(t, 50);
        if (deviceLost) t = std::min<uint32_t>(t, 500);
        if (pvPhase == PreviewPhase::Loading) t = std::min<uint32_t>(t, 40);
        return t;
    }

    void step() {
        processCommands();
        handleDeviceChange();
        checkTracks();
        checkPreview();
        planAutoMix();
        if (out->running()) renderAvailable();
        maybeStartOrStop();
        reap();
        std::erase_if(retiredJobs, [](const std::unique_ptr<MixJob>& j) { return j->done.load(std::memory_order_acquire); });
        if (cur && cur->tag() == tag.load()) {
            durMs.store(cur->durationMs());
            if (cur->live() && events.onTitle) {
                if (auto title = cur->takeLiveTitle(posMs.load())) events.onTitle(*title, cur->tag());
            }
        }
        publishState();
    }

    // ---- commands ------------------------------------------------------------------------------
    void processCommands() {
        std::deque<Command> batch;
        {
            std::lock_guard lock(cmdMutex);
            batch.swap(commands);
        }
        for (auto& c : batch) {
            switch (c.type) {
            case Command::Type::Open: cmdOpen(c.source, c.ms, c.autoplay); break;
            case Command::Type::Preload: {
                retire(next);
                resetAutoMix();
                RatePolicy r = rates;
                // Exclusive mode: a track crossfading in is resampled to the rate that plays, so the two can mix.
                if (!r.fixed && c.source.crossfadeMs > 0 && cur && !cur->live() && cur->formatReady()) r = {cur->sampleRate()};
                next = makeTrack(c.source, 0, std::move(r));
                startAutoMixJob();
                break;
            }
            case Command::Type::ClearPreload:
                retire(next);
                resetAutoMix();
                break;
            case Command::Type::Play: cmdPlay(); break;
            case Command::Type::Pause: cmdPause(); break;
            case Command::Type::Toggle:
                if (phase == Phase::Active && wantPlay) cmdPause();
                else cmdPlay();
                break;
            case Command::Type::Stop: cmdStop(); break;
            case Command::Type::Seek: cmdSeek(c.ms); break;
            case Command::Type::SetDevice: cmdSetDevice(c.device); break;
            case Command::Type::SetSpeed:
                curSpeed = std::clamp(c.speed, 0.5f, 3.f);
                // A beat-matched mix can't follow: the outgoing song fades out within 0.3 s, the tempo glides back.
                if (automixing && curSpeed != 1.f) mixer.release(0.3);
                break;
            case Command::Type::OpenPreview: cmdOpenPreview(c.source, c.ms, c.autoplay); break;
            case Command::Type::StopPreview: cmdStopPreview(); break;
            case Command::Type::SetExclusive: cmdSetExclusive(c.autoplay); break;
            case Command::Type::SetSpeech:
                speechTag = c.source.tag;
                speechSet = c.source.speech;
                break;
            }
        }
    }

    std::unique_ptr<Track> makeTrack(const StreamSource& s, int64_t startMs, std::optional<RatePolicy> policy = {}) {
        // Exclusive mode found no rate the device takes (held by another app?): ask again while nothing plays.
        if (!policy && out->exclusiveWanted() && rates.fixed && !out->isOpen()) refreshRates();
        return std::make_unique<Track>(s, startMs, &memBytes, wake, policy ? *policy : rates);
    }

    // The rates tracks decode to: the shared-mode mix rate, or in exclusive mode the ones the device takes (their own
    // rate when it is one of them). Exclusive mode without any (refused) decodes like shared mode.
    void refreshRates() {
        rates = {};
        if (out->exclusiveWanted()) rates.accepted = out->exclusiveRates();
        if (rates.accepted.empty()) rates.fixed = out->mixRate();
    }

    void publishOutput() {
        OutputInfo i;
        i.exclusiveWanted = out->exclusiveWanted();
        i.open = out->isOpen();
        const Output::Info& o = out->info();
        i.exclusive = i.open && o.exclusive;
        i.fallback = static_cast<OutputInfo::Fallback>(o.fallback);
        if (!i.exclusiveWanted) i.fallback = OutputInfo::Fallback::None;
        i.sampleRate = out->sampleRate();
        i.channels = out->channels();
        i.bits = i.open ? o.bits : 0;
        i.validBits = i.open ? o.validBits : 0;
        i.floatFormat = i.open && o.floatFormat;
        i.deviceId = out->deviceId();
        i.deviceName = out->deviceName();
        i.headphones = out->deviceHeadphones();
        std::lock_guard lock(infoMutex);
        outInfo = i;
    }

    void cmdSetExclusive(bool on) {
        if (on == out->exclusiveWanted()) return;
        ST_LOG_INFO("audio", "exclusive mode {}", on ? "on" : "off");
        out->setExclusive(on);
        if (out->isOpen()) {   // reopened by maybeStartOrStop() in the new mode
            finalizeOutput();
            tail.clear();
            out->close();
            fade = 0.f;
        }
        deviceLost = false;
        deviceErrorReported = false;
        refreshRates();
        publishOutput();
    }

    void cmdOpen(const StreamSource& s, int64_t startMs, bool autoplay) {
        captureTail();
        endCrossfade();
        ++serial;
        std::unique_ptr<Track> track;
        // Promote the preloaded track if the caller opens the same item (e.g. "next" pressed early).
        if (next && s.tag != 0 && next->tag() == s.tag && next->source().url == s.url &&
            next->source().localPath == s.localPath && !next->failed()) {
            track = std::move(next);
            if (startMs > 0 || nextSeeked) track->seek(startMs);   // (AutoMix may have moved it to its mix-in point)
        } else {
            track = makeTrack(s, startMs);
        }
        resetAutoMix();
        retire(cur);
        cur = std::move(track);
        engageCurPath();
        phase = Phase::Active;
        wantPlay = autoplay;
        if (cur->live() && !autoplay) cur->setLivePaused(true);
        endPending = false;
        clearTransitions();
        curEndFrame = -1;
        silentRun = 0;
        stretch.clear();
        curSpeed = cur->live() ? 1.f : std::clamp(cur->source().speed, 0.5f, 3.f);
        clearSpeech();
        beginRebuffer(Rebuffer::Open);
        publishTrack(s.tag, std::max<int64_t>(0, startMs), cur->durationMs(), cur.get());
        startAutoMixJob();   // a preloaded track that stays next
    }

    void cmdPlay() {
        if (phase == Phase::Ended && cur) {  // replay from the start
            cmdSeek(0);
            wantPlay = true;
            return;
        }
        if (phase == Phase::Active && !wantPlay) {
            wantPlay = true;
            fade = 0.f;  // fade in
            // Live: what was kept while paused may be stale (dropped audio, closed connection): rebuffer live.
            if (cur && cur->live() && cur->setLivePaused(false)) beginRebuffer(Rebuffer::Open);
        }
    }

    void cmdPause() {
        if (phase != Phase::Active || !wantPlay) return;
        captureTail();
        endCrossfade();
        wantPlay = false;
        if (cur && cur->live()) cur->setLivePaused(true);
    }

    void cmdStop() {
        captureTail();
        endCrossfade();
        stretch.clear();
        clearSpeech();
        ++serial;
        retire(cur);
        retire(next);
        resetAutoMix();
        curPath.reset();
        phase = Phase::None;
        wantPlay = false;
        endPending = false;
        clearTransitions();
        rebuffer = Rebuffer::None;
        publishTrack(0, 0, 0, nullptr);
    }

    void cmdSeek(int64_t ms) {
        if (!cur || (phase != Phase::Active && phase != Phase::Ended) || cur->live()) return;
        const int64_t dur = cur->durationMs();
        ms = std::max<int64_t>(0, dur > 0 ? std::min(ms, dur) : ms);
        captureTail();
        endCrossfade();
        ++serial;
        cur->seek(ms);
        curEndFrame = -1;
        silentRun = 0;
        stretch.clear();
        clearSpeech();
        if (mixPlan == MixPlan::Armed) mixPlan = MixPlan::Waiting;   // planned again from the new position
        phase = Phase::Active;
        endPending = false;
        endFinishedTag = 0;
        beginRebuffer(Rebuffer::Seek);
        posMs.store(ms);
        setClock(tag.load(), static_cast<double>(ms), 0);
    }

    // The heard position for clock(): `pos` (ms) left our buffer now and advances at `rate` (0 = stands still).
    void setClock(uint64_t t, double pos, double rate) {
        double latencyMs = 0;
        if (rate > 0 && out && out->sampleRate() > 0)
            latencyMs = static_cast<double>(out->latencyFrames() + limiter.latencyFrames()) * 1000.0 / out->sampleRate();
        std::lock_guard lock(clockMutex);
        clockState.tag = t;
        clockState.posMs = std::max(0.0, pos - latencyMs * rate);
        clockState.atMs = AudioEngine::qpcNowMs();
        clockState.rate = rate;
    }

    void cmdSetDevice(const std::wstring& id) {
        if (id == out->preferredDevice()) return;
        out->setPreferredDevice(id);
        deviceLost = false;
        deviceErrorReported = false;
        if (!out->isOpen()) return;   // opened on the new device when something plays
        ST_LOG_INFO("audio", "output device changed: reopening");
        finalizeOutput();
        tail.clear();
        out->close();
        fade = 0.f;
        refreshRates();   // tracks opened from now on decode to the new device's rate(s)
        publishOutput();
    }

    void publishTrack(uint64_t t, int64_t pos, int64_t dur, const Track* track) {
        tag.store(t);
        posMs.store(pos);
        durMs.store(dur);
        setClock(t, static_cast<double>(pos), 0);
        std::lock_guard lock(bufferMutex);
        audibleBuffer = track ? track->buffer() : nullptr;
        audibleLive = track ? track->liveStream() : nullptr;
    }

    void clearTransitions() {
        pendingFinishedTag = 0;
        endFinishedTag = 0;
        for (auto& r : runs) r.finishedTag = 0;
    }

    void beginRebuffer(Rebuffer kind) {
        rebuffer = kind;
        rebufferSince = plat::tickMs();
        fade = 0.f;
        if (cur) cur->requestWake();
    }

    void retire(std::unique_ptr<Track>& t) {
        if (!t) return;
        t->cancel();
        retired.push_back(std::move(t));
    }

    void reap() {
        std::erase_if(retired, [](const std::unique_ptr<Track>& t) { return t->finished(); });
    }

    // ---- tracks --------------------------------------------------------------------------------
    bool formatMatches(const Track& t) const {
        return out->isOpen() && out->sampleRate() == t.sampleRate() && out->channels() == t.channels();
    }

    // The user wants sound and the current track has data ready.
    bool wantOutput() const {
        return phase == Phase::Active && wantPlay && rebuffer == Rebuffer::None && cur && cur->formatReady();
    }
    bool feedingNow() const { return wantOutput() && formatMatches(*cur) && !mainHeld; }

    void checkTracks() {
        if (next && next->failed()) {
            ST_LOG_WARN("audio", "preload {} failed: {}", next->tag(), next->errorMessage());
            retire(next);
        }
        if (phase != Phase::Active || !cur) return;
        if (cur->failed() && cur->available() == 0) {
            const ErrorKind kind = cur->errorKind();
            const std::string message = cur->errorMessage();
            const uint64_t t = cur->tag();
            endCrossfade();
            retire(cur);  // frees its memory; the tag stays published
            phase = Phase::Failed;
            rebuffer = Rebuffer::None;
            publishState();
            if (events.onError) events.onError(kind, message, t);
            return;
        }
        if (rebuffer != Rebuffer::None && cur->formatReady()) {
            const double seconds = rebuffer == Rebuffer::Stall ? kRebufferSeconds : kPrebufferSeconds;
            const size_t need = std::min(static_cast<size_t>(cur->sampleRate() * seconds), cur->capacity() * 9 / 10);
            bool ready = cur->available() >= need || cur->decoderEnded() || cur->failed();
            if (ready && cur->live() && !cur->failed()) {
                // A live stream arrives in real time: start only with a margin, or it stalls again right away.
                const int64_t margin = rebuffer == Rebuffer::Stall ? kLiveRebufferMs : kLivePrebufferMs;
                ready = cur->bufferedAheadMs() >= margin || plat::tickMs() - rebufferSince >= kLiveMaxWaitMs;
            }
            if (ready) {
                if (out->isOpen() && !formatMatches(*cur)) {
                    // New sample rate / channel count: let the previous audio finish, then reopen.
                    if (out->running()) {
                        if (!tail.empty()) return;
                        uint32_t pad = 0;
                        if (const HRESULT hr = out->padding(pad); FAILED(hr)) {
                            deviceFailure(hr);
                            return;
                        }
                        if (written - pad < lastRealEnd) return;
                    }
                    finalizeOutput();
                    out->close();
                }
                rebuffer = Rebuffer::None;
            } else {
                cur->requestWake();
            }
        }
    }

    // Current track reached its end while feeding: continue with the preloaded one if possible.
    // A mix still running (the incoming track was shorter than the fade) goes on: the outgoing track keeps fading under
    // the next track (at full level, xfadeInTag) or alone once nothing follows (render()).
    bool advance() {
        const uint64_t finished = cur->tag();
        curEndFrame = -1;
        silentRun = 0;
        if (next && next->failed()) retire(next);
        // The incoming song of an AutoMix ended inside its own overlap (a plan from a wrong duration): the outgoing one
        // fades out within 50 ms (mixAutoMix). Otherwise a tempo ramp of the song that ended ends with it.
        if (automixing) mixer.release(0.05);
        else mixer.stop();
        curPath.reset();
        if (mixPlan != MixPlan::None) resetAutoMix();   // a plan for the track that just ended (next back to its start)
        if (!next) {
            phase = Phase::Ended;
            endPending = true;
            // A transition into this track that was never heard (it had no audio): fired with the end.
            endFinishedTag = pendingFinishedTag != finished ? pendingFinishedTag : 0;
            endTag = finished;
            pendingFinishedTag = 0;
            return false;
        }
        retire(cur);
        cur = std::move(next);
        engageCurPath();
        stretch.clear();   // the finished track's input has all been played (readCur flushed it)
        clearSpeech();
        curSpeed = std::clamp(cur->source().speed, 0.5f, 3.f);
        pendingFinishedTag = finished;
        if (cur->formatReady() && formatMatches(*cur)) return true;  // gapless, same format
        beginRebuffer(Rebuffer::Seek);  // not decoded yet, or needs a device reopen
        return false;
    }

    // ---- device --------------------------------------------------------------------------------
    bool openDevice(uint32_t rate, uint32_t channels) {
        const uint64_t now = plat::tickMs();
        if (deviceLost && now < deviceRetryAt) return false;
        const HRESULT hr = out->open(rate, channels);
        publishOutput();
        if (FAILED(hr)) {
            deviceLost = true;
            deviceRetryAt = now + 1000;
            if (!deviceErrorReported) {
                deviceErrorReported = true;
                const std::string msg = std::format("cannot open audio device (hr=0x{:08X})", static_cast<uint32_t>(hr));
                ST_LOG_WARN("audio", "{}", msg);
                if (events.onError) events.onError(ErrorKind::Device, msg, tag.load());
            }
            return false;
        }
        deviceLost = false;
        deviceErrorReported = false;
        spectrum.setSampleRate(rate);
        return true;
    }

    void deviceFailure(HRESULT hr) {
        ST_LOG_WARN("audio", "audio device failure (hr=0x{:08X}), reopening", static_cast<uint32_t>(hr));
        finalizeOutput();
        tail.clear();
        out->close();
        fade = 0.f;
        deviceLost = true;
        deviceRetryAt = plat::tickMs();  // retry right away (the default device may have changed)
        publishOutput();
    }

    void handleDeviceChange() {
        if (!out->takeDeviceChanged()) return;
        if (!out->isOpen()) {   // nothing open (exclusive mode while paused): the next open uses the new device
            refreshRates();
            return;
        }
        ST_LOG_INFO("audio", "audio device changed: reopening");
        finalizeOutput();
        tail.clear();
        out->close();  // reopened lazily by maybeStartOrStop() on the new default device
        fade = 0.f;
        deviceLost = false;
        refreshRates();
        publishOutput();
    }

    // Treats everything written as heard (fires pending transitions) and forgets the runs.
    void finalizeOutput() {
        updateAudible(written);
        runs.clear();
        written = lastRealEnd = 0;
    }

    void maybeStartOrStop() {
        const bool preview = previewAudible();
        if (wantOutput()) {
            if (!out->isOpen() && !openDevice(cur->sampleRate(), cur->channels())) return;
            if (!formatMatches(*cur) && !preview) return;  // checkTracks() drains and reopens
            if (!out->running()) startOutput();
        } else if (preview) {   // only the preview sounds (nothing else played, or the current track is paused)
            if (out->isOpen() && !out->running()) startOutput();   // checkPreview() opened the device
        } else if (out->running() && tail.empty()) {
            uint32_t pad = 0;
            if (const HRESULT hr = out->padding(pad); FAILED(hr)) {
                deviceFailure(hr);
                return;
            }
            if (written - pad >= lastRealEnd) {  // everything real has been heard: stop (0% CPU)
                finalizeOutput();
                if (const HRESULT hr = out->stop(); FAILED(hr)) {
                    deviceFailure(hr);
                } else if (out->exclusiveWanted() && !(phase == Phase::Active && wantPlay)) {
                    // Exclusive mode doesn't hold a device it has nothing to play on: other apps can play while we're
                    // paused or stopped (and a refused exclusive open is tried again when we start). A seek, a stall
                    // or the next track loading keeps it.
                    out->close();
                    publishOutput();
                }
            }
        }
    }

    void startOutput() {
        runs.clear();
        written = lastRealEnd = 0;
        limiter.configure(out->sampleRate(), out->channels());
        limiter.reset();   // what it still delays belongs to the previous run
        // The crossfeed's filter memory too; the output starts from silence (a fade-in), so a preset changed meanwhile
        // takes effect at once instead of ramping.
        crossfeed.configure(out->sampleRate(), out->channels());
        crossfeed.setPreset(crossfeedSetting.load(std::memory_order_relaxed));
        crossfeed.reset();
        uint32_t pad = 0;
        HRESULT hr = out->padding(pad);
        const uint32_t n = out->writable(pad);
        float* data = nullptr;
        if (SUCCEEDED(hr) && n > 0) {
            hr = out->getBuffer(n, data);
            if (SUCCEEDED(hr)) {
                render(data, n);  // prefill (starts with a fade-in)
                hr = out->releaseBuffer(n);
            }
        }
        if (SUCCEEDED(hr)) hr = out->start();
        if (FAILED(hr)) deviceFailure(hr);
    }

    void renderAvailable() {
        uint32_t pad = 0;
        HRESULT hr = out->padding(pad);
        if (FAILED(hr)) return deviceFailure(hr);
        updateAudible(written - pad);
        const uint32_t n = out->writable(pad);
        if (n == 0) return;
        float* data = nullptr;
        hr = out->getBuffer(n, data);
        if (FAILED(hr)) return deviceFailure(hr);
        render(data, n);
        hr = out->releaseBuffer(n);
        if (FAILED(hr)) deviceFailure(hr);
    }

    // ---- rendering -----------------------------------------------------------------------------
    // Moves ~10 ms of the current audio into `tail` with a fade-out, so the caller can change
    // state immediately without an audible click.
    void captureTail() {
        if (!out->running() || !tail.empty() || fade <= 0.f) return;
        if (!feedingNow()) return captureFadingTail();
        const uint32_t ch = out->channels();
        const size_t n = static_cast<size_t>(out->sampleRate() * kFadeSeconds);
        tail.resize(n * ch);
        int64_t pos = 0;
        const float speed = static_cast<float>(stretching() ? tempoNow() : 1.0);
        const size_t got = readCur(tail.data(), n, pos, ch, out->sampleRate());
        tail.resize(got * ch);
        if (got == 0) return;
        tailSpeed = speed;
        // The outgoing track of a running mix fades out with it; ducked under a preview: it fades out from there.
        const float gain = mixCur(tail.data(), got, ch, out->sampleRate()) * duckGain();
        syncEq();
        processSpeech(tail.data(), got, ch, out->sampleRate());
        eq.process(tail.data(), got);
        peq.process(tail.data(), got);
        for (size_t i = 0; i < got; ++i) {
            const float g = fade * gain * (1.f - static_cast<float>(i + 1) / static_cast<float>(got));
            for (uint32_t c = 0; c < ch; ++c) tail[i * ch + c] *= g;
        }
        tailDone = 0;
        tailTag = cur->tag();
        tailPos = pos;
        tailSerial = serial;
        fade = 0.f;
    }

    // The outgoing track of a mix still fading alone (the incoming one ended, nothing followed): its ~10 ms tail too.
    void captureFadingTail() {
        if (!xfading || !fading || !out->isOpen()) return;
        const uint32_t ch = out->channels(), rate = out->sampleRate();
        const size_t n = static_cast<size_t>(rate * kFadeSeconds);
        tail.assign(n * ch, 0.f);
        mixFading(tail.data(), n, ch, rate);
        syncEq();
        eq.process(tail.data(), n);
        for (size_t i = 0; i < n; ++i) {
            const float g = fade * duckGain() * (1.f - static_cast<float>(i + 1) / static_cast<float>(n));
            for (uint32_t c = 0; c < ch; ++c) tail[i * ch + c] *= g;
        }
        tailDone = 0;
        tailTag = 0;
        tailPos = -1;   // heard as silence: no track position
        tailSerial = serial;
        tailSpeed = 1.f;
        fade = 0.f;
    }

    void addRun(uint64_t start, size_t frames, uint64_t runTag, int64_t pos, uint32_t rate, uint32_t runSerial,
                uint64_t finishedTag, float speed = 1.f) {
        if (pos < 0 && !runs.empty()) {  // merge consecutive silence
            Run& last = runs.back();
            if (last.pos < 0 && last.start + last.frames == start && last.serial == runSerial) {
                last.frames += static_cast<uint32_t>(frames);
                return;
            }
        }
        runs.push_back({start, static_cast<uint32_t>(frames), runTag, pos, rate, runSerial, finishedTag, speed});
    }

    void applyGain(float* p, size_t frames, uint32_t ch, uint32_t rate, float volTarget, bool withFade, float gain) {
        const float volStep = 1.f / (kVolumeRampSeconds * static_cast<float>(rate));
        const float fadeStep = 1.f / (kFadeSeconds * static_cast<float>(rate));
        size_t f = 0;
        for (; f < frames && (vol != volTarget || (withFade && fade < 1.f)); ++f) {
            if (vol < volTarget) vol = std::min(volTarget, vol + volStep);
            else if (vol > volTarget) vol = std::max(volTarget, vol - volStep);
            float g = vol * gain;
            if (withFade) {
                fade = std::min(1.f, fade + fadeStep);
                g *= fade;
            }
            for (uint32_t c = 0; c < ch; ++c) p[f * ch + c] *= g;
        }
        const float g = vol * gain;  // steady state; peaks are the limiter's job (end of render())
        if (g != 1.f)
            for (size_t i = f * ch; i < frames * ch; ++i) p[i] *= g;
    }

    float gainOf(const Track& t) const { return dbToGain(t.gainDb()); }

    // cur's tempo: its speed, times AutoMix's tempo factor while cur is the incoming song of one (overlap and ramp).
    double tempoNow() const {
        const double mix = mixer.running() && cur && cur->tag() == xfadeInTag ? mixer.tempo() : 1.0;
        return static_cast<double>(curSpeed) * mix;
    }

    // cur plays through the time-stretcher: at another tempo than 1, or while it still holds audio after a change back.
    bool stretching() const { return cur && !cur->live() && (tempoNow() != 1.0 || !stretch.empty()); }

    // The speech settings of a track: its StreamSource's, or what setSpeech() said for it since.
    SpeechDsp speechOf(const Track& t) const {
        if (t.live()) return {};
        return speechTag != 0 && t.tag() == speechTag ? speechSet : t.source().speech;
    }
    void clearSpeech() {
        trim.clear();
        voice.reset();
    }
    // The voice boost on cur's frames when its speech settings ask for it.
    void processSpeech(float* p, size_t frames, uint32_t ch, uint32_t rate) {
        if (!cur || !speechOf(*cur).voiceBoost) return;
        voice.configure(rate, ch);
        voice.process(p, frames);
    }

    // Reads cur's next frames: at its speed (readStretched), then with long pauses shortened when its speech settings
    // ask for it. The trimmer hands out blocks that are contiguous in the track (a cut ends a block), so positions stay
    // exact; switched off, it first hands out what it still holds.
    size_t readCur(float* dst, size_t n, int64_t& pos, uint32_t ch, uint32_t rate) {
        if (cur->live() || (!speechOf(*cur).trimSilence && trim.empty())) return readStretched(dst, n, pos, ch, rate);
        trim.configure(rate, ch);
        const bool on = speechOf(*cur).trimSilence;
        const double step = stretching() ? tempoNow() : 1.0;   // track positions per frame read
        const size_t got = trim.process(
            dst, n, pos, step,
            [this, ch, rate, on](float* d, size_t k, int64_t& fp) -> size_t { return on ? readStretched(d, k, fp, ch, rate) : 0; },
            [this, on] { return !on || (cur->ended() && stretch.empty()); });
        if (const uint64_t dropped = trim.takeDropped(); dropped > 0 && rate > 0)
            trimmedUs.fetch_add(static_cast<int64_t>(dropped * 1'000'000 / rate), std::memory_order_relaxed);
        return got;
    }

    // Reads cur's next frames, at its tempo. Back at 1x the stretcher first hands out what it still holds, then reads go
    // straight to the track again (seamless: the stretcher only ever buffers the track's next frames).
    size_t readStretched(float* dst, size_t n, int64_t& pos, uint32_t ch, uint32_t rate) {
        Track* t = cur.get();
        if (!stretching()) return t->read(dst, n, pos, ch, rate);
        stretch.configure(rate, ch);
        if (const double tempo = tempoNow(); tempo != 1.0) {
            stretch.setTempo(tempo);
            return stretch.process(dst, n, pos,
                                   [t, ch, rate](float* d, size_t k, int64_t& fp) { return t->read(d, k, fp, ch, rate); },
                                   [t] { return t->decoderEnded(); });
        }
        size_t got = stretch.process(dst, n, pos, nullptr, [] { return true; });
        if (got < n && stretch.empty()) {
            int64_t p2 = 0;
            const size_t more = t->read(dst + got * ch, n - got, p2, ch, rate);
            if (got == 0) pos = p2;
            got += more;
        }
        return got;
    }

    // The headphone correction for the open device: picked up when the profiles, the device or the format change.
    void syncPeq() {
        const uint32_t v = peqVersion.load(std::memory_order_acquire);
        if (v == peqApplied && out->sampleRate() == peqRate && out->channels() == peqChannels && out->deviceId() == peqDevice) return;
        PeqProfile p;
        {
            std::lock_guard lock(peqMutex);
            if (auto it = peqPending.find(out->deviceId()); it != peqPending.end()) p = it->second;
        }
        if (out->deviceId() != peqDevice || v != peqApplied)
            ST_LOG_INFO("audio", "headphone correction: {} filters on this device", p.active() ? p.filters.size() : 0);
        peq.configure(p, out->sampleRate(), out->channels());
        peqApplied = v;
        peqRate = out->sampleRate();
        peqChannels = out->channels();
        peqDevice = out->deviceId();
    }

    // Picks up equalizer changes and output format changes (engine thread, before processing a block).
    void syncEq() {
        if (!out->isOpen()) return;
        syncPeq();
        const uint32_t v = eqVersion.load(std::memory_order_acquire);
        if (v == eqApplied && out->sampleRate() == eqRate && out->channels() == eqChannels) return;
        EqSettings s;
        {
            std::lock_guard lock(eqMutex);
            s = eqPending;
        }
        eq.configure(s, out->sampleRate(), out->channels());
        eqApplied = v;
        eqRate = out->sampleRate();
        eqChannels = out->channels();
    }

    // ---- AutoMix planning ---------------------------------------------------------------------------
    // The job for cur -> next: when next asks for AutoMix and both are seekable downloads / files.
    void startAutoMixJob() {
        if (mixJob || mixPlan != MixPlan::None) return;
        if (!cur || !next || cur->live() || next->live() || !cur->buffer() || !next->buffer()) return;
        if (next->source().transition != Transition::AutoMix || next->source().crossfadeMs <= 0) return;
        mixJob = std::make_unique<MixJob>(*cur, *next, wake);
        mixPlan = MixPlan::Waiting;
    }

    void dropMixJob() {
        if (!mixJob) return;
        mixJob->cancel.store(true);
        retiredJobs.push_back(std::move(mixJob));
    }

    // Forgets the planning for cur -> next (not a mix that is running): next goes back to its start if it was moved.
    void resetAutoMix() {
        dropMixJob();
        if (next && nextSeeked) next->seek(0);
        nextSeeked = false;
        mixPlan = MixPlan::None;
        mixOutFrame = mixInFrame = -1;
    }

    // No AutoMix for this next: the smart crossfade takes over (from its start, if it was moved).
    void giveUpAutoMix(const char* why) {
        if (mixPlan == MixPlan::Given) return;
        if (cur && next) ST_LOG_INFO("audio", "automix {} -> {}: {}; smart crossfade instead", cur->tag(), next->tag(), why);
        dropMixJob();
        if (next && nextSeeked) next->seek(0);
        nextSeeked = false;
        mixPlan = MixPlan::Given;
        mixOutFrame = mixInFrame = -1;
    }

    // Once the job is done and cur's position known: the plan, next moved to (just before) its mix-in point.
    void planAutoMix() {
        if (mixPlan != MixPlan::Waiting || !mixJob || !mixJob->done.load(std::memory_order_acquire)) return;
        if (!cur || !next || cur->tag() != mixJob->outTag || next->tag() != mixJob->inTag) return resetAutoMix();
        if (!cur->formatReady() || !formatMatches(*cur) || curEndFrame < 0) return;   // positions in output frames
        if (!mixJob->error.empty()) return giveUpAutoMix(mixJob->error.c_str());
        const uint32_t rate = cur->sampleRate();
        const double now = static_cast<double>(curEndFrame) / rate;
        const double outDur = cur->durationMs() > 0 ? static_cast<double>(cur->durationMs()) / 1000.0 : mixJob->outDuration;
        const double inDur = next->durationMs() > 0 ? static_cast<double>(next->durationMs()) / 1000.0 : mixJob->inDuration;
        const automix::Plan p = automix::plan(mixJob->out, outDur, now + 1.0, mixJob->in, inDur);
        ST_LOG_INFO("audio", "automix {} -> {}: analysed in {:.1f} s: {:.2f} BPM (beat {:.1f} ms rms) -> {:.2f} BPM ({:.1f} ms)",
                    cur->tag(), next->tag(), mixJob->seconds, mixJob->out.bpm, mixJob->out.gridErrorMs, mixJob->in.bpm,
                    mixJob->in.gridErrorMs);
        if (!p.ok) return giveUpAutoMix(p.reason.c_str());
        plan = p;
        planIn = mixJob->in;
        mixOutFrame = std::llround(p.outAt * rate);
        const int64_t inFrame = std::llround(p.inAt * rate);
        // The read position must land a little before the mix-in point (less the stretcher's lead): startAutoMix()
        // drops the frames up to it exactly.
        if (!nextSeeked || inFrame != mixInFrame) {
            next->seek(std::max<int64_t>(0, static_cast<int64_t>(std::floor(p.inAt * 1000.0)) - 40));
            nextSeeked = true;
        }
        mixInFrame = inFrame;
        mixPlan = MixPlan::Armed;
        ST_LOG_INFO("audio", "automix {} -> {}: out at {:.3f} s, in at {:.3f} s, {} bars ({:.1f} s), tempo x{:.4f}, ramp {:.1f} s",
                    cur->tag(), next->tag(), p.outAt, p.inAt, p.bars, p.length, p.speed, p.ramp);
    }

    // At cur's mix-out frame (render() stops reading there): next becomes cur, at the plan's tempo from its mix-in point.
    // False: it can't (the smart crossfade may still follow).
    bool startAutoMix(uint32_t rate) {
        const uint32_t ch = out->channels();
        if (curEndFrame > mixOutFrame + rate / 200) {
            giveUpAutoMix("the mix-out point went by");
            return false;
        }
        if (curSpeed != 1.f || !stretch.empty() || next->source().speed != 1.f) {
            giveUpAutoMix("not at 1x");
            return false;
        }
        stretch.configure(rate, ch);
        stretch.setTempo(plan.speed);
        const int64_t lead = plan.speed != 1.0 ? std::llround(stretch.meanLead()) : 0;
        // (A first beat right at the file's start has no frames before it: it comes that little late.)
        const int64_t target = std::max<int64_t>(0, mixInFrame - lead);
        int64_t at = 0;
        float none = 0;
        next->read(&none, 0, at, ch, rate);   // its read position
        if (at > target + rate / 500) {
            giveUpAutoMix("the incoming song is past its mix-in point");
            return false;
        }
        const size_t skip = static_cast<size_t>(target - at);
        if (next->available() < skip + rate / 4 && !next->decoderEnded()) {
            giveUpAutoMix("the incoming song isn't decoded ahead");
            return false;
        }
        if (skip > 0) next->skipSilence(std::numeric_limits<float>::infinity(), skip);   // drops exactly `skip` frames

        fadingPath = curPath;   // its crossover goes with it (engaged when it came in through AutoMix mode)
        fadingPath.configure(rate, ch);
        const bool outEngaged = fadingPath.engaged();
        fading = std::move(cur);
        fadingGain = gainOf(*fading);
        cur = std::move(next);
        curPath.reset();
        curPath.configure(rate, ch);
        curPath.engage();
        stretch.clear();
        stretch.setTempo(plan.speed);
        stretch.setAnchors(automix::beatFrames(planIn, plan, rate));
        mixer.start(plan, rate, ch, outEngaged);
        automixing = true;
        xfading = true;
        xfadeIn = 0.f;
        xfadeInTag = cur->tag();
        xfadeTotal = mixer.overlapFrames();
        xfadeDone = 0;
        pendingFinishedTag = fading->tag();
        curEndFrame = -1;
        silentRun = 0;
        dropMixJob();
        mixPlan = MixPlan::Given;
        nextSeeked = false;
        mixOutFrame = mixInFrame = -1;
        ST_LOG_INFO("audio", "automix {} -> {}: mixing {} bars at x{:.4f}{}", fading->tag(), cur->tag(), plan.bars, plan.speed,
                    outEngaged ? "" : " (outgoing enters its crossover)");
        return true;
    }

    // Starts a crossfade into the preloaded track once the current one is within its fade length of the end (AutoMix:
    // at its planned mix-out point).
    void maybeStartCrossfade(uint32_t rate) {
        if (xfading || !next || !cur || cur->live() || next->live() || next->failed()) return;
        if (curSpeed != 1.f || !stretch.empty() || next->source().speed != 1.f) return;
        const int ms = next->source().crossfadeMs;
        if (ms <= 0 || !next->formatReady() || !formatMatches(*next)) return;
        // A track that decoded to nothing can't be mixed in: the current one plays out and hands over gaplessly.
        if (next->decoderEnded() && next->available() == 0) return;
        const int64_t dur = cur->durationMs();
        if (dur <= 0 || curEndFrame < 0) return;
        const Transition kind = next->source().transition;
        if (kind == Transition::AutoMix && mixPlan == MixPlan::Armed) {
            if (curEndFrame < mixOutFrame) return;   // render() stops reading cur exactly there
            if (startAutoMix(rate)) return;
        }
        const int64_t remaining = dur * rate / 1000 - curEndFrame;
        int64_t length = int64_t(ms) * rate / 1000;
        // Smart: a silent ending (a fade-out that is over, a video's quiet outro) needn't be sat through: hand over now.
        const bool smart = kind != Transition::Crossfade;
        const bool silentEnd =
            smart && silentRun >= kSilentTailMs * rate / 1000 && remaining <= kSilentTailWindowMs * rate / 1000;
        if (silentEnd) length = std::min<int64_t>(remaining, rate / 2);
        else if (remaining > length || remaining < rate / 5) return;   // not yet, or too late to be worth it: gapless
        if (kind == Transition::AutoMix && mixPlan != MixPlan::Given) giveUpAutoMix("no plan in time");
        // The incoming track must be decoded ahead, or the mix would stall right away.
        if (next->available() < std::min<size_t>(next->capacity() / 2, rate / 4) && !next->decoderEnded()) return;
        fadingPath = curPath;
        fading = std::move(cur);
        fadingGain = gainOf(*fading);
        cur = std::move(next);
        engageCurPath();
        if (smart) cur->skipSilence(kSilence, static_cast<size_t>(kSkipLeadMs * rate / 1000));   // start at its first sound
        silentRun = 0;
        xfading = true;
        xfadeTotal = silentEnd ? length : remaining;
        xfadeDone = 0;
        xfadeIn = 0.f;
        xfadeInTag = cur->tag();
        pendingFinishedTag = fading->tag();
        curEndFrame = -1;
        ST_LOG_DEBUG("audio", "crossfade {} -> {} over {} ms{}", fading->tag(), cur->tag(), xfadeTotal * 1000 / rate,
                     silentEnd ? " (silent ending)" : "");
    }

    // cur starts afresh (open, seek, a handoff): in AutoMix mode it plays through its crossover's allpass from its first
    // frame, so an AutoMix out of it later needs no switch into it.
    void engageCurPath() {
        curPath.reset();
        if (cur && !cur->live() && cur->source().transition == Transition::AutoMix) curPath.engage();   // configured at use
    }

    // The fading track's next `frames` into mixBuf (through its crossover when it runs through one); how many it had.
    size_t readFading(size_t frames, uint32_t ch, uint32_t rate) {
        if (!fading) return 0;
        mixBuf.resize(frames * ch);
        int64_t unused = 0;
        const size_t have = fading->read(mixBuf.data(), frames, unused, ch, rate);
        if (have > 0 && fadingPath.engaged() && !automixing) {
            fadingPath.configure(rate, ch);
            fadingPath.pass(mixBuf.data(), have);
        }
        return have;
    }

    // Mixes the outgoing track under `p` (frames of cur) with equal-power curves, both loudness gains included. When the
    // outgoing track runs out (or stalls) early, the incoming one rises to full level in 50 ms. `solo`: `p` is silence
    // (nothing plays after the incoming track ended); only the outgoing track's part goes in.
    void mixCrossfade(float* p, size_t frames, uint32_t ch, uint32_t rate, bool solo) {
        const size_t have = readFading(frames, ch, rate);
        const bool incoming = !solo && cur && cur->tag() == xfadeInTag;
        const float gainIn = solo ? 0.f : gainOf(*cur);
        if (!solo) passCur(p, frames, ch, rate);
        const float ramp = 1.f / (0.05f * static_cast<float>(rate));
        constexpr double kHalfPi = std::numbers::pi / 2;
        const double total = static_cast<double>(std::max<int64_t>(1, xfadeTotal));
        for (size_t i = 0; i < frames; ++i) {
            float gOut = 0.f;
            if (i < have) {
                const double t = std::min(1.0, static_cast<double>(xfadeDone + static_cast<int64_t>(i)) / total);
                xfadeIn = static_cast<float>(std::sin(t * kHalfPi));
                gOut = static_cast<float>(std::cos(t * kHalfPi)) * fadingGain;
            } else {
                xfadeIn = std::min(1.f, xfadeIn + ramp);
            }
            const float gIn = incoming ? xfadeIn * gainIn : gainIn;
            float* s = p + i * ch;
            if (i < have) {
                const float* o = mixBuf.data() + i * ch;
                for (uint32_t c = 0; c < ch; ++c) s[c] = s[c] * gIn + o[c] * gOut;
            } else {
                for (uint32_t c = 0; c < ch; ++c) s[c] *= gIn;
            }
        }
        xfadeDone += static_cast<int64_t>(frames);
        if (fading && (have < frames || xfadeDone >= xfadeTotal)) retire(fading);
        if (!fading && (xfadeIn >= 1.f || !incoming)) xfading = false;
    }

    // The same for an AutoMix: automix::Mixer over the incoming song (through curPath) and the outgoing one (through
    // fadingPath). Once the incoming song has ended (it was shorter than its plan said), the outgoing one fades out within
    // 50 ms under whatever follows (at full level).
    void mixAutoMix(float* p, size_t frames, uint32_t ch, uint32_t rate, bool solo) {
        const size_t have = readFading(frames, ch, rate);
        if (have < frames) mixer.release(0.05);   // the outgoing song ran out or stalls: the incoming one comes up
        const bool incoming = !solo && cur && cur->tag() == xfadeInTag;
        if (incoming) {
            mixer.mix(p, frames, mixBuf.data(), have, gainOf(*cur), fadingGain, curPath, fadingPath);
        } else {
            mixOut.resize(frames * ch);
            mixer.mixOutOnly(mixOut.data(), frames, mixBuf.data(), have, fadingGain, fadingPath);
            if (!solo) passCur(p, frames, ch, rate);
            const float g = solo ? 0.f : gainOf(*cur);
            for (size_t i = 0; i < frames * ch; ++i) p[i] = p[i] * g + mixOut[i];
        }
        xfadeDone += static_cast<int64_t>(frames);
        if (fading && (have < frames || !mixer.overlapping())) retire(fading);
        if (!mixer.overlapping()) {
            xfading = false;
            automixing = false;
            fadingPath.reset();
            if (!incoming) mixer.stop();   // the tempo ramp belonged to the song that ended
        }
    }

    // cur's frames just read (`p`, `frames`) with the running mix or through its crossover. Returns the loudness gain
    // still to apply (1 when the mix applied it).
    float mixCur(float* p, size_t frames, uint32_t ch, uint32_t rate) {
        if (xfading) {
            if (automixing) mixAutoMix(p, frames, ch, rate, false);
            else mixCrossfade(p, frames, ch, rate, false);
            return 1.f;
        }
        if (mixer.running()) {   // an AutoMix's tempo ramp after the overlap
            mixer.advance(frames);
            if (!mixer.ramping()) mixer.stop();
        }
        passCur(p, frames, ch, rate);
        return gainOf(*cur);
    }

    // cur's frames through its crossover's allpass, when it runs through one.
    void passCur(float* p, size_t frames, uint32_t ch, uint32_t rate) {
        if (!curPath.engaged()) return;
        curPath.configure(rate, ch);
        curPath.pass(p, frames);
    }

    // The outgoing track of a mix whose incoming track ended with nothing after it: it fades on alone into `p` (silence).
    void mixFading(float* p, size_t frames, uint32_t ch, uint32_t rate) {
        if (automixing) mixAutoMix(p, frames, ch, rate, true);
        else mixCrossfade(p, frames, ch, rate, true);
    }

    // A fade boundary (pause, seek, open, stop, an error): the outgoing track goes (its last 10 ms are in the tail),
    // cur's tempo is its speed again.
    void endCrossfade() {
        retire(fading);
        xfading = false;
        xfadeIn = 1.f;
        automixing = false;
        mixer.stop();
        fadingPath.reset();
    }

    void render(float* dst, uint32_t n) {
        const uint32_t ch = out->channels(), rate = out->sampleRate();
        const float volTarget = perceptualGain(volume.load(std::memory_order_relaxed));
        uint32_t done = 0;
        syncEq();
        limiter.configure(rate, ch);
        crossfeed.configure(rate, ch);
        crossfeed.setPreset(crossfeedSetting.load(std::memory_order_relaxed));   // a change ramps over 20 ms

        if (!tail.empty()) {
            const size_t tailFrames = tail.size() / ch;
            const uint32_t k = static_cast<uint32_t>(std::min<size_t>(n, tailFrames - tailDone));
            std::memcpy(dst, tail.data() + tailDone * ch, size_t(k) * ch * sizeof(float));
            spectrum.push(dst, k, ch);
            applyGain(dst, k, ch, rate, volTarget, false, 1.f);
            const int64_t at = tailPos >= 0 ? tailPos + static_cast<int64_t>(tailDone * tailSpeed) : -1;
            addRun(written, k, tailPos >= 0 ? tailTag : 0, at, rate, tailSerial, 0, tailSpeed);
            tailDone += k;
            done += k;
            lastRealEnd = written + done + limiter.latencyFrames();   // it leaves the limiter that much later
            if (tailDone >= tailFrames) {
                tail.clear();
                tailDone = 0;
            }
        }

        while (done < n && feedingNow()) {
            maybeStartCrossfade(rate);
            Track& t = *cur;
            float* p = dst + size_t(done) * ch;
            int64_t pos = 0;
            const float speed = static_cast<float>(stretching() ? tempoNow() : 1.0);
            size_t want = n - done;
            // An AutoMix is planned: cur is read up to its mix-out frame exactly, the mix starts there.
            if (mixPlan == MixPlan::Armed && !xfading && curEndFrame >= 0 && curEndFrame < mixOutFrame && !stretching())
                want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(want), mixOutFrame - curEndFrame));
            const size_t got = readCur(p, want, pos, ch, rate);
            if (got > 0) {
                curEndFrame = pos + static_cast<int64_t>(got);
                float peak = 0;
                for (size_t i = 0; i < got * ch; ++i) peak = std::max(peak, std::fabs(p[i]));
                silentRun = peak < kSilence ? silentRun + static_cast<int64_t>(got) : 0;
                const float gain = mixCur(p, got, ch, rate);
                processSpeech(p, got, ch, rate);
                eq.process(p, got);
                peq.process(p, got);
                spectrum.push(p, got, ch);
                applyGain(p, got, ch, rate, volTarget, true, gain);
                if (duck < 1.f || duckTarget < 1.f) applyDuck(p, got, ch, rate);
                addRun(written + done, got, t.tag(), pos, rate, serial, pendingFinishedTag, speed);
                pendingFinishedTag = 0;
                done += static_cast<uint32_t>(got);
                lastRealEnd = written + done + limiter.latencyFrames();   // it leaves the limiter that much later
                maybeHoldMain();
                continue;
            }
            if (t.ended() && stretch.empty() && trim.empty()) {
                if (advance()) continue;
                break;
            }
            beginRebuffer(Rebuffer::Stall);  // decoder/network can't keep up
            break;
        }

        if (done < n) {
            float* p = dst + size_t(done) * ch;
            const uint32_t rest = n - done;
            std::memset(p, 0, size_t(rest) * ch * sizeof(float));
            if (xfading && fading && phase == Phase::Ended && out->isOpen()) {
                // The incoming track ended with nothing after it: the outgoing one fades on alone.
                mixFading(p, rest, ch, rate);
                eq.process(p, rest);
                spectrum.push(p, rest, ch);
                applyGain(p, rest, ch, rate, volTarget, false, duckGain());
                lastRealEnd = written + n + limiter.latencyFrames();
            } else {
                spectrum.pushSilence(rest);
            }
            addRun(written + done, rest, 0, -1, rate, serial, 0);
        }
        mixAudible.store(automixing, std::memory_order_relaxed);
        mixPreview(dst, n, ch, rate, volTarget);
        crossfeed.process(dst, n);   // stereo only; no-op while off
        limiter.process(dst, n);
        written += n;
    }

    // ---- preview voice ---------------------------------------------------------------------------
    float duckGain() const { return duck >= 1.f ? 1.f : std::sin(duck * kHalfPiF); }

    // Moves `duck` towards duckTarget over the block (equal-power curve) and scales the current track's frames by it.
    void applyDuck(float* p, size_t frames, uint32_t ch, uint32_t rate) {
        const float down = 1.f / (kDuckOutSeconds * static_cast<float>(rate));
        const float up = 1.f / (kDuckInSeconds * static_cast<float>(rate));
        for (size_t f = 0; f < frames; ++f) {
            if (duck > duckTarget) duck = std::max(duckTarget, duck - down);
            else if (duck < duckTarget) duck = std::min(duckTarget, duck + up);
            const float g = duckGain();
            for (uint32_t c = 0; c < ch; ++c) p[f * ch + c] *= g;
        }
    }

    // The current track went silent under a playing preview: a seekable one stops being read (it keeps its position);
    // the outgoing track of a crossfade goes, as with a pause.
    void maybeHoldMain() {
        if (mainHeld || pvPhase != PreviewPhase::Playing || !pvHoldMain || duck > 0.f || duckTarget > 0.f) return;
        if (!cur || cur->live()) return;
        mainHeld = true;
        endCrossfade();
    }

    // The current track comes back: it is read again and fades in from where `duck` is.
    void releaseMain() {
        duckTarget = 1.f;
        mainHeld = false;
    }

    bool previewAudible() const {
        return (pv.track && (pvPhase == PreviewPhase::Playing || pvPhase == PreviewPhase::Stopping)) || pvOut.track;
    }

    void firePreview(State s) {
        if (events.onPreview) events.onPreview(s, pvTag);
    }

    void retireVoice(Voice& v) {
        retire(v.track);
        v = Voice{};
    }

    void cmdOpenPreview(const StreamSource& s, int64_t startMs, bool hold) {
        if (pv.track) {
            if (pvPhase == PreviewPhase::Playing || pvPhase == PreviewPhase::Stopping) {   // audible: fades out under the new one
                retireVoice(pvOut);
                pvOut = std::move(pv);
                pvOut.target = 0.f;
            } else {
                retireVoice(pv);
            }
            pv = Voice{};
        }
        releaseMain();   // until the new one is audible
        // Decoded straight to the rate the device runs at now (a live station may have opened it at its own); with
        // nothing open, as any track would be (exclusive mode: its own rate, the device then opens in it).
        RatePolicy policy = rates;
        if (out->isOpen()) policy = {out->sampleRate()};
        else if (cur && cur->formatReady() && !cur->live()) policy = {cur->sampleRate()};   // the held / paused track
        pv.track = std::make_unique<Track>(s, std::max<int64_t>(0, startMs), &memBytes, wake, std::move(policy));
        pv.track->requestWake();
        pvPhase = PreviewPhase::Loading;
        pvTag = s.tag;
        pvHoldMain = hold;
        pvPosMs.store(0);
        firePreview(State::Loading);
    }

    void cmdStopPreview() {
        if (!pv.track) return;
        if (pvPhase == PreviewPhase::Loading) {   // never audible: nothing to fade
            retireVoice(pv);
            pvPhase = PreviewPhase::None;
        } else if (pvPhase == PreviewPhase::Playing) {
            pv.target = 0.f;
            pvPhase = PreviewPhase::Stopping;
        }
        releaseMain();
        firePreview(State::Idle);
    }

    // Engine thread, every step: starts a loaded preview, notices its end / failure, frees faded voices.
    void checkPreview() {
        if (pvOut.track && pvOut.env <= 0.f) retireVoice(pvOut);
        if (!pv.track) return;
        Track& t = *pv.track;
        auto fail = [&](const std::string& why) {
            ST_LOG_WARN("audio", "preview {}: {}", pvTag, why);
            if (pvPhase == PreviewPhase::Loading) {
                retireVoice(pv);
                pvPhase = PreviewPhase::None;
            } else {
                pv.target = 0.f;
                pvPhase = PreviewPhase::Stopping;
            }
            releaseMain();
            firePreview(State::Error);
        };
        switch (pvPhase) {
        case PreviewPhase::Loading: {
            if (t.failed() && t.available() == 0) return fail(t.errorMessage());
            if (!t.formatReady()) return t.requestWake();
            const size_t need = std::min(static_cast<size_t>(t.sampleRate() * kPreviewPrebufferSeconds), t.capacity() * 9 / 10);
            if (t.available() < need && !t.decoderEnded()) return t.requestWake();
            if (out->isOpen() && out->sampleRate() != t.sampleRate()) return fail("sample rate differs from the device");
            if (!out->isOpen() && !openDevice(t.sampleRate(), t.channels())) return;   // retried next step
            pvPhase = PreviewPhase::Playing;
            pv.env = 0.f;
            pv.target = 1.f;
            duckTarget = 0.f;
            // A current track that isn't sounding now (paused, loading, nothing) has nothing to fade: it starts silent.
            if (!feedingNow()) {
                duck = 0.f;
                maybeHoldMain();
            }
            ST_LOG_INFO("audio", "preview {} audible ({} Hz, {} ch)", pvTag, t.sampleRate(), t.channels());
            firePreview(State::Playing);
            break;
        }
        case PreviewPhase::Playing:
            if (t.failed() && t.available() == 0) return fail(t.errorMessage());
            if (out->isOpen() && out->sampleRate() != t.sampleRate()) return fail("the device changed its rate");
            if (t.ended()) {
                pv.target = 0.f;
                pvPhase = PreviewPhase::Stopping;
                releaseMain();
                firePreview(State::Ended);
            }
            break;
        case PreviewPhase::Stopping:
            if (pv.env <= 0.f || t.ended()) {
                retireVoice(pv);
                pvPhase = PreviewPhase::None;
            }
            break;
        case PreviewPhase::None: break;
        }
    }

    // Adds one voice's next `n` frames to dst (its channels mapped onto the device's). False when nothing came.
    bool mixVoice(Voice& v, float* dst, uint32_t n, uint32_t ch, uint32_t rate, float volTarget, bool current) {
        if (!v.track || !v.track->formatReady() || (v.env <= 0.f && v.target <= 0.f)) return false;
        Track& t = *v.track;
        if (t.sampleRate() != rate) return false;
        const uint32_t tch = std::max<uint32_t>(1, t.channels());
        pvBuf.resize(size_t(n) * tch);
        int64_t pos = 0;
        const size_t got = t.read(pvBuf.data(), n, pos, tch, rate);
        if (got == 0) return false;
        if (current) pvPosMs.store((pos + static_cast<int64_t>(got)) * 1000 / rate);
        pvMix.resize(got * ch);
        for (size_t i = 0; i < got; ++i) {
            const float* src = pvBuf.data() + i * tch;
            float* d = pvMix.data() + i * ch;
            if (ch == 1 && tch > 1) d[0] = (src[0] + src[1]) * 0.5f;
            else
                for (uint32_t c = 0; c < ch; ++c) d[c] = src[std::min(c, tch - 1)];
        }
        const uint32_t ver = eqVersion.load(std::memory_order_acquire);
        if (!v.eqSynced || v.eqApplied != ver || v.eqRate != rate || v.eqChannels != ch) {
            EqSettings s;
            {
                std::lock_guard lock(eqMutex);
                s = eqPending;
            }
            v.eq.configure(s, rate, ch);
            v.eqApplied = ver;
            v.eqRate = rate;
            v.eqChannels = ch;
            v.eqSynced = true;
        }
        v.eq.process(pvMix.data(), got);
        const uint32_t pver = peqVersion.load(std::memory_order_acquire);
        if (!v.peqSynced || v.peqApplied != pver || v.peqRate != rate || v.peqChannels != ch || v.peqDevice != out->deviceId()) {
            PeqProfile p;
            {
                std::lock_guard lock(peqMutex);
                if (auto it = peqPending.find(out->deviceId()); it != peqPending.end()) p = it->second;
            }
            v.peq.configure(p, rate, ch);
            v.peqApplied = pver;
            v.peqRate = rate;
            v.peqChannels = ch;
            v.peqDevice = out->deviceId();
            v.peqSynced = true;
        }
        v.peq.process(pvMix.data(), got);
        const float inStep = 1.f / (kPreviewInSeconds * static_cast<float>(rate));
        const float outStep = 1.f / (kPreviewOutSeconds * static_cast<float>(rate));
        const float volStep = 1.f / (kVolumeRampSeconds * static_cast<float>(rate));
        const float loudness = gainOf(t);
        if (v.vol < 0.f) v.vol = volTarget;
        for (size_t i = 0; i < got; ++i) {
            if (v.env < v.target) v.env = std::min(v.target, v.env + inStep);
            else if (v.env > v.target) v.env = std::max(v.target, v.env - outStep);
            if (v.vol < volTarget) v.vol = std::min(volTarget, v.vol + volStep);
            else if (v.vol > volTarget) v.vol = std::max(volTarget, v.vol - volStep);
            const float g = std::sin(v.env * kHalfPiF) * v.vol * loudness;
            for (uint32_t c = 0; c < ch; ++c) dst[i * ch + c] += pvMix[i * ch + c] * g;
        }
        return true;
    }

    void mixPreview(float* dst, uint32_t n, uint32_t ch, uint32_t rate, float volTarget) {
        bool any = mixVoice(pvOut, dst, n, ch, rate, volTarget, false);
        if (pvPhase == PreviewPhase::Playing || pvPhase == PreviewPhase::Stopping)
            any = mixVoice(pv, dst, n, ch, rate, volTarget, true) || any;
        if (any) lastRealEnd = written + n + limiter.latencyFrames();
    }

    // `played` = device frames already heard. Updates the position, fires audible transitions.
    void updateAudible(uint64_t played) {
        bool clocked = false;   // the run heard at `played` is a track's (else silence: the clock stands still)
        uint64_t clockTag = 0;
        double clockPos = 0, clockRate = 0;
        while (!runs.empty()) {
            Run& r = runs.front();
            if (played <= r.start) break;
            if (r.finishedTag) {
                const uint64_t finished = r.finishedTag;
                r.finishedTag = 0;
                const bool isCur = cur && cur->tag() == r.tag;
                publishTrack(r.tag, r.pos * 1000 / r.rate, isCur ? cur->durationMs() : 0, isCur ? cur.get() : nullptr);
                if (events.onEnded) events.onEnded(finished, r.tag);
            }
            if (r.pos >= 0 && r.serial == serial) {
                const uint64_t into = std::min<uint64_t>(played - r.start, r.frames);
                posMs.store((r.pos + static_cast<int64_t>(static_cast<double>(into) * r.speed)) * 1000 / r.rate);
                clockTag = r.tag;
                clockPos = (static_cast<double>(r.pos) + static_cast<double>(into) * r.speed) * 1000.0 / r.rate;
                clockRate = r.speed;
                clocked = true;
            } else if (r.pos < 0) {
                clocked = false;   // silence is what is heard now
            }
            if (played >= r.start + r.frames) runs.pop_front();
            else break;
        }
        if (clocked) {
            setClock(clockTag, clockPos, clockRate);
        } else {   // silence (a stall, the end) or nothing written: the position stands still
            std::lock_guard lock(clockMutex);
            if (clockState.rate != 0) {
                clockState.posMs = clockState.at(AudioEngine::qpcNowMs());
                clockState.atMs = AudioEngine::qpcNowMs();
                clockState.rate = 0;
            }
        }
        if (endPending && played >= lastRealEnd) {
            endPending = false;
            if (endFinishedTag != 0) {   // a track without audio: the handoff into it was never heard, fire it now
                const uint64_t finished = std::exchange(endFinishedTag, 0);
                publishTrack(endTag, 0, 0, nullptr);
                if (events.onEnded) events.onEnded(finished, endTag);
            }
            if (durMs.load() > 0) posMs.store(durMs.load());
            publishState();
            if (events.onEnded) events.onEnded(tag.load(), 0);
        }
    }

    void publishState() {
        State s = State::Idle;
        switch (phase) {
        case Phase::None: s = State::Idle; break;
        case Phase::Failed: s = State::Error; break;
        case Phase::Ended: s = endPending ? State::Playing : State::Ended; break;
        case Phase::Active:
            if (!cur || !cur->formatReady()) s = State::Loading;
            else if (!wantPlay) s = State::Paused;
            else if (deviceLost && !out->isOpen()) s = State::Loading;   // no device opens (yet): waiting, not playing
            else if (rebuffer == Rebuffer::None) s = State::Playing;
            else if (rebuffer == Rebuffer::Open || plat::tickMs() - rebufferSince >= kLoadingDelayMs) s = State::Loading;
            else s = published == State::Loading ? State::Loading : State::Playing;
            break;
        }
        const uint64_t t = tag.load();
        if (s == published && t == publishedTag) return;
        published = s;
        publishedTag = t;
        state.store(s);
        if (events.onState) events.onState(s, t);
    }
};

// ---- public API ---------------------------------------------------------------------------------

AudioEngine::AudioEngine(EngineEvents events) : impl_(std::make_unique<Impl>(std::move(events))) {}
AudioEngine::~AudioEngine() = default;

void AudioEngine::open(const StreamSource& source, int64_t startMs, bool autoplay) {
    impl_->post({Command::Type::Open, source, startMs, autoplay});
}
void AudioEngine::preload(const StreamSource& source) { impl_->post({Command::Type::Preload, source}); }
void AudioEngine::clearPreload() { impl_->post({Command::Type::ClearPreload, {}}); }
void AudioEngine::play() { impl_->post({Command::Type::Play, {}}); }
void AudioEngine::pause() { impl_->post({Command::Type::Pause, {}}); }
void AudioEngine::togglePause() { impl_->post({Command::Type::Toggle, {}}); }
void AudioEngine::stop() { impl_->post({Command::Type::Stop, {}}); }
void AudioEngine::seek(int64_t ms) { impl_->post({Command::Type::Seek, {}, ms}); }

void AudioEngine::setVolume(float linear) {
    impl_->volume.store(std::clamp(linear, 0.f, 1.f));
    plat::setEvent(impl_->wake);  // not strictly needed while playing; keeps paused state consistent
}
float AudioEngine::volume() const { return impl_->volume.load(); }

void AudioEngine::setEqualizer(const EqSettings& eq) {
    {
        std::lock_guard lock(impl_->eqMutex);
        impl_->eqPending = eq;
    }
    impl_->eqVersion.fetch_add(1, std::memory_order_release);
    plat::setEvent(impl_->wake);
}

void AudioEngine::setDeviceEq(std::map<std::wstring, PeqProfile> profiles) {
    {
        std::lock_guard lock(impl_->peqMutex);
        impl_->peqPending = std::move(profiles);
    }
    impl_->peqVersion.fetch_add(1, std::memory_order_release);
    plat::setEvent(impl_->wake);
}

void AudioEngine::setCrossfeed(CrossfeedPreset preset) {
    // Picked up by the next rendered block; nothing renders while nothing plays, and the next start takes it as it is.
    if (impl_->crossfeedSetting.exchange(preset, std::memory_order_relaxed) != preset)
        ST_LOG_INFO("audio", "crossfeed: {}", crossfeedId(preset));
}

void AudioEngine::setSpeech(uint64_t tag, SpeechDsp speech) {
    Command c{Command::Type::SetSpeech, {}};
    c.source.tag = tag;
    c.source.speech = speech;
    impl_->post(std::move(c));
}

int64_t AudioEngine::silenceTrimmedMs() const { return impl_->trimmedUs.load(std::memory_order_relaxed) / 1000; }

void AudioEngine::setSpeed(float speed) {
    Command c{Command::Type::SetSpeed, {}};
    c.speed = speed;
    impl_->post(std::move(c));
}

void AudioEngine::openPreview(const StreamSource& source, int64_t startMs, bool holdMain) {
    impl_->post({Command::Type::OpenPreview, source, startMs, holdMain});
}
void AudioEngine::stopPreview() { impl_->post({Command::Type::StopPreview, {}}); }
int64_t AudioEngine::previewPositionMs() const { return impl_->pvPosMs.load(std::memory_order_relaxed); }

void AudioEngine::setExclusive(bool on) {
    impl_->exclusiveSetting.store(on);
    Command c{Command::Type::SetExclusive, {}};
    c.autoplay = on;
    impl_->post(std::move(c));
}

OutputInfo AudioEngine::outputInfo() const {
    std::lock_guard lock(impl_->infoMutex);
    return impl_->outInfo;
}

void AudioEngine::setOutputDevice(const std::wstring& id) {
    Command c{Command::Type::SetDevice, {}};
    c.device = id;
    impl_->post(std::move(c));
}

std::vector<OutputDevice> AudioEngine::outputDevices() {
    std::wstring defaultId;
    std::vector<OutputDevice> devices;
    for (auto& e : Output::endpoints(defaultId)) devices.push_back({e.id, e.name, e.id == defaultId, e.headphones});
    return devices;
}

State AudioEngine::state() const { return impl_->state.load(std::memory_order_relaxed); }
uint64_t AudioEngine::currentTag() const { return impl_->tag.load(std::memory_order_relaxed); }
int64_t AudioEngine::positionMs() const { return impl_->posMs.load(std::memory_order_relaxed); }

double AudioEngine::qpcNowMs() {
#ifdef _WIN32
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / perMs;
#else
    // CLOCK_MONOTONIC: std::chrono::steady_clock's clock on Linux (the UI's frame clock uses it too).
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1e6;
#endif
}

double AudioEngine::Clock::at(double qpcMs) const {
    return posMs + std::clamp(qpcMs - atMs, -1000.0, 120.0) * rate;
}

AudioEngine::Clock AudioEngine::clock() const {
    Clock c;
    {
        std::lock_guard lock(impl_->clockMutex);
        c = impl_->clockState;
    }
    // Paused / loading: whatever the last block said, the sound stands still now.
    if (impl_->state.load(std::memory_order_relaxed) != State::Playing && c.rate != 0) {
        c.posMs = c.at(qpcNowMs());
        c.atMs = qpcNowMs();
        c.rate = 0;
    }
    return c;
}
int64_t AudioEngine::durationMs() const { return impl_->durMs.load(std::memory_order_relaxed); }

float AudioEngine::bufferedFraction() const {
    std::lock_guard lock(impl_->bufferMutex);
    return impl_->audibleBuffer ? impl_->audibleBuffer->fraction() : 0.f;
}

bool AudioEngine::automixing() const { return impl_->mixAudible.load(std::memory_order_relaxed); }

bool AudioEngine::spectrum(float* bands, int count) const {
    if (!bands || count <= 0) return false;
    if (state() != State::Playing) {
        std::fill(bands, bands + count, 0.f);
        impl_->spectrum.resetSmoothing();
        return false;
    }
    impl_->spectrum.compute(bands, count);
    return true;
}

bool AudioEngine::waveform(float* samples, int count, WaveInfo* info) const {
    if (!samples || count <= 0) return false;
    const size_t n = std::min<size_t>(static_cast<size_t>(count), Spectrum::kHistory);
    const uint64_t pos = impl_->spectrum.snapshot(samples, n);
    if (info) *info = {impl_->spectrum.sampleRate(), pos};
    if (state() != State::Playing) {
        std::fill(samples, samples + count, 0.f);
        return false;
    }
    if (n < static_cast<size_t>(count)) std::fill(samples + n, samples + count, 0.f);
    return true;
}

size_t AudioEngine::bufferedBytes() const { return static_cast<size_t>(std::max<int64_t>(0, impl_->memBytes.load())); }

LiveInfo AudioEngine::liveInfo() const {
    std::shared_ptr<LiveStream> stream;
    {
        std::lock_guard lock(impl_->bufferMutex);
        stream = impl_->audibleLive;
    }
    return stream ? stream->info() : LiveInfo{};
}

bool AudioEngine::supportsLiveCodec(std::string_view codec) {
    std::string c;
    for (const char ch : codec)
        if (ch != ' ') c.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch);
    auto has = [&](const char* s) { return c.find(s) != std::string::npos; };
    if (c.empty() || c == "unknown" || has("mpegurl") || has("m3u") || has("scpls") || c == "hls") return true;
    if (has("mp3") || has("mpeg") || has("mpga") || c == "mp2" || c == "mp1") return true;
    if (has("aac") || has("mp4a")) return true;   // AAC, AAC+, HE-AAC, audio/aacp, audio/x-aac, "AAC,H.264"...
    // Ogg Opus and Ogg Vorbis: the built-in decoders ("OGG" is usually Vorbis; Ogg FLAC is refused when it shows).
    if (has("opus") || has("ogg") || has("vorbis")) return true;
    return false;   // FLAC, WMA, AC-3...
}

bool AudioEngine::supportsWebm() { return true; }

} // namespace st::audio
