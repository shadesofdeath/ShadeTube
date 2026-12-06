#pragma once
// Casting (app/Casting), controlling one device: a Renderer runs its own thread, takes commands (queued, a later seek or
// volume replaces a pending one) and reports what the device does.
//
//   - UpnpRenderer (DLNA media renderers, Sonos): AVTransport SOAP actions (SetAVTransportURI with DIDL-Lite metadata,
//     Play / Pause / Stop / Seek, SetNextAVTransportURI for a gapless next item where the device takes it), the
//     RenderingControl volume, the ConnectionManager's sink protocol list (what it plays), and polling (transport
//     state, position) every second: a device that stops after it played to near the end ended the item, a device
//     that plays another URI moved on to the queued next item (or was taken over by another controller);
//   - CastRenderer (Chromecast, Google / Nest speakers, Android / Google TV): CASTV2 over TLS to port 8009 (or a
//     group's port): connection / heartbeat / receiver / media namespaces, the Default Media Receiver (CC1AD845)
//     launched on the first load, LOAD with music-track metadata, PLAY / PAUSE / SEEK / STOP, receiver volume, media
//     status for state, position and the end (idleReason FINISHED);
//   - BrowserRenderer (the web player, issue #42): the phone remote page's <audio> element. Commands go as "player"
//     events down that device's event stream (browser::setSink), the page answers with reports (browser::report) about
//     its state, position, the end and errors. Its media comes from the phone remote's own /media/... route.
//
// Nothing is sent to a device before connect(); connect() itself only reads (UPnP: protocol list, volume, state;
// Cast: the receiver's status). Standalone (no app headers): cast_test drives both against mock devices.
#include "app/CastProtocol.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace st::app::cast {

enum class PlayState { Idle, Loading, Playing, Paused, Ended };

struct MediaItem {
    uint64_t tag = 0;          // the caller's id for it (events carry it)
    std::string url;           // what the device fetches
    std::string mime;          // its Content-Type
    TrackMeta meta;            // title, artist, album, cover, duration (url / protocolInfo filled in here)
    bool transcoded = false;
    bool live = false;         // a station: no duration, no seeking
};

struct RendererStatus {
    bool connected = false;
    PlayState state = PlayState::Idle;
    uint64_t tag = 0;          // the item state and position are about
    int64_t positionMs = 0;    // at sampledMs
    int64_t sampledMs = 0;     // steadyMs() when the position was read
    int64_t durationMs = 0;    // 0 = unknown
    int volume = -1;           // 0..100, -1 = unknown
    bool muted = false;
    // The position now (extrapolated while playing, at most 10 s past the last reading).
    int64_t positionAt(int64_t nowMs) const;
};

struct RendererEvents {
    std::function<void()> changed;                                       // status() changed
    std::function<void(uint64_t tag)> ended;                             // the item played to its end
    std::function<void(uint64_t finishedTag, uint64_t nextTag)> advanced;   // gapless: on to the queued next item
    // The item could not be played; `format` = most likely its format (a transcoded copy may work).
    std::function<void(uint64_t tag, const std::string& message, bool format)> failed;
    std::function<void(const std::string& why)> lost;                    // the connection is gone / another app took over
    std::function<void(const std::string& line)> log;                    // diagnostics
};

int64_t steadyMs();

class Renderer {
public:
    // A UpnpRenderer or CastRenderer for the device's kind. Its thread starts with connect().
    static std::unique_ptr<Renderer> create(const Device& device, RendererEvents events);
    virtual ~Renderer();   // ends the thread (close() first to stop the device's playback)

    void connect();
    void load(MediaItem item, int64_t startMs, bool autoplay);
    void setNext(std::optional<MediaItem> item);
    void play();
    void pause();
    void stop();
    void seek(int64_t ms);
    void setVolume(int percent);
    // Leaves the device (stopPlayback: stops it / quits the receiver app first). The thread ends after it.
    void close(bool stopPlayback);

    RendererStatus status() const;
    const Device& device() const { return device_; }
    // What it plays (after connect): the sink list of a UPnP device, Cast's fixed set. Empty = not known (yet).
    std::vector<std::string> accepts() const;
    bool acceptsMime(const std::string& mime) const;
    // The transcode shape it takes: "audio/wav" or "audio/L16" ("" = either; prefer WAV).
    std::string pcmMime() const;
    bool queuesNext() const { return queuesNext_.load(); }   // SetNextAVTransportURI works (known after a try)

protected:
    Renderer(Device device, RendererEvents events);

    enum class CmdType { Load, SetNext, Play, Pause, Stop, Seek, Volume, Close };
    struct Cmd {
        CmdType type;
        MediaItem item;
        std::optional<MediaItem> next;
        int64_t ms = 0;
        bool flag = false;
    };

    // Ends the thread; every subclass destructor calls it first (the thread calls its overrides). Blocks for as long as
    // a request in flight takes (seconds at worst): owners drop a renderer off the UI thread. After close(), it first
    // lets the thread send what close() asked for (at most `closeMs`).
    void shutdown(int closeMs = 2500);
    // After close(): waits (at most `ms`) for the thread to have handled it and ended.
    void waitClosed(int ms);

    // The worker's side.
    virtual bool doConnect() = 0;   // false = lost (already reported)
    virtual void doCommand(const Cmd& c) = 0;
    virtual int doTick() = 0;       // periodic work; ms until the next tick
    // Waits up to `ms` (returns early when a command comes). Cast reads the socket meanwhile.
    virtual void doWait(int ms);
    bool commandsPending() const;

    void update(const std::function<void(RendererStatus&)>& f);   // changes the status and fires `changed`
    void log(const std::string& line) const;
    void reportLost(const std::string& why);   // once; the thread ends

    Device device_;
    RendererEvents ev_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> closing_{false};   // close() was called
    std::atomic<bool> queuesNext_{false};
    mutable std::mutex acceptMu_;
    std::vector<std::string> accepts_;
    std::string pcmMime_;

private:
    void run();
    void push(Cmd c);

    std::thread thread_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Cmd> queue_;
    bool finished_ = false;               // run() returned (mu_)
    mutable std::mutex statusMu_;
    RendererStatus status_;
    std::atomic<bool> lostReported_{false};
};

// The web player's side channel (Kind::Browser). Thread-safe.
namespace browser {

// How a command reaches the page: the remote device's id and the JSON of one "player" event. Set by the app.
void setSink(std::function<void(const std::string& remoteDevice, const std::string& json)> sink);

struct Report {
    std::string state;        // "loading", "playing", "paused", "idle", "ended" (the item played to its end), "error"
    uint64_t tag = 0;         // the item it is about
    int64_t positionMs = 0;
    int64_t durationMs = 0;   // 0 = unknown
    int volume = -1;          // 0..100, -1 = unknown
    std::string message;      // error
    bool format = false;      // error: the browser can't play the type (MEDIA_ERR_SRC_NOT_SUPPORTED)
};
// A report from the page of the device `deviceId` (Device::id); ignored when no renderer is open for it.
void report(const std::string& deviceId, const Report& r);
// The page came back (a reload): it gets what plays again, at the position now.
void resync(const std::string& deviceId);
// The load command (JSON) the page should be playing when it reports `tag`: "" when that is the current item (or
// nothing plays). A page whose event stream dropped catches up through its reports this way.
std::string pending(const std::string& deviceId, uint64_t tag);
// The page went away (its event stream stayed closed): the renderer is lost.
void gone(const std::string& deviceId);

} // namespace browser

} // namespace st::app::cast
