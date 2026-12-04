#pragma once
// Low-latency, low-memory audio playback engine.
//
//   network (range requests) -> progressive buffer -> built-in decoder (Opus / Vorbis in WebM, Matroska or Ogg:
//   audio/XiphDecoder) or IMFByteStream -> Media Foundation Source Reader (AAC/MP4, MP3, FLAC...) -> float PCM ->
//   [crossfade mix] -> equalizer -> volume ramp / normalisation gain -> crossfeed -> look-ahead limiter -> WASAPI
//   event-driven render, shared (AUTOCONVERTPCM handles resampling) or exclusive, on the Windows default device or the
//   one picked in the settings
//
// Exclusive mode (setExclusive): the engine owns the device. Tracks decode at their own rate when the device takes it
// (else the nearest one it takes), and the device opens in that rate and the best sample format it offers; a track of
// another rate reopens it after the previous one has played out (a short gap instead of a gapless handoff). A
// crossfade keeps the rate that plays: the incoming track is resampled to it, so the mix still works. The device is
// released whenever nothing sounds (paused, stopped), so other apps can play meanwhile; a device that refuses (held
// by another app, exclusive use not allowed, no such format) is used in shared mode instead (outputInfo says why) and
// exclusive mode is tried again at the next open. Equalizer, normalisation, limiter, crossfade, speed and the preview
// voice work as in shared mode.
//
// Headphone correction (setDeviceEq): a parametric equalizer (audio/ParametricEq, AutoEq / Equalizer APO profiles) after
// the 10-band one, per output device: the engine applies the profile of the endpoint it has open and switches with it.
//
// Headphone crossfeed (setCrossfeed, audio/Crossfeed): the whole stereo device block (the current track, a mix, the
// preview voice) just before the limiter, so every voice shares one filter state; it keeps L + R, so the spectrum and
// waveform taps (before it) see the same mono mix. Changes ramp over 20 ms; formats other than stereo pass untouched.
//
// Speech processing (StreamSource::speech, setSpeech; podcast episodes): silence trimming between the time stretcher and
// the rest of the chain, and the voice boost before the equalizers (audio/SpeechDsp). Positions stay in track time.
//
// Threading: the engine owns one decode/render thread. All public methods are thread-safe and
// non-blocking (commands are queued to the engine thread). Events are raised ON THE ENGINE THREAD;
// the app marshals them to the UI thread with st::Dispatcher::post.
//
// Memory: only the current track (and optionally the preloaded next track) is buffered in memory
// (a 4-minute 128 kbps AAC track is ~4 MB). Buffers are released as soon as a track is closed.
//
// Live streams (StreamSource::live, internet radio): Icecast / Shoutcast MP3 and AAC (ADTS, HE-AAC), Ogg Opus and
// HLS (MPEG-TS, packed audio, fragmented MP4) behind station playlists (.pls / .m3u / .asx / .m3u8). They have no
// duration and ignore seek(); a bounded rolling buffer (at most 60 s / 4 MB of compressed audio) starts playing
// after ~2 s, reconnects with backoff when the connection drops and reports ICY / ID3 titles (onTitle). Pausing
// keeps only the newest few seconds (a long pause disconnects), so resuming plays live again. See LiveStream.h.
//
// Crossfade: a preloaded track whose StreamSource::crossfadeMs > 0 starts that long before the current one ends and the
// two are mixed with equal-power curves (the caller decides per transition: e.g. none within an album). It needs the
// next track decoded in time and the same output format; otherwise the handoff stays gapless. Every track decodes to the
// device's mix rate, so formats normally match. Not while either plays at another speed than 1. The preloaded track's
// StreamSource::transition picks how: a plain crossfade of the last crossfadeMs, a smart one (a song that went silent
// hands over at once, the next one's leading silence is skipped) or AutoMix (audio/AutoMix: beat-matched, from the
// beat grids of both songs; it falls back to the smart crossfade when there is no plan in time). If the incoming track
// ends before the fade does, the outgoing one keeps fading under whatever follows (or alone); a track that decodes to
// nothing is never crossed into. A track opened or promoted with Transition::AutoMix runs through its crossover's
// allpass (flat magnitude, a phase shift below ~160 Hz) from its first frame, so the bass swap never blends a filtered
// and an unfiltered copy of the same song.
//
// Preview voice (song preview, app/Preview): openPreview() loads a second track that plays over the current one through
// the same equalizer (its own filter state), volume, limiter and device, with its own loudness gain. Once it has
// ~0.5 s decoded it fades in (350 ms) while the current track fades out (250 ms) and is then held: a seekable track is
// no longer read, so its position stays where it fell silent (playback speed and a crossfade in progress keep their
// state; the outgoing track of a mix is dropped, like a pause does); a live stream, or any track with holdMain false,
// keeps running muted, so it resumes live. stopPreview(), the preview's end or an error fades the preview out (250 ms)
// and the current track back in (400 ms). The current track's state, position, tag and events are untouched
// throughout: open / pause / seek / stop of it work as usual (a track opened meanwhile stays held as long as the
// preview plays). One preview at a time: a new one replaces the last (an audible one fades out under it).
#include "audio/Crossfeed.h"
#include "audio/Equalizer.h"
#include "audio/ParametricEq.h"
#include "audio/SpeechDsp.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace st::audio {

// How a preloaded track with StreamSource::crossfadeMs > 0 is mixed in (see "Crossfade" above).
enum class Transition {
    Crossfade,   // the last crossfadeMs of the current track, equal power
    Smart,       // ... and a silent end hands over at once (0.5 s), the incoming track's leading silence is skipped
    AutoMix,     // beat-matched (audio/AutoMix); Smart when the songs give no plan or the analysis isn't ready in time
};

struct StreamSource {
    std::string url;              // direct media URL (googlevideo) - or empty when localPath is set
    int64_t contentLength = 0;    // bytes; 0 = unknown (engine will probe)
    std::string mimeType;         // "audio/mp4" | "audio/webm" (hint for the MF byte stream)
    std::wstring localPath;       // play an already downloaded file instead of the URL
    int64_t durationMsHint = 0;   // shown before the container header is parsed
    float gainDb = 0;             // loudness normalisation gain to apply (0 = none)
    bool replayGain = false;      // local file: gainDb is added to the file's ReplayGain track gain; no tag = no gain
    float maxBoostDb = 8;         // replayGain: the most the sum may raise the level
    int crossfadeMs = 0;          // as a preloaded next track: crossfade into it over this long (0 = gapless)
    Transition transition = Transition::Smart;   // ... and how (crossfadeMs > 0 only); AutoMix on an opened track:
                                                  // its crossover path is engaged from the start (see "Crossfade")
    float speed = 1;              // playback speed, pitch kept (audio/TimeStretch, 0.5 .. 3); live streams play at 1
    SpeechDsp speech;             // podcast episodes: silence trimming / voice boost (audio/SpeechDsp); not live streams
    uint64_t tag = 0;             // opaque caller id, echoed back in events
    bool live = false;            // endless internet-radio stream (url = station / playlist / HLS URL)
    bool allowLocalNetwork = false;   // live: may reach this machine / its network (a test server); else public only
    std::string userAgent;        // the download's User-Agent; "" = the default (browser-like) one. Podcast episodes
                                  // send the podcast client's (Buzzsprout's CDN answers 403 to browser-like agents)
    // A download (url) that arrived completely: called once on its download thread with the whole stream, valid only
    // during the call (the song cache keeps a copy, player/AudioCache). Not for local files or live streams.
    std::function<void(const uint8_t* data, int64_t length)> onComplete;
};

enum class State { Idle, Loading, Playing, Paused, Ended, Error };

enum class ErrorKind {
    Network,            // download failed after retries (URL may have expired -> caller re-resolves); live: the
                        //   station could not be reached / kept dropping after the reconnect attempts
    UnsupportedFormat,  // no decoder for the codec / container (another codec than Opus / Vorbis in WebM, AAC on a
                        //   Windows N without the Media Feature Pack) -> caller retries with mp4;
                        //   live: a codec / container the engine can't play (FLAC, AC-3, SAMPLE-AES...)
    Device,             // no output device opens (none, held exclusively by another app, unplugged): reported once per
                        //   outage with the published tag; the engine keeps trying (every second, and on a device
                        //   change) and publishes Loading instead of Playing until one opens, then plays on
    Other,
};

struct EngineEvents {
    std::function<void(State state, uint64_t tag)> onState;
    // Current track finished. If a preloaded track existed, playback has ALREADY continued with it
    // gaplessly and `nextTag` is its tag; otherwise nextTag == 0.
    std::function<void(uint64_t finishedTag, uint64_t nextTag)> onEnded;
    // A track failed for good (the engine let go of it), or no device opens (ErrorKind::Device, nothing let go of). Only
    // tracks the engine plays are reported: a preloaded track
    // that fails while it waits is dropped without an event (open() of it starts it anew). So an error carrying the
    // preloaded track's tag means the engine had already moved on to it at the current track's end (gapless or
    // crossfading; onEnded comes only once it is heard) and it failed before it was heard; state and position are
    // still published for the finished track then.
    std::function<void(ErrorKind kind, const std::string& message, uint64_t tag)> onError;
    // Live streams: the station's title (ICY StreamTitle / ID3 / Ogg comments, UTF-8, "" = cleared) changed. Fired
    // when the audio it belongs to becomes audible, not when it is received.
    std::function<void(const std::string& title, uint64_t tag)> onTitle;
    // Preview voice (openPreview, tag = its StreamSource::tag): Loading, Playing (audible: the fade-in starts), Ended
    // (it played to its end), Error (could not load / play), Idle (stopPreview).
    std::function<void(State state, uint64_t tag)> onPreview;
};

// An active render endpoint (AudioEngine::outputDevices()).
struct OutputDevice {
    std::wstring id;              // WASAPI endpoint id (StreamSource-independent; persisted by the caller)
    std::wstring name;            // friendly name ("Hoparlör (Realtek(R) Audio)")
    bool isDefault = false;       // the Windows default (console) render device
    bool headphones = false;      // its form factor is headphones or a headset
};

// What the output does now (Ayarlar > Ses shows it).
struct OutputInfo {
    bool open = false;               // a stream is open on the device
    bool exclusive = false;          // ... and holds the device exclusively
    bool exclusiveWanted = false;    // setExclusive(true)
    enum class Fallback { None, Busy, NotAllowed, Format, Other };
    Fallback fallback = Fallback::None;   // why exclusive mode wasn't taken at the last open (shared mode instead)
    uint32_t sampleRate = 0, channels = 0;
    uint32_t bits = 0, validBits = 0;     // the device format in exclusive mode (shared: 32-bit float to the mixer)
    bool floatFormat = false;
    // The endpoint the output uses (the last one opened; "" before the first open): its id, name and form factor.
    std::wstring deviceId, deviceName;
    bool headphones = false;
};

// What the engine knows about the live stream being played (all empty / 0 while nothing live plays).
struct LiveInfo {
    bool active = false;
    std::string codec;            // "MP3", "AAC", "HE-AAC", "Opus", ... ("" until the first frame)
    uint32_t bitrateKbps = 0;     // from the frame headers / icy-br, else measured
    uint32_t sampleRate = 0;      // decoded output
    uint32_t channels = 0;
    std::string stationName;      // icy-name
    std::string streamUrl;        // what finally plays (after playlists, HLS variants and redirects)
    bool hls = false;
    bool connected = false;
    int64_t bufferedMs = 0;       // compressed audio waiting to be decoded
    int reconnects = 0;
};

class AudioEngine {
public:
    explicit AudioEngine(EngineEvents events);
    ~AudioEngine();
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    // Replaces the current track. Starts buffering immediately; starts playing as soon as enough data
    // is decoded if `autoplay`. `startMs` allows resuming at a position.
    void open(const StreamSource& source, int64_t startMs = 0, bool autoplay = true);
    // Prepares the next track for gapless transition (download + decoder init, no output).
    void preload(const StreamSource& source);
    void clearPreload();

    void play();
    void pause();
    void togglePause();
    void stop();                  // releases the current track and its buffers
    void seek(int64_t ms);

    void setVolume(float linear); // 0..1; engine applies a perceptual curve and a 30 ms ramp (no clicks)
    float volume() const;

    // Speed of the current track (0.5 .. 3, pitch kept); the next one starts at its own StreamSource::speed. Ignored
    // for live streams. Positions and durations stay in track time.
    void setSpeed(float speed);

    // Preview voice (see the header comment). `startMs`: where the preview starts in its track. holdMain false keeps
    // the current track running muted under it (listen together: the session must not drift).
    void openPreview(const StreamSource& source, int64_t startMs, bool holdMain = true);
    void stopPreview();
    int64_t previewPositionMs() const;   // track position of the preview's last decoded block (0 = none yet)

    // Equalizer for everything played (applied within ~10 ms, no restart).
    void setEqualizer(const EqSettings& eq);
    // Headphone correction per output device (endpoint id -> profile): whatever plays goes through the profile of the
    // device the engine has open (none = no correction), from the next block on and again whenever the device changes.
    void setDeviceEq(std::map<std::wstring, PeqProfile> profiles);
    // Headphone crossfeed for everything played (see the header comment): ramps to it over 20 ms from the next block.
    void setCrossfeed(CrossfeedPreset preset);
    // Speech processing of the track with this tag (the current one: from now on; a preloaded one: when it starts).
    void setSpeech(uint64_t tag, SpeechDsp speech);
    // Listener time silence trimming has saved since the engine started (ms of audio left out). Any thread.
    int64_t silenceTrimmedMs() const;
    // Render device: a WASAPI endpoint id, or "" to follow the Windows default. A device that is missing (unplugged)
    // falls back to the default and is taken again when it comes back.
    void setOutputDevice(const std::wstring& id);
    // WASAPI exclusive mode (see the header comment): applied at once (the device reopens), tracks opened from now on
    // decode at their own rate.
    void setExclusive(bool on);
    OutputInfo outputInfo() const;   // any thread, a short lock
    // The active render devices. Blocking (COM enumeration, a few ms); any thread.
    static std::vector<OutputDevice> outputDevices();

    // Snapshot values (cheap, lock-free) for the UI's 60 fps player bar.
    State state() const;
    uint64_t currentTag() const;
    int64_t positionMs() const;
    int64_t durationMs() const;
    float bufferedFraction() const;   // 0..1 of the current track downloaded
    bool automixing() const;          // an AutoMix overlap is playing (the player bar's "AUTOMIX" badge)

    // Audio clock for a picture that follows the sound (video mode): the track position heard at `atMs` (a QPC time
    // in ms, the same clock as ui::frame::realNow), with the output latency (the audio engine's stream latency and the
    // limiter's look-ahead) already taken off, and how fast it advances: the speed while sound plays, 0 while it stands
    // still (paused, loading, stalled, idle). Cheap (a short lock); any thread.
    struct Clock {
        uint64_t tag = 0;       // the track it belongs to
        double posMs = 0;
        double atMs = 0;
        double rate = 0;
        // The position heard at QPC time `qpcMs` (e.g. when the next frame is shown); extrapolated at most 120 ms past
        // the engine's last update, so a stall that has not been reported yet does not run away.
        double at(double qpcMs) const;
    };
    Clock clock() const;
    static double qpcNowMs();   // the clock's time base

    // 32 log-spaced magnitude bands (0..1) of the most recent output, for visualisers.
    // Returns false if not playing.
    bool spectrum(float* bands, int count) const;
    // The waveform tap beside it (the full-screen visualizer, audio/VisualAnalysis): the latest `count` (<= 4096) samples
    // of the same mono mix, oldest first, before the user volume; shared and exclusive output alike. Lock-free (the
    // engine thread never waits for a reader). `info` gets their sample rate and how many samples were pushed in all up
    // to the newest one (unchanged = no new audio since the last call). Returns false (zeros) when not playing.
    struct WaveInfo {
        uint32_t rate = 0;
        uint64_t position = 0;
    };
    bool waveform(float* samples, int count, WaveInfo* info = nullptr) const;

    // Opus-in-WebM decodes on every machine (the built-in decoder), so this is true; kept for the stream choice.
    static bool supportsWebm();
    // Whether a live stream in this codec can play here, by radio-browser codec name or MIME type ("MP3", "AAC+",
    // "OGG", "audio/aacp", "application/vnd.apple.mpegurl"...). Unknown / empty = true (the engine sniffs the
    // stream and fails with UnsupportedFormat if it can't). Cheap; for hiding stations up front. Ogg Opus and Ogg
    // Vorbis ("OGG") play with the built-in decoders; FLAC, WMA and the like don't.
    static bool supportsLiveCodec(std::string_view codec);

    // The live stream being played (LiveInfo::active false otherwise). Any thread; takes a short lock.
    LiveInfo liveInfo() const;

    // Bytes of downloaded stream currently held (current + preloaded), in memory or in temporary files.
    size_t bufferedBytes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::audio
