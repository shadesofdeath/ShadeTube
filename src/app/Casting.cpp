// Cast to device: see Casting.h.
#include "app/Casting.h"

#include "app/AppContext.h"
#include "app/CastDiscovery.h"
#include "app/CastMedia.h"
#include "app/CastNet.h"
#include "app/CastProtocol.h"
#include "app/CastRenderer.h"
#include "app/PlaylistIO.h"
#include "audio/MediaFeed.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "player/Player.h"
#include "ui/Popups.h"
#include "ui/Window.h"

#ifdef _WIN32
#include <windows.h>
#else
#include "core/Env.h"

#include <cstdlib>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <thread>

namespace st::app::cast {

namespace {

constexpr const char* kTag = "cast";
constexpr const char* kUnreachable = "the device could not fetch the media from this PC";

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "audio/webm; codecs=\"opus\"" -> "audio/webm".
std::string baseMime(const std::string& mime) {
    std::string m = lowerAscii(mime.substr(0, mime.find(';')));
    while (!m.empty() && m.back() == ' ') m.pop_back();
    return m;
}

std::string extFor(const std::string& mime) {
    const std::string m = baseMime(mime);
    if (m == "audio/mp4" || m == "audio/x-m4a" || m == "audio/m4a") return "m4a";
    if (m == "audio/webm") return "webm";
    if (m == "audio/mpeg" || m == "audio/mp3") return "mp3";
    if (m == "audio/flac" || m == "audio/x-flac") return "flac";
    if (m == "audio/ogg" || m == "application/ogg") return "ogg";
    if (m == "audio/wav" || m == "audio/x-wav" || m == "audio/wave") return "wav";
    if (m == "audio/l16") return "pcm";
    if (m == "audio/aac") return "aac";
    if (m == "audio/x-ms-wma") return "wma";
    if (m == "image/jpeg") return "jpg";
    if (m == "image/png") return "png";
    return "bin";
}

#ifdef _WIN32
int64_t envInt(const wchar_t* name, int64_t fallback) {
    wchar_t v[32] = {};
    return GetEnvironmentVariableW(name, v, 32) ? _wtoi64(v) : fallback;
}

std::string envString(const wchar_t* name) {
    wchar_t v[2048] = {};
    const DWORD n = GetEnvironmentVariableW(name, v, 2048);
    return n > 0 && n < 2048 ? toUtf8(v) : std::string();
}

uint64_t tickMs() { return GetTickCount64(); }
#else
int64_t envInt(const wchar_t* name, int64_t fallback) {
    const std::string v = envVar(toUtf8(name).c_str());
    return v.empty() ? fallback : std::strtoll(v.c_str(), nullptr, 10);
}

std::string envString(const wchar_t* name) { return envVar(toUtf8(name).c_str()); }

uint64_t tickMs() {   // GetTickCount64's stand-in: a monotonic millisecond clock
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

// ---- served resources ------------------------------------------------------------------------------------------------

class FeedResource final : public Resource {
public:
    explicit FeedResource(std::shared_ptr<audio::MediaFeed> f) : feed_(std::move(f)) {}
    int64_t length() override { return feed_->length(); }
    int64_t read(int64_t offset, uint8_t* dst, size_t size) override { return feed_->read(offset, dst, size); }
    std::string contentType() override { return feed_->contentType(); }
    bool transcoded() const override { return feed_->shape() != audio::MediaFeed::Shape::Original; }
    void cancel() override { feed_->cancel(); }
    const std::shared_ptr<audio::MediaFeed>& feed() const { return feed_; }

private:
    std::shared_ptr<audio::MediaFeed> feed_;
};

// A cover: fetched (http / https) or read (file:///) on the first request, on the server's connection thread.
class CoverResource final : public Resource {
public:
    explicit CoverResource(std::string url) : url_(std::move(url)) {}
    int64_t length() override {
        std::call_once(once_, [this] { load(); });
        return bytes_.empty() ? -1 : static_cast<int64_t>(bytes_.size());
    }
    int64_t read(int64_t offset, uint8_t* dst, size_t size) override {
        if (length() < 0) return -1;
        if (offset >= static_cast<int64_t>(bytes_.size())) return 0;
        const size_t n = std::min(size, bytes_.size() - static_cast<size_t>(offset));
        std::memcpy(dst, bytes_.data() + offset, n);
        return static_cast<int64_t>(n);
    }
    std::string contentType() override { return type_; }

private:
    void load() {
        try {
            if (url_.rfind("file:", 0) == 0) {
                const std::string path = playlistio::pathFromFileUri(url_);
#ifdef _WIN32
                std::ifstream f(toWide(path), std::ios::binary);
#else
                std::ifstream f(path, std::ios::binary);   // UTF-8, as the file system takes it
#endif
                bytes_.assign(std::istreambuf_iterator<char>(f), {});
                if (bytes_.size() > 8u << 20) bytes_.clear();
            } else {
                http::Limits limits;
                limits.maxBytes = 8u << 20;
                limits.timeout = std::chrono::milliseconds(8000);
                limits.accept = [](std::string_view t) { return t.rfind("image/", 0) == 0; };
                auto r = http::getLimited(url_, limits);
                if (r.statusCode >= 200 && r.statusCode < 300) {
                    bytes_ = std::move(r.body);
                    if (auto t = r.header("Content-Type")) type_ = baseMime(*t);
                }
            }
        } catch (const std::exception& e) {
            ST_LOG_DEBUG(kTag, "cover not served: {}", e.what());
            bytes_.clear();
        }
        // The type by its first bytes (a file, or a server that said nothing useful).
        if (bytes_.size() > 4 && static_cast<unsigned char>(bytes_[0]) == 0x89 && bytes_[1] == 'P') type_ = "image/png";
        else if (bytes_.size() > 3 && static_cast<unsigned char>(bytes_[0]) == 0xFF && static_cast<unsigned char>(bytes_[1]) == 0xD8)
            type_ = "image/jpeg";
        else if (bytes_.size() > 12 && bytes_.compare(8, 4, "WEBP") == 0) type_ = "image/webp";
    }

    std::string url_;
    std::once_flag once_;
    std::string bytes_;
    std::string type_ = "image/jpeg";
};

// ---- the player's output while a device is connected -----------------------------------------------------------------

class CastOutput final : public player::RemoteOutput, public std::enable_shared_from_this<CastOutput> {
public:
    CastOutput(Device device, std::shared_ptr<MediaServer> server) : device_(std::move(device)), server_(std::move(server)) {}
    ~CastOutput() override { release(false, false); }

    // UI thread.
    std::function<void()> onConnected;
    std::function<void(const std::string& why)> onLost;
    std::function<void()> onChanged;

    void start() {
        RendererEvents e;
        std::weak_ptr<CastOutput> weak = weak_from_this();
        e.changed = [weak] {
            auto self = weak.lock();
            if (!self || self->changePosted_.exchange(true)) return;
            Dispatcher::post([weak] {
                if (auto s = weak.lock()) {
                    s->changePosted_ = false;
                    s->statusChanged();
                }
            });
        };
        e.ended = [weak](uint64_t tag) {
            Dispatcher::post([weak, tag] {
                if (auto s = weak.lock()) s->ended(tag);
            });
        };
        e.advanced = [weak](uint64_t finished, uint64_t next) {
            Dispatcher::post([weak, finished, next] {
                if (auto s = weak.lock()) s->advanced(finished, next);
            });
        };
        e.failed = [weak](uint64_t tag, const std::string& msg, bool format) {
            Dispatcher::post([weak, tag, msg, format] {
                if (auto s = weak.lock()) s->failed(tag, msg, format);
            });
        };
        e.lost = [weak](const std::string& why) {
            Dispatcher::post([weak, why] {
                if (auto s = weak.lock(); s && s->onLost) s->onLost(why);
            });
        };
        const std::string name = device_.name;
        e.log = [name](const std::string& line) { ST_LOG_INFO(kTag, "{}: {}", name, line); };
        renderer_ = Renderer::create(device_, std::move(e));
        renderer_->connect();
    }

    // Leaves the device (stopPlayback: it stops / its receiver app quits). `wait`: until that was sent (at most ~2.5 s,
    // the exit path); otherwise the threads end on their own.
    void release(bool stopPlayback, bool wait) {
        if (!renderer_ && !server_) return;
        auto r = std::shared_ptr<Renderer>(std::move(renderer_));
        auto srv = std::move(server_);
        if (r) r->close(stopPlayback);
        auto finish = [r, srv]() mutable {
            r.reset();   // joins the renderer's thread once it handled close()
            if (srv) srv->stop();
        };
        if (!wait) {
            std::thread(std::move(finish)).detach();
            return;
        }
        auto done = std::make_shared<std::promise<void>>();
        auto fut = done->get_future();
        std::thread([finish = std::move(finish), done]() mutable {
            finish();
            done->set_value();
        }).detach();
        fut.wait_for(std::chrono::milliseconds(2500));
    }

    const Device& device() const { return device_; }
    bool connected() const { return renderer_ && renderer_->status().connected; }

    // ---- player::RemoteOutput ----
    void setEvents(audio::EngineEvents events) override { ev_ = std::move(events); }

    void open(const audio::StreamSource& source, const catalog::Track& track, int64_t startMs, bool autoplay) override {
        if (!renderer_) return;
        tag_ = source.tag;
        startMs_ = std::max<int64_t>(0, startMs);
        reported_ = {};
        cur_ = Current{source, track, false};
        std::optional<Built> b;
        if (next_ && next_->tag == source.tag) {   // prepared early (preload)
            b = std::move(next_->built);
            next_.reset();
        }
        if (!b) b = build(source, track, false);
        if (!b) return;
        cur_.built = *b;
        if (ev_.onState) ev_.onState(audio::State::Loading, tag_);
        startLoad(*b, startMs_, autoplay);
        retainServed();
    }

    void preload(const audio::StreamSource& source, const catalog::Track& track) override {
        if (!renderer_ || source.live) return;
        auto b = build(source, track, false, true);
        if (!b) return;
        if (b->feed) b->feed->prefetch();   // the download starts now: the device's request finds it under way
        next_ = Next{source.tag, *b};
        retainServed();
        if (b->item.mime.rfind("audio/L16", 0) == 0) return;   // its rate is known once the decoder opened (open())
        if (device_.kind != Kind::Cast) renderer_->setNext(b->item);
    }

    void clearPreload() override {
        if (!next_) return;
        next_.reset();
        retainServed();
        if (renderer_) renderer_->setNext(std::nullopt);
    }

    void play() override {
        if (renderer_) renderer_->play();
    }
    void pause() override {
        if (renderer_) renderer_->pause();
    }
    void stop() override {
        if (renderer_) renderer_->stop();
        tag_ = 0;
        cur_ = {};
        next_.reset();
        retainServed();
    }
    void seek(int64_t ms) override {
        if (renderer_) renderer_->seek(ms);
    }

    void setVolume(float v) override {
        volume_ = std::clamp(v, 0.f, 1.f);
        volumeSetAt_ = tickMs();
        if (renderer_) renderer_->setVolume(static_cast<int>(std::lround(volume_ * 100)));
    }
    float volume() const override {
        // Just set: what was asked (the device confirms with its next status); else what the device says.
        if (tickMs() - volumeSetAt_ < 3000 || !renderer_) return volume_;
        const auto s = renderer_->status();
        return s.volume >= 0 ? s.volume / 100.f : volume_;
    }

    uint64_t currentTag() const override { return tag_; }
    int64_t positionMs() const override {
        if (!renderer_ || !tag_) return 0;
        const auto s = renderer_->status();
        if (s.tag != tag_) return cur_.source.live ? 0 : startMs_;
        return s.positionAt(steadyMs());
    }
    int64_t durationMs() const override {
        if (!renderer_ || !tag_ || cur_.source.live) return 0;
        const auto s = renderer_->status();
        if (s.tag == tag_ && s.durationMs > 0) return s.durationMs;
        return cur_.source.durationMsHint > 0 ? cur_.source.durationMsHint : cur_.track.durationMs;
    }
    audio::AudioEngine::Clock clock() const override {
        audio::AudioEngine::Clock c;
        c.tag = tag_;
        c.posMs = static_cast<double>(positionMs());
        c.atMs = audio::AudioEngine::qpcNowMs();
        c.rate = renderer_ && renderer_->status().tag == tag_ && renderer_->status().state == PlayState::Playing ? 1.0 : 0.0;
        return c;
    }
    bool acceptsWebm() const override { return renderer_ && renderer_->acceptsMime("audio/webm"); }

private:
    struct Built {
        MediaItem item;
        std::shared_ptr<audio::MediaFeed> feed;   // null for a station's own URL
        std::string coverUrl;                     // served by us ("" = none / the device fetches it itself)
    };
    struct Current {
        audio::StreamSource source;
        catalog::Track track;
        bool transcoded = false;
        std::optional<Built> built;
    };
    struct Next {
        uint64_t tag = 0;
        std::optional<Built> built;
    };

    // What the device gets for `s`: the stream itself when it plays that format (or a station's URL), else PCM.
    std::optional<Built> build(const audio::StreamSource& s, const catalog::Track& track, bool transcode, bool quiet = false) {
        Built b;
        b.item.tag = s.tag;
        b.item.live = s.live;
        b.item.meta.title = track.name;
        b.item.meta.artist = track.artistLine();
        b.item.meta.album = track.album.name;
        b.item.meta.durationMs = s.live ? 0 : (s.durationMsHint > 0 ? s.durationMsHint : track.durationMs);
        if (const auto* img = catalog::pickImage(track.album.images, 500)) {
            const std::string& u = img->url;
            const bool web = u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0;
            if ((device_.kind == Kind::Cast || device_.kind == Kind::Browser) && web) {
                b.item.meta.coverUrl = u;   // Cast and the web player fetch pictures from the internet themselves
            } else if (web || u.rfind("file:", 0) == 0) {
                const std::string ext = u.find(".png") != std::string::npos ? "png" : "jpg";
                b.coverUrl = server_->publish(std::make_shared<CoverResource>(u), ext);
                b.item.meta.coverUrl = b.coverUrl;
            }
        }
        if (s.live) {
            const std::string url = s.url;
            const std::string l = lowerAscii(url.substr(0, url.find('?')));
            auto endsWith = [&](const char* e) { return l.size() >= strlen(e) && l.compare(l.size() - strlen(e), strlen(e), e) == 0; };
            const bool playlist = endsWith(".pls") || endsWith(".m3u") || endsWith(".asx") || endsWith(".xspf");
            const bool hls = endsWith(".m3u8");
            if ((url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) || playlist || (hls && device_.kind != Kind::Cast)) {
                if (!quiet && ev_.onError)
                    ev_.onError(audio::ErrorKind::UnsupportedFormat, "this station's stream can't be handed to the device", s.tag);
                return std::nullopt;
            }
            b.item.url = url;
            std::string mime = baseMime(s.mimeType);
            if (hls) mime = "application/x-mpegURL";
            else if (mime.empty()) mime = endsWith(".aac") ? "audio/aac" : endsWith(".ogg") ? "audio/ogg" : "audio/mpeg";
            b.item.mime = mime;
            return b;
        }
        const std::string mime = baseMime(s.mimeType);
        const bool original = !transcode && !mime.empty() && renderer_->acceptsMime(mime);
        const std::string pcm = renderer_->pcmMime();
        const auto shape = original ? audio::MediaFeed::Shape::Original
                           : pcm.rfind("audio/L16", 0) == 0 ? audio::MediaFeed::Shape::L16
                                                            : audio::MediaFeed::Shape::Wav;
        audio::MediaFeed::Source src;
        src.url = s.url;
        src.localPath = s.localPath;
        src.contentLength = s.contentLength;
        src.mimeType = s.mimeType;
        src.durationMsHint = b.item.meta.durationMs;
        src.onComplete = s.onComplete;
        src.userAgent = toWide(s.userAgent);   // podcast episodes: the podcast client's
        b.feed = std::make_shared<audio::MediaFeed>(std::move(src), shape);
        b.item.transcoded = !original;
        b.item.mime = original ? (mime == "audio/x-m4a" ? std::string("audio/mp4") : mime)
                               : shape == audio::MediaFeed::Shape::Wav ? std::string("audio/wav") : std::string("audio/L16");
        b.item.url = server_->publish(std::make_shared<FeedResource>(b.feed), extFor(b.item.mime));
        ST_LOG_INFO(kTag, "\"{}\" served {} ({})", track.name, original ? "as it is" : "decoded", b.item.mime);
        return b;
    }

    // Starts the device on `b`. L16 needs the decoder's rate in its type: the feed opens on a worker first.
    void startLoad(const Built& b, int64_t startMs, bool autoplay) {
        if (b.item.mime != "audio/L16") {
            renderer_->load(b.item, startMs, autoplay);
            return;
        }
        std::weak_ptr<CastOutput> weak = weak_from_this();
        const uint64_t tag = b.item.tag;
        async(
            Priority::High, life_.ref(), [feed = b.feed] { return feed->length() >= 0 ? feed->contentType() : std::string(); },
            [weak, b, startMs, autoplay, tag](Result<std::string> r) {
                auto self = weak.lock();
                if (!self || self->tag_ != tag || !self->renderer_) return;
                if (!r || r->empty()) {
                    self->failed(tag, "the track could not be decoded", false);
                    return;
                }
                MediaItem item = b.item;
                item.mime = *r;
                self->renderer_->load(item, startMs, autoplay);
            });
    }

    // Everything served that is still needed: the current item, the prepared next one, their covers.
    void retainServed() {
        if (!server_) return;
        std::vector<std::string> keep;
        auto add = [&](const std::optional<Built>& b) {
            if (!b) return;
            if (b->feed) keep.push_back(b->item.url);
            if (!b->coverUrl.empty()) keep.push_back(b->coverUrl);
        };
        add(cur_.built);
        if (next_) add(next_->built);
        server_->retainOnly(keep);
    }

    void statusChanged() {
        if (!renderer_) return;
        const auto s = renderer_->status();
        if (s.connected && !connectedSeen_) {
            connectedSeen_ = true;
            if (s.volume >= 0) volume_ = s.volume / 100.f;
            if (onConnected) onConnected();
        }
        if (tag_ && s.tag == tag_) {
            std::optional<audio::State> st;
            switch (s.state) {
            case PlayState::Loading: st = audio::State::Loading; break;
            case PlayState::Playing: st = audio::State::Playing; break;
            case PlayState::Paused: st = audio::State::Paused; break;
            default: break;
            }
            if (st && (reported_.tag != tag_ || reported_.state != *st)) {
                reported_ = {tag_, *st};
                if (ev_.onState) ev_.onState(*st, tag_);
            }
        }
        if (onChanged) onChanged();
    }

    void ended(uint64_t tag) {
        if (tag != tag_ || !ev_.onEnded) return;
        reported_ = {tag_, audio::State::Ended};
        ev_.onEnded(tag, 0);
    }

    void advanced(uint64_t finished, uint64_t next) {
        if (finished != tag_ || !next_ || next_->tag != next) return;
        tag_ = next;
        startMs_ = 0;
        reported_ = {next, audio::State::Playing};
        Current c;
        c.built = std::move(next_->built);
        cur_ = std::move(c);
        next_.reset();
        retainServed();
        if (ev_.onEnded) ev_.onEnded(finished, next);
    }

    void failed(uint64_t tag, const std::string& message, bool format) {
        if (tag != tag_ || !renderer_) return;
        ST_LOG_WARN(kTag, "{} could not play the item: {}", device_.name, message);
        // Our own download failed under it (an expired stream URL): the player resolves the song again.
        const bool network = cur_.built && cur_.built->feed && (cur_.built->feed->expired() || cur_.built->feed->failed());
        if (network) {
            if (ev_.onError) ev_.onError(audio::ErrorKind::Network, message, tag);
            return;
        }
        // The device refused the format (DLNA's 714 comes before any fetch): once more as PCM.
        if (format && !cur_.transcoded && !cur_.source.live && cur_.built && !cur_.built->item.transcoded) {
            cur_.transcoded = true;
            auto b = build(cur_.source, cur_.track, true);
            if (b) {
                ST_LOG_INFO(kTag, "trying again decoded ({})", b->item.mime);
                cur_.built = *b;
                retainServed();
                startLoad(*b, startMs_, true);
                return;
            }
        }
        // Still nothing ever fetched from the media server: Windows Firewall (or a network that keeps devices apart)
        // blocks it, and every next song would fail the same way. The device is left: back to this PC, paused, with
        // the firewall hint.
        if (device_.kind != Kind::Browser && cur_.built && cur_.built->feed && server_ && server_->acceptedConnections() == 0) {
            ST_LOG_WARN(kTag, "{} never fetched anything from {}:{}", device_.name, server_->host(), server_->port());
            if (onLost) onLost(kUnreachable);
            return;
        }
        if (ev_.onError) ev_.onError(format ? audio::ErrorKind::UnsupportedFormat : audio::ErrorKind::Other, message, tag);
    }

    Device device_;
    std::shared_ptr<MediaServer> server_;
    std::unique_ptr<Renderer> renderer_;
    audio::EngineEvents ev_;
    std::atomic<bool> changePosted_{false};
    bool connectedSeen_ = false;
    uint64_t tag_ = 0;
    int64_t startMs_ = 0;
    struct Reported {
        uint64_t tag = 0;
        audio::State state = audio::State::Idle;
    } reported_;
    Current cur_;
    std::optional<Next> next_;
    float volume_ = 0.5f;
    uint64_t volumeSetAt_ = 0;
    Lifetime life_;
};

// ---- state (UI thread) -----------------------------------------------------------------------------------------------

struct State {
    std::vector<Device> devices;   // found (merged by id), the remembered one first
    bool scanning = false;
    uint64_t scannedAt = 0;        // GetTickCount64() of the last finished search
    Link link = Link::Off;
    std::optional<Device> device;  // connecting / connected
    std::shared_ptr<CastOutput> output;
    ui::Menu* picker = nullptr;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    Lifetime life;
};
State g;

// The web player's media server, for the phone remote's /media/... route (any thread).
std::mutex g_webMediaMu;
std::weak_ptr<MediaServer> g_webMedia;

std::string webId(const std::string& remoteDevice, const std::string& tab) { return "web:" + remoteDevice + "/" + tab; }

void notify() {
    std::erase_if(g.listeners, [](const auto& l) { return l.first.expired(); });
    const auto listeners = g.listeners;
    for (const auto& [ref, fn] : listeners)
        if (!ref.expired()) fn();
    if (auto* p = ctx().player; p && p->onChanged) p->onChanged();   // the player bar / Now Playing show the device
    if (auto* w = ctx().window) w->invalidate();                     // and Now Playing's title bar
}

std::string kindKey(Kind k) { return k == Kind::Cast ? "cast" : k == Kind::Sonos ? "sonos" : "dlna"; }

std::string iconFor(const Device& d) { return d.kind == Kind::Browser ? "laptop" : d.look == Look::Tv ? "tv" : "speaker"; }

// The remembered device, from the settings (connectable before a search found it).
std::optional<Device> remembered() {
    const auto& s = Settings::get();
    if (s.castDevice.empty() || s.castDeviceAddress.empty()) return std::nullopt;
    Device d;
    d.id = s.castDevice;
    d.name = s.castDeviceName.empty() ? s.castDeviceAddress : s.castDeviceName;
    d.kind = s.castDeviceKind == "cast" ? Kind::Cast : s.castDeviceKind == "sonos" ? Kind::Sonos : Kind::Dlna;
    d.look = d.kind == Kind::Sonos ? Look::Speaker : Look::Tv;
    if (d.kind == Kind::Cast) {
        const std::string& a = s.castDeviceAddress;
        const size_t colon = a.rfind(':');
        d.ip = a.substr(0, colon);
        d.port = colon == std::string::npos ? kCastPort : static_cast<uint16_t>(std::atoi(a.c_str() + colon + 1));
    } else {
        d.location = s.castDeviceAddress;
        uint16_t port = 0;
        std::string path;
        splitHttpUrl(d.location, d.ip, port, path);
    }
    return d;
}

void remember(const Device& d) {
    auto& s = Settings::get();
    s.castDevice = d.id;
    s.castDeviceName = d.name;
    s.castDeviceKind = kindKey(d.kind);
    s.castDeviceAddress = d.kind == Kind::Cast ? d.ip + ":" + std::to_string(d.port ? d.port : kCastPort) : d.location;
    s.markDirty();
}

void merge(const Device& d) {
    auto it = std::find_if(g.devices.begin(), g.devices.end(), [&](const Device& x) { return x.id == d.id; });
    if (it != g.devices.end()) *it = d;
    else g.devices.push_back(d);
    // The remembered device first, then by name.
    const std::string last = Settings::get().castDevice;
    std::stable_sort(g.devices.begin(), g.devices.end(), [&](const Device& a, const Device& b) {
        if ((a.id == last) != (b.id == last)) return a.id == last;
        return a.name < b.name;
    });
}

// SHADETUBE_CAST_DEVICES: "dlna:<url>;cast:<ip>[:port][=Name]" (dev / tests: these devices and nothing else).
std::optional<std::vector<std::string>> fixedDevices() {
    const std::string spec = envString(L"SHADETUBE_CAST_DEVICES");
    if (spec.empty()) return std::nullopt;
    std::vector<std::string> out;
    for (size_t start = 0; start <= spec.size();) {
        const size_t end = std::min(spec.find(';', start), spec.size());
        if (end > start) out.push_back(spec.substr(start, end - start));
        start = end + 1;
    }
    return out;
}

std::vector<Device> findDevices(const std::function<void(const Device&)>& onDevice) {
    if (auto fixed = fixedDevices()) {
        std::vector<Device> out;
        for (const auto& entry : *fixed) {
            if (entry.rfind("dlna:", 0) == 0) {
                std::string err;
                if (auto d = describe(entry.substr(5), &err)) {
                    onDevice(*d);
                    out.push_back(*d);
                } else {
                    ST_LOG_WARN(kTag, "{}: {}", entry, err);
                }
            } else if (entry.rfind("cast:", 0) == 0) {
                std::string rest = entry.substr(5), name;
                if (const size_t eq = rest.find('='); eq != std::string::npos) {
                    name = rest.substr(eq + 1);
                    rest.resize(eq);
                }
                Device d;
                d.kind = Kind::Cast;
                d.look = Look::Speaker;
                const size_t colon = rest.rfind(':');
                d.ip = rest.substr(0, colon);
                d.port = colon == std::string::npos ? kCastPort : static_cast<uint16_t>(std::atoi(rest.c_str() + colon + 1));
                d.id = "cast:" + d.ip + ":" + std::to_string(d.port);
                d.name = name.empty() ? "Chromecast " + d.ip : name;
                d.model = "Chromecast";
                d.manufacturer = "Google";
                onDevice(d);
                out.push_back(d);
            }
        }
        return out;
    }
    ScanOptions o;
    o.durationMs = static_cast<int>(envInt(L"SHADETUBE_CAST_SCAN_MS", 3000));
    return discover(o, onDevice);
}

void refreshPicker();

void connectTo(Device d);

// Back to this PC: what played continues here (keepPlaying), the device stops.
void leaveDevice(bool keepPlaying, bool stopDevice) {
    auto out = std::move(g.output);
    g.link = Link::Off;
    g.device.reset();
    if (!out) return;
    if (auto* p = ctx().player; p && p->remoteOutput() == out.get()) p->setRemoteOutput(nullptr, keepPlaying);
    out->release(stopDevice, false);
}

void lost(const std::shared_ptr<CastOutput>& out, const std::string& why) {
    if (g.output != out) return;
    const bool wasConnected = g.link == Link::Connected;
    const std::wstring name = toWide(out->device().name);
    ST_LOG_WARN(kTag, "{}: {}", out->device().name, why);
    const bool unreachable = why == kUnreachable;   // the device answers, but can't fetch from this PC: it stops too
    leaveDevice(false, unreachable);
    if (unreachable)
#ifdef _WIN32
        toast(i18n::format(tr(L"{} şarkıyı bu bilgisayardan alamadı: Windows Güvenlik Duvarı'nda ShadeTube'a izin ver"), {name}),
              true, true);
#else
        toast(i18n::format(tr(L"{} şarkıyı bu bilgisayardan alamadı: bir güvenlik duvarı açıksa ShadeTube'a izin ver"), {name}),
              true, true);
#endif
    else
        toast(wasConnected ? i18n::format(tr(L"Cihaz bağlantısı kesildi: {} — bu bilgisayarda duraklatıldı"), {name})
                           : i18n::format(tr(L"Cihaza bağlanılamadı: {}"), {name}),
              true);
    notify();
    refreshPicker();
}

void connectTo(Device d) {
    if (g.device && g.device->id == d.id && g.output) return;
    if (g.output) leaveDevice(true, true);   // another device: the old one stops, playback comes here first
    // A remembered UPnP device found by its description URL: its control URLs first.
    if (d.kind != Kind::Cast && d.kind != Kind::Browser && d.avTransportUrl.empty()) {
        g.link = Link::Connecting;
        g.device = d;
        notify();
        async(
            Priority::High, g.life.ref(), [location = d.location] {
                std::string err;
                auto found = describe(location, &err);
                if (!found) throw std::runtime_error(err);
                return *found;
            },
            [id = d.id, name = d.name](Result<Device> r) {
                if (!g.device || g.device->id != id || g.output) return;
                g.link = Link::Off;
                g.device.reset();
                if (!r) {
                    toast(i18n::format(tr(L"Cihaza bağlanılamadı: {}"), {toWide(name)}), true);
                    notify();
                    return;
                }
                connectTo(*r);
            });
        return;
    }
    // The web player's media goes through the phone remote's /media/... route: this server only keeps the items
    // (on loopback, nothing reaches it from the network).
    std::string bind = d.kind == Kind::Browser ? std::string("127.0.0.1") : envString(L"SHADETUBE_CAST_BIND");
    if (bind.empty()) bind = localAddressFor(d.ip);
    if (bind.empty()) {
        toast(i18n::format(tr(L"Bu cihaza ağdan ulaşılamıyor: {}"), {toWide(d.name)}), true);
        return;
    }
    auto server = std::make_shared<MediaServer>();
    std::string err;
    if (!server->start(bind, 0, {}, &err)) {
        ST_LOG_WARN(kTag, "media server: {}", err);
        toast(tr(L"Medya sunucusu başlatılamadı"), true);
        return;
    }
    server->onRequest = [](const MediaServer::Request& r) {
        ST_LOG_DEBUG(kTag, "{} {} {} {} -> {} ({} bytes)", r.peer, r.method, r.path.substr(r.path.rfind('/')), r.range, r.status, r.bytes);
    };
    ST_LOG_INFO(kTag, "connecting to {} ({} {}, {}), media at {}:{}", d.name, kindName(d.kind), d.model, d.ip, server->host(), server->port());
    auto out = std::make_shared<CastOutput>(d, server);
    g.output = out;
    if (d.kind == Kind::Browser) {
        std::lock_guard lock(g_webMediaMu);
        g_webMedia = server;
    }
    g.device = d;
    g.link = Link::Connecting;
    std::weak_ptr<CastOutput> weak = out;
    out->onConnected = [weak] {
        auto o = weak.lock();
        if (!o || g.output != o) return;
        g.link = Link::Connected;
        if (o->device().kind != Kind::Browser) remember(o->device());   // a browser tab doesn't come back
        ST_LOG_INFO(kTag, "connected to {}", o->device().name);
        if (auto* p = ctx().player) p->setRemoteOutput(o, true);
        toast(i18n::format(tr(L"Cihazda çalıyor: {}"), {toWide(o->device().name)}));
        notify();
        refreshPicker();
    };
    out->onLost = [weak](const std::string& why) {
        if (auto o = weak.lock()) lost(o, why);
    };
    out->onChanged = [weak] {
        auto o = weak.lock();
        if (o && g.output == o)
            if (auto* p = ctx().player; p && p->onChanged) p->onChanged();   // the volume knob follows the device
    };
    out->start();
    notify();
    refreshPicker();
}

// ---- the picker --------------------------------------------------------------------------------------------------------

std::vector<ui::MenuItem> pickerItems() {
    std::vector<ui::MenuItem> items;
    {
        ui::MenuItem here{tr(L"Bu bilgisayar"), "laptop", {}, [] { playHere(); }};
        here.checked = g.link == Link::Off;
        items.push_back(std::move(here));
    }
    items.push_back(ui::MenuItem::sep());
    std::vector<Device> list = g.devices;
    if (auto r = remembered(); r && std::none_of(list.begin(), list.end(), [&](const Device& d) { return d.id == r->id; }))
        list.insert(list.begin(), *r);
    if (g.device && std::none_of(list.begin(), list.end(), [&](const Device& d) { return d.id == g.device->id; }))
        list.insert(list.begin(), *g.device);
    for (const auto& d : list) {
        const bool current = g.device && g.device->id == d.id;
        ui::MenuItem it{toWide(d.name), iconFor(d),
                        current && g.link == Link::Connecting ? std::wstring(tr(L"Bağlanıyor…")) : toWide(kindName(d.kind)),
                        [d] { connectTo(d); }};
        it.checked = current && g.link == Link::Connected;
        if (!d.model.empty() && d.model != d.name) it.tooltip = toWide(d.manufacturer.empty() ? d.model : d.manufacturer + " " + d.model);
        items.push_back(std::move(it));
    }
    if (list.empty()) {
        ui::MenuItem none{g.scanning ? std::wstring(tr(L"Cihazlar aranıyor…")) : std::wstring(tr(L"Cihaz bulunamadı")), "", {}, {}};
        none.enabled = false;
        if (!g.scanning) none.tooltip = tr(L"Aynı ağdaki Chromecast, DLNA ve Sonos cihazları burada listelenir");
        items.push_back(std::move(none));
    }
    items.push_back(ui::MenuItem::sep());
    ui::MenuItem again{g.scanning && !list.empty() ? std::wstring(tr(L"Cihazlar aranıyor…")) : std::wstring(tr(L"Yeniden ara")), "refresh", {},
                       [] { scan(); }};
    again.keepOpen = true;
    again.enabled = !g.scanning;
    items.push_back(std::move(again));
    return items;
}

void refreshPicker() {
    if (g.picker) g.picker->replaceItems(pickerItems());
}

// SHADETUBE_CAST_DEMO steps (dev).
struct DemoStep {
    std::string name, arg;
};
std::vector<DemoStep> g_demo;
#ifdef _WIN32
std::map<UINT_PTR, size_t> g_demoTimers;
#endif

void runDemo(const DemoStep& s) {
    ST_LOG_INFO(kTag, "demo: {} {}", s.name, s.arg);
    auto* p = ctx().player;
    if (s.name == "picker") {
        if (auto* w = ctx().window) showPicker(w, {w->clientRect().w - 300, w->clientRect().h - 96});
    } else if (s.name == "scan") {
        scan();
    } else if (s.name == "connect") {
        std::optional<Device> pick;
        const bool index = !s.arg.empty() && std::all_of(s.arg.begin(), s.arg.end(), ::isdigit);
        for (size_t i = 0; i < g.devices.size() && !pick; ++i)
            if ((index && i == static_cast<size_t>(std::atoi(s.arg.c_str()))) || (!index && g.devices[i].name == s.arg)) pick = g.devices[i];
        if (!pick && !index && s.arg.empty() && !g.devices.empty()) pick = g.devices.front();
        if (pick) connectTo(*pick);
        else ST_LOG_WARN(kTag, "demo: no device {}", s.arg);
    } else if (s.name == "local") {
        playHere();
    } else if (s.name == "quit") {
        if (ctx().quitApp) ctx().quitApp();
    } else if (p && s.name == "play") {
        p->play();
    } else if (p && s.name == "pause") {
        p->pause();
    } else if (p && s.name == "next") {
        p->next();
    } else if (p && s.name == "seek") {
        p->seek(std::atoll(s.arg.c_str()));
    } else if (p && s.name == "volume") {
        p->setVolume(std::atoi(s.arg.c_str()) / 100.f);
    } else if (p && s.name == "status") {
        ST_LOG_INFO(kTag, "demo status: player {} at {} / {} ms, volume {:.2f}, link {}", static_cast<int>(p->status()), p->positionMs(),
                    p->durationMs(), p->volume(), static_cast<int>(g.link));
    }
}

#ifdef _WIN32
void CALLBACK demoTick(HWND, UINT, UINT_PTR id, DWORD) {
    KillTimer(nullptr, id);
    const auto it = g_demoTimers.find(id);
    if (it == g_demoTimers.end()) return;
    const size_t index = it->second;
    g_demoTimers.erase(it);
    if (index < g_demo.size()) runDemo(g_demo[index]);
}
#endif

void scheduleDemo() {
    const std::string all = envString(L"SHADETUBE_CAST_DEMO");
    for (size_t start = 0; start < all.size();) {
        const size_t end = std::min(all.find(';', start), all.size());
        const std::string step = all.substr(start, end - start);
        start = end + 1;
        const size_t at = step.find('@');
        if (at == std::string::npos) continue;
        const size_t eq = step.find('=', at);
        const int ms = std::atoi(step.substr(at + 1, eq == std::string::npos ? std::string::npos : eq - at - 1).c_str());
        g_demo.push_back({step.substr(0, at), eq == std::string::npos ? std::string() : step.substr(eq + 1)});
#ifdef _WIN32
        if (const UINT_PTR id = SetTimer(nullptr, 0, static_cast<UINT>(std::max(1, ms)), demoTick)) g_demoTimers[id] = g_demo.size() - 1;
#else
        const size_t index = g_demo.size() - 1;
        Dispatcher::postDelayed(std::chrono::milliseconds(std::max(1, ms)), [index] {
            if (index < g_demo.size()) runDemo(g_demo[index]);
        });
#endif
    }
    if (!g_demo.empty()) ST_LOG_INFO(kTag, "demo: {} steps", g_demo.size());
}

} // namespace

// ---- public ------------------------------------------------------------------------------------------------------------

Link link() { return g.link; }
bool active() { return g.link != Link::Off; }
std::wstring deviceName() { return g.device ? toWide(g.device->name) : std::wstring(); }
std::string deviceIcon() { return g.device ? iconFor(*g.device) : std::string("cast"); }

std::wstring pillLabel() {
    if (!g.device) return {};
    return g.link == Link::Connecting ? std::wstring(tr(L"Bağlanıyor…")) : toWide(g.device->name);
}

std::wstring tooltip() {
    if (!g.device) return tr(L"Cihazda çal");
    return g.link == Link::Connecting ? i18n::format(tr(L"Bağlanıyor: {}"), {toWide(g.device->name)})
                                      : i18n::format(tr(L"Cihazda çalıyor: {}"), {toWide(g.device->name)});
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { g.listeners.emplace_back(std::move(owner), std::move(fn)); }

void scan() {
    if (g.scanning) return;
    g.scanning = true;
    refreshPicker();
    notify();
    async(
        Priority::Low, g.life.ref(),
        [] {
            return findDevices([](const Device& d) {
                Dispatcher::post([d] {
                    merge(d);
                    refreshPicker();
                });
            });
        },
        [](Result<std::vector<Device>> r) {
            g.scanning = false;
            g.scannedAt = tickMs();
            if (r) {
                for (const auto& d : *r) merge(d);
                ST_LOG_INFO(kTag, "search: {} device(s)", r->size());
                for (const auto& d : *r)
                    ST_LOG_INFO(kTag, "  {} [{}] {} {} at {}:{}", d.name, kindName(d.kind), d.manufacturer, d.model, d.ip, d.port);
            } else {
                ST_LOG_WARN(kTag, "search failed: {}", r.errorMessage());
            }
            refreshPicker();
            notify();
        });
}

void showPicker(ui::Window* window, gfx::Point anchor) {
    if (!window) return;
    if (!g.scanning && (g.scannedAt == 0 || tickMs() - g.scannedAt > 30'000)) scan();
    if (g.picker) g.picker->close();
    g.picker = ui::Menu::openCustom(window, anchor, pickerItems());
    if (g.picker) {
        ui::Menu* self = g.picker;
        g.picker->onClosed = [self] {
            if (g.picker == self) g.picker = nullptr;
        };
    }
}

void playHere() {
    if (!g.output && !g.device) return;
    const std::wstring name = deviceName();
    ST_LOG_INFO(kTag, "back to this PC from {}", toUtf8(name));
    leaveDevice(true, true);
    toast(tr(L"Bu bilgisayarda çalıyor"));
    notify();
    refreshPicker();
}

void useWebPlayer(const std::string& remoteDevice, const std::string& tab, const std::string& name, std::vector<std::string> accepts) {
    const std::string id = webId(remoteDevice, tab);
    if (g.device && g.device->id == id && g.output) {   // the same tab again (a reload): what plays, where it is
        browser::resync(id);
        return;
    }
    Device d;
    d.id = id;
    d.kind = Kind::Browser;
    d.look = Look::Speaker;
    d.name = name.empty() ? std::string("Web") : name;
    d.remoteDevice = remoteDevice;
    d.tab = tab;
    d.accepts = std::move(accepts);
    ST_LOG_INFO(kTag, "web player: {} ({} types)", d.name, d.accepts.size());
    connectTo(d);
}

void leaveWebPlayer(const std::string& remoteDevice, const std::string& tab) {
    if (!g.device || g.device->id != webId(remoteDevice, tab)) return;
    ST_LOG_INFO(kTag, "web player turned off: back to this PC, paused");
    leaveDevice(false, false);   // paused here: turning the web player off at work must not start the speakers at home
    notify();
    refreshPicker();
}

void webPlayerReport(const std::string& remoteDevice, const std::string& tab, const WebPlayerReport& r) {
    browser::Report b;
    b.state = r.state;
    b.tag = r.tag;
    b.positionMs = r.positionMs;
    b.durationMs = r.durationMs;
    b.volume = r.volume;
    b.message = r.message;
    b.format = r.format;
    browser::report(webId(remoteDevice, tab), b);
}

void webPlayerGone(const std::string& remoteDevice) {
    if (g.device && g.device->kind == Kind::Browser && g.device->remoteDevice == remoteDevice) browser::gone(g.device->id);
}

std::string webPlayerTab() { return g.device && g.device->kind == Kind::Browser && g.output ? g.device->tab : std::string(); }

std::shared_ptr<Resource> webPlayerMedia(const std::string& path) {
    std::shared_ptr<MediaServer> server;
    {
        std::lock_guard lock(g_webMediaMu);
        server = g_webMedia.lock();
    }
    return server ? server->resource(path) : nullptr;
}

std::vector<PaletteCommand> paletteCommands() {
    std::vector<PaletteCommand> out;
    out.push_back({"cast:pick", tr(L"Cihazda çal…"), "cast", [] {
                       if (auto* w = ctx().window) showPicker(w, {w->clientRect().w - 300, w->clientRect().h - 96});
                   }});
    if (active()) out.push_back({"cast:here", tr(L"Bu bilgisayarda çal"), "laptop", [] { playHere(); }});
    std::vector<Device> list = g.devices;
    if (auto r = remembered(); r && std::none_of(list.begin(), list.end(), [&](const Device& d) { return d.id == r->id; }))
        list.insert(list.begin(), *r);
    for (const auto& d : list) {
        if (g.device && g.device->id == d.id) continue;
        out.push_back({"cast:" + d.id, i18n::format(tr(L"Cihazda çal: {}"), {toWide(d.name)}), iconFor(d), [d] { connectTo(d); }});
    }
    return out;
}

} // namespace st::app::cast

namespace st::app {

void initCast() {
    using namespace cast;
    // Leaving the app stops the device (the media it plays comes from this PC).
    ctx().persistHooks.push_back([] {
        if (!g.output) return;
        ST_LOG_INFO(kTag, "exit: stopping {}", g.output->device().name);
        auto out = g.output;
        out->release(true, true);
    });
    scheduleDemo();
}

} // namespace st::app
