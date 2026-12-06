#include "app/CastRenderer.h"

#include "app/CastNet.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>

namespace st::app::cast {

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

int64_t RendererStatus::positionAt(int64_t nowMs) const {
    if (state != PlayState::Playing) return positionMs;
    int64_t p = positionMs + std::clamp<int64_t>(nowMs - sampledMs, 0, 10'000);
    if (durationMs > 0) p = std::min(p, durationMs);
    return p;
}

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "/<token>/<n>.<ext>" of one of our URLs.
std::string pathOf(const std::string& url) {
    const size_t scheme = url.find("://");
    const size_t p = url.find('/', scheme == std::string::npos ? 0 : scheme + 3);
    return p == std::string::npos ? std::string() : url.substr(p);
}

// "host:port" of an http URL.
std::string authorityOf(const std::string& url) {
    const size_t scheme = url.find("://");
    const size_t a = scheme == std::string::npos ? 0 : scheme + 3;
    const size_t p = url.find('/', a);
    return url.substr(a, p == std::string::npos ? std::string::npos : p - a);
}

// A device's TrackURI names our item (renderers may escape it, add a query, change the host's case).
bool uriNames(const std::string& reported, const std::string& ours) {
    if (reported.empty() || ours.empty()) return false;
    const std::string r = lower(xml::decodeEntities(reported));
    const std::string path = lower(pathOf(ours));
    return !path.empty() && r.find(path) != std::string::npos;
}

} // namespace

// ---- Renderer --------------------------------------------------------------------------------------------------------

Renderer::Renderer(Device device, RendererEvents events) : device_(std::move(device)), ev_(std::move(events)) {}

Renderer::~Renderer() { shutdown(); }

void Renderer::shutdown(int closeMs) {
    if (closing_) waitClosed(closeMs);
    quit_ = true;
    cv_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

void Renderer::waitClosed(int ms) {
    if (!thread_.joinable() || thread_.get_id() == std::this_thread::get_id()) return;
    std::unique_lock lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(ms), [this] { return finished_; });
}

void Renderer::connect() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { run(); });
}

void Renderer::push(Cmd c) {
    {
        std::lock_guard lock(mu_);
        // A newer seek / volume / next replaces one still waiting; a load drops everything before it but a close.
        if (c.type == CmdType::Seek || c.type == CmdType::Volume || c.type == CmdType::SetNext) {
            std::erase_if(queue_, [&](const Cmd& q) { return q.type == c.type; });
        } else if (c.type == CmdType::Load) {
            std::erase_if(queue_, [](const Cmd& q) { return q.type != CmdType::Close && q.type != CmdType::Volume; });
        }
        queue_.push_back(std::move(c));
    }
    cv_.notify_all();
}

void Renderer::load(MediaItem item, int64_t startMs, bool autoplay) {
    Cmd c{CmdType::Load};
    c.item = std::move(item);
    c.ms = startMs;
    c.flag = autoplay;
    push(std::move(c));
}

void Renderer::setNext(std::optional<MediaItem> item) {
    Cmd c{CmdType::SetNext};
    c.next = std::move(item);
    push(std::move(c));
}

void Renderer::play() { push(Cmd{CmdType::Play}); }
void Renderer::pause() { push(Cmd{CmdType::Pause}); }
void Renderer::stop() { push(Cmd{CmdType::Stop}); }

void Renderer::seek(int64_t ms) {
    Cmd c{CmdType::Seek};
    c.ms = std::max<int64_t>(0, ms);
    push(std::move(c));
}

void Renderer::setVolume(int percent) {
    Cmd c{CmdType::Volume};
    c.ms = std::clamp(percent, 0, 100);
    push(std::move(c));
}

void Renderer::close(bool stopPlayback) {
    closing_ = true;
    Cmd c{CmdType::Close};
    c.flag = stopPlayback;
    push(std::move(c));
}

RendererStatus Renderer::status() const {
    std::lock_guard lock(statusMu_);
    return status_;
}

std::vector<std::string> Renderer::accepts() const {
    std::lock_guard lock(acceptMu_);
    return accepts_;
}

bool Renderer::acceptsMime(const std::string& mime) const {
    std::lock_guard lock(acceptMu_);
    if (accepts_.empty()) {   // not told: what every DLNA renderer plays
        const std::string m = lower(mime);
        return m == "audio/mpeg" || m == "audio/mp3";
    }
    return sinkAccepts(accepts_, mime);
}

std::string Renderer::pcmMime() const {
    std::lock_guard lock(acceptMu_);
    return pcmMime_.empty() ? std::string("audio/wav") : pcmMime_;
}

bool Renderer::commandsPending() const {
    std::lock_guard lock(mu_);
    return !queue_.empty();
}

void Renderer::update(const std::function<void(RendererStatus&)>& f) {
    {
        std::lock_guard lock(statusMu_);
        f(status_);
    }
    if (ev_.changed) ev_.changed();
}

void Renderer::log(const std::string& line) const {
    if (ev_.log) ev_.log(line);
}

void Renderer::reportLost(const std::string& why) {
    const bool leaving = quit_.exchange(true);   // close() / the destructor: not a loss
    if (leaving || lostReported_.exchange(true)) return;
    update([](RendererStatus& s) { s.connected = false; });
    log("lost: " + why);
    if (ev_.lost) ev_.lost(why);
}

void Renderer::doWait(int ms) {
    std::unique_lock lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(std::max(1, ms)), [this] { return !queue_.empty() || quit_.load(); });
}

void Renderer::run() {
    struct Finished {   // whichever way run() ends: waitClosed() returns
        Renderer* r;
        ~Finished() {
            {
                std::lock_guard lock(r->mu_);
                r->finished_ = true;
            }
            r->cv_.notify_all();
        }
    } finished{this};
    WinsockScope wsa;
    if (!doConnect()) {
        reportLost("connect failed");
        return;
    }
    update([](RendererStatus& s) { s.connected = true; });
    while (!quit_) {
        for (;;) {
            Cmd c{CmdType::Play};
            {
                std::lock_guard lock(mu_);
                if (queue_.empty()) break;
                c = std::move(queue_.front());
                queue_.pop_front();
            }
            doCommand(c);
            if (c.type == CmdType::Close) {
                quit_ = true;
                update([](RendererStatus& s) { s.connected = false; });
            }
            if (quit_) break;
        }
        if (quit_) break;
        const int wait = doTick();
        if (quit_) break;
        doWait(wait);
    }
}

// ---- UPnP ------------------------------------------------------------------------------------------------------------

namespace {

class UpnpRenderer final : public Renderer {
public:
    UpnpRenderer(Device d, RendererEvents e) : Renderer(std::move(d), std::move(e)) {}
    ~UpnpRenderer() override { shutdown(); }

private:
    std::optional<MediaItem> cur_, next_;
    std::string nextSent_;
    bool wantPlay_ = false;
    bool sawPlaying_ = false;
    bool ended_ = false;
    int64_t pendingSeek_ = -1;
    int64_t loadAt_ = 0, ignoreStopUntil_ = 0, lastPlayRetry_ = 0;
    int64_t nextPoll_ = 0, nextVolumePoll_ = 0;
    int64_t lastPos_ = 0, dur_ = 0;
    int64_t playingSince_ = 0;   // steadyMs() when lastPos_ was sampled with the device playing (0: it wasn't)
    int nextSupport_ = -1;   // SetNextAVTransportURI: -1 unknown, 0 refused, 1 works
    int noAnswer_ = 0;
    PlayState shown_ = PlayState::Idle;

    SoapAnswer soap(const std::string& url, const char* service, const char* action,
                    std::vector<std::pair<std::string, std::string>> args, int timeoutMs = 4000) {
        SoapAnswer a;
        if (url.empty()) {
            a.fault = "no control URL";
            return a;
        }
        const std::string body = soapEnvelope(service, action, args);
        const HttpResult r = httpRequest("POST", url,
                                         {{"Content-Type", "text/xml; charset=\"utf-8\""},
                                          {"SOAPACTION", "\"" + std::string(service) + "#" + action + "\""},
                                          {"User-Agent", "ShadeTube UPnP/1.0 DLNADOC/1.50"}},
                                         body, timeoutMs, 256 * 1024);
        if (r.status == 0) {
            ++noAnswer_;
            a.fault = r.error.empty() ? "no answer" : r.error;
            log(std::string(action) + ": " + a.fault);
            return a;
        }
        noAnswer_ = 0;
        a = parseSoapAnswer(r.body, action);
        if (!a.ok) {
            if (a.fault.empty()) a.fault = "HTTP " + std::to_string(r.status);
            log(std::string(action) + " failed: " + std::to_string(a.upnpError) + " " + a.fault);
        }
        return a;
    }
    SoapAnswer av(const char* action, std::vector<std::pair<std::string, std::string>> args = {}) {
        args.insert(args.begin(), {"InstanceID", "0"});
        return soap(device_.avTransportUrl, kAvTransport, action, std::move(args));
    }
    SoapAnswer rc(const char* action, std::vector<std::pair<std::string, std::string>> args = {}) {
        args.insert(args.begin(), {"InstanceID", "0"});
        args.insert(args.begin() + 1, {"Channel", "Master"});
        return soap(device_.renderingControlUrl, kRenderingControl, action, std::move(args));
    }

    void show(PlayState s) {
        if (s == shown_) return;
        shown_ = s;
        update([&](RendererStatus& st) { st.state = s; });
    }
    void quickPoll() { nextPoll_ = steadyMs() + 200; }

    bool doConnect() override {
        if (device_.avTransportUrl.empty()) {
            reportLost("no AVTransport service");
            return false;
        }
        const SoapAnswer info = av("GetTransportInfo");
        if (!info.ok && noAnswer_ > 0) {
            reportLost("the device does not answer");
            return false;
        }
        std::vector<std::string> sink;
        if (!device_.connectionManagerUrl.empty()) {
            const SoapAnswer p = soap(device_.connectionManagerUrl, kConnectionManager, "GetProtocolInfo", {});
            if (p.ok) sink = sinkMimes(p.value("Sink"));
        }
        {
            std::lock_guard lock(acceptMu_);
            accepts_ = sink;
            const bool wav = sinkAccepts(sink, "audio/wav");
            const bool l16 = std::find(sink.begin(), sink.end(), "audio/l16") != sink.end();
            pcmMime_ = wav || !l16 ? "audio/wav" : "audio/L16";
        }
        log("connected: " + std::to_string(sink.size()) + " sink types, state " + info.value("CurrentTransportState"));
        pollVolume();
        return true;
    }

    void pollVolume() {
        nextVolumePoll_ = steadyMs() + 5000;
        if (device_.renderingControlUrl.empty()) return;
        const SoapAnswer v = rc("GetVolume");
        if (!v.ok) return;
        const int vol = std::atoi(v.value("CurrentVolume").c_str());
        update([&](RendererStatus& s) { s.volume = std::clamp(vol, 0, 100); });
    }

    void doCommand(const Cmd& c) override {
        const int64_t now = steadyMs();
        switch (c.type) {
        case CmdType::Load: load(c.item, c.ms, c.flag); break;
        case CmdType::SetNext: setNextItem(c.next); break;
        case CmdType::Play:
            if (!cur_) break;
            wantPlay_ = true;
            av("Play", {{"Speed", "1"}});
            lastPlayRetry_ = now;
            quickPoll();
            break;
        case CmdType::Pause: {
            if (!cur_) break;
            wantPlay_ = false;
            const SoapAnswer a = av("Pause");
            if (!a.ok && noAnswer_ == 0) {   // no pause on this device: stop, and seek back on play
                av("Stop");
                pendingSeek_ = status().positionAt(now);
                sawPlaying_ = false;
                ignoreStopUntil_ = now + 3000;
                show(PlayState::Paused);
            }
            quickPoll();
            break;
        }
        case CmdType::Stop:
            if (cur_) {
                av("Stop");
                ignoreStopUntil_ = now + 3000;
            }
            cur_.reset();
            next_.reset();
            nextSent_.clear();
            wantPlay_ = false;
            update([](RendererStatus& s) { s.tag = 0; });
            show(PlayState::Idle);
            break;
        case CmdType::Seek: {
            if (!cur_ || cur_->live) break;
            const int64_t ms = c.ms;
            update([&](RendererStatus& s) {
                s.positionMs = ms;
                s.sampledMs = steadyMs();
            });
            lastPos_ = ms;
            playingSince_ = 0;   // the next poll says where it plays from
            if (!sawPlaying_) {
                pendingSeek_ = ms;
                break;
            }
            SoapAnswer a = av("Seek", {{"Unit", "REL_TIME"}, {"Target", formatUpnpTime(ms)}});
            if (!a.ok && a.upnpError == 710) a = av("Seek", {{"Unit", "ABS_TIME"}, {"Target", formatUpnpTime(ms)}});
            quickPoll();
            break;
        }
        case CmdType::Volume:
            if (rc("SetVolume", {{"DesiredVolume", std::to_string(c.ms)}}).ok)
                update([&](RendererStatus& s) { s.volume = static_cast<int>(c.ms); });
            nextVolumePoll_ = steadyMs() + 3000;
            break;
        case CmdType::Close:
            if (c.flag && cur_) av("Stop");
            break;
        }
    }

    void load(const MediaItem& item, int64_t startMs, bool autoplay) {
        const int64_t now = steadyMs();
        TrackMeta meta = item.meta;
        meta.url = item.url;
        meta.protocolInfo = protocolInfoFor(item.mime, !item.live, item.transcoded);
        meta.live = item.live;
        const std::string didl = didlLite(meta);
        cur_ = item;
        next_.reset();
        nextSent_.clear();
        sawPlaying_ = false;
        ended_ = false;
        wantPlay_ = autoplay;
        pendingSeek_ = startMs > 1000 && !item.live ? startMs : -1;
        lastPos_ = std::max<int64_t>(0, startMs);
        playingSince_ = 0;
        dur_ = meta.durationMs;
        shown_ = PlayState::Loading;
        update([&](RendererStatus& s) {
            s.state = PlayState::Loading;
            s.tag = item.tag;
            s.positionMs = item.live ? 0 : std::max<int64_t>(0, startMs);
            s.sampledMs = now;
            s.durationMs = item.live ? 0 : meta.durationMs;
        });
        log("load " + item.url + " (" + item.mime + ")");
        std::vector<std::pair<std::string, std::string>> args = {{"CurrentURI", item.url}, {"CurrentURIMetaData", didl}};
        SoapAnswer a = av("SetAVTransportURI", args);
        if (!a.ok && noAnswer_ == 0) {   // busy (705 locked, 701 transition): stop and try once more
            av("Stop");
            a = av("SetAVTransportURI", args);
        }
        if (!a.ok) {
            const uint64_t tag = item.tag;
            cur_.reset();
            show(PlayState::Idle);
            if (noAnswer_ >= 2) {
                reportLost("the device does not answer");
                return;
            }
            const bool format = a.upnpError == 714 || a.upnpError == 715 || a.upnpError == 716 || a.upnpError == 0 ||
                                a.upnpError == 501;
            if (ev_.failed) ev_.failed(tag, "SetAVTransportURI: " + a.fault, format);
            return;
        }
        loadAt_ = steadyMs();
        ignoreStopUntil_ = loadAt_ + 4000;
        if (autoplay) {
            av("Play", {{"Speed", "1"}});
            lastPlayRetry_ = steadyMs();
        } else {
            show(PlayState::Paused);
        }
        if (next_) setNextItem(next_);
        nextPoll_ = steadyMs() + 400;
    }

    void setNextItem(const std::optional<MediaItem>& item) {
        next_ = item;
        if (!cur_ || nextSupport_ == 0) return;
        if (!item) {
            if (!nextSent_.empty()) av("SetNextAVTransportURI", {{"NextURI", ""}, {"NextURIMetaData", ""}});
            nextSent_.clear();
            return;
        }
        if (item->url == nextSent_) return;
        TrackMeta meta = item->meta;
        meta.url = item->url;
        meta.protocolInfo = protocolInfoFor(item->mime, true, item->transcoded);
        const SoapAnswer a = av("SetNextAVTransportURI", {{"NextURI", item->url}, {"NextURIMetaData", didlLite(meta)}});
        if (a.ok) {
            nextSupport_ = 1;
            queuesNext_ = true;
            nextSent_ = item->url;
            log("next queued on the device");
        } else if (noAnswer_ == 0) {
            nextSupport_ = 0;
            queuesNext_ = false;
            log("no SetNextAVTransportURI: the next item loads when this one ends");
        }
    }

    int doTick() override {
        const int64_t now = steadyMs();
        if (now >= nextVolumePoll_) pollVolume();
        if (now < nextPoll_) return static_cast<int>(std::min<int64_t>(nextPoll_, nextVolumePoll_) - now);
        nextPoll_ = now + (shown_ == PlayState::Loading ? 500 : 1000);
        poll();
        if (noAnswer_ >= 4) reportLost("the device stopped answering");
        return static_cast<int>(std::max<int64_t>(50, nextPoll_ - steadyMs()));
    }

    void poll() {
        const SoapAnswer ti = av("GetTransportInfo");
        if (!ti.ok) return;
        const SoapAnswer pi = av("GetPositionInfo");
        const int64_t now = steadyMs();
        const std::string ts = ti.value("CurrentTransportState");
        const std::string tstatus = ti.value("CurrentTransportStatus");
        const int64_t rel = pi.ok ? parseUpnpTime(pi.value("RelTime")) : -1;
        const int64_t dur = pi.ok ? parseUpnpTime(pi.value("TrackDuration")) : -1;
        const std::string uri = pi.ok ? pi.value("TrackURI") : std::string();
        if (!cur_) {
            show(PlayState::Idle);
            return;
        }
        // Gapless: the device went on to the queued next item.
        if (!nextSent_.empty() && next_ && uriNames(uri, nextSent_)) {
            const uint64_t finished = cur_->tag;
            cur_ = *next_;
            next_.reset();
            nextSent_.clear();
            sawPlaying_ = true;
            ended_ = false;
            dur_ = cur_->meta.durationMs;
            lastPos_ = 0;
            playingSince_ = 0;
            update([&](RendererStatus& s) {
                s.tag = cur_->tag;
                s.positionMs = std::max<int64_t>(0, rel);
                s.sampledMs = now;
                s.durationMs = dur_;
            });
            log("advanced to the queued next item");
            if (ev_.advanced) ev_.advanced(finished, cur_->tag);
        }
        // Someone else's media on the device (another app / controller took over).
        const std::string ours = authorityOf(cur_->url);
        if (sawPlaying_ && ts == "PLAYING" && !uri.empty() && uri != "NOT_IMPLEMENTED" && uri.find("://") != std::string::npos &&
            lower(uri).find(lower(ours)) == std::string::npos) {
            reportLost("another controller took over the device");
            return;
        }
        if (dur > 0) dur_ = dur;
        if (ts == "PLAYING" || ts == "PAUSED_PLAYBACK" || ts == "PAUSED_RECORDING") {
            const bool playing = ts == "PLAYING";
            if (playing) {
                sawPlaying_ = true;
                wantPlay_ = true;
                if (pendingSeek_ >= 0) {
                    const int64_t to = pendingSeek_;
                    pendingSeek_ = -1;
                    SoapAnswer a = av("Seek", {{"Unit", "REL_TIME"}, {"Target", formatUpnpTime(to)}});
                    if (!a.ok && a.upnpError == 710) av("Seek", {{"Unit", "ABS_TIME"}, {"Target", formatUpnpTime(to)}});
                    lastPos_ = to;
                    playingSince_ = steadyMs();
                    update([&](RendererStatus& s) {
                        s.positionMs = to;
                        s.sampledMs = steadyMs();
                    });
                    nextPoll_ = steadyMs() + 600;
                    show(PlayState::Playing);
                    return;
                }
            } else {
                wantPlay_ = false;
            }
            if (rel >= 0 && sawPlaying_) {
                lastPos_ = rel;
                playingSince_ = playing ? now : 0;
                update([&](RendererStatus& s) {
                    s.positionMs = rel;
                    s.sampledMs = now;
                    if (dur_ > 0 && !cur_->live) s.durationMs = dur_;
                });
            }
            show(playing ? PlayState::Playing : PlayState::Paused);
            return;
        }
        if (ts == "TRANSITIONING") {
            if (!sawPlaying_) show(PlayState::Loading);
            return;
        }
        // STOPPED / NO_MEDIA_PRESENT (or anything else).
        if (now < ignoreStopUntil_ || ended_) return;
        if (tstatus == "ERROR_OCCURRED" && !sawPlaying_) {
            const uint64_t tag = cur_->tag;
            cur_.reset();
            show(PlayState::Idle);
            if (ev_.failed) ev_.failed(tag, "the device reported an error", true);
            return;
        }
        if (sawPlaying_) {
            // Where it had got to: the last position plus the time it played on since (a poll that came late - a slow
            // device, a busy PC - must not turn a song's real end into a stop half way).
            const int64_t heard = lastPos_ + (playingSince_ ? now - playingSince_ : 0);
            const bool nearEnd = dur_ <= 0 || heard >= dur_ - 5000;
            if (nearEnd && !cur_->live) {
                ended_ = true;
                update([&](RendererStatus& s) {
                    s.state = PlayState::Ended;
                    s.positionMs = dur_ > 0 ? dur_ : lastPos_;
                    s.sampledMs = now;
                });
                shown_ = PlayState::Ended;
                log("ended");
                if (ev_.ended) ev_.ended(cur_->tag);
            } else {   // stopped at the device: shown paused; play starts it again where it was
                sawPlaying_ = false;
                wantPlay_ = false;
                pendingSeek_ = cur_->live ? -1 : lastPos_;
                show(PlayState::Paused);
            }
            return;
        }
        if (wantPlay_) {
            if (now - loadAt_ > 15'000) {
                const uint64_t tag = cur_->tag;
                cur_.reset();
                show(PlayState::Idle);
                if (ev_.failed) ev_.failed(tag, "the device did not start playing", true);
            } else if (now - lastPlayRetry_ > 4000) {   // some renderers want Play again once the URI has settled
                av("Play", {{"Speed", "1"}});
                lastPlayRetry_ = now;
            }
            return;
        }
        show(PlayState::Paused);
    }
};

// ---- CASTV2 ----------------------------------------------------------------------------------------------------------

using json = nlohmann::json;

class CastV2Renderer final : public Renderer {
public:
    CastV2Renderer(Device d, RendererEvents e) : Renderer(std::move(d), std::move(e)) {}
    ~CastV2Renderer() override {
        if (closing_) waitClosed(2500);   // the receiver STOP / CLOSE close() asked for goes out first
        tls_.close();                     // a recv in progress returns at once
        shutdown();
    }

private:
    TlsClient tls_;
    CastFrameReader reader_;
    int requestId_ = 1;
    std::string transportId_, sessionId_;
    int64_t mediaSessionId_ = 0;
    int64_t lastRx_ = 0, lastPing_ = 0, lastPoll_ = 0, launchAt_ = 0;
    struct Load {
        MediaItem item;
        int64_t startMs = 0;
        bool autoplay = true;
    };
    std::optional<Load> waiting_;   // a load waiting for the receiver app
    int launchRequest_ = 0;
    int loadRequest_ = 0;
    std::optional<MediaItem> cur_;
    bool sawPlaying_ = false;
    bool ended_ = false;
    bool wantPlay_ = false;
    int64_t resumeAt_ = 0;   // where a reload starts (the media session ended without the item ending)

    bool send(const char* ns, const std::string& destination, const json& payload) {
        CastMessage m;
        m.source = "sender-0";
        m.destination = destination;
        m.ns = ns;
        m.payload = payload.dump();
        const bool ok = tls_.send(frameCastMessage(m));
        if (!ok) log(std::string("send failed: ") + ns);
        return ok;
    }
    int nextRequest() { return requestId_++; }

    bool doConnect() override {
        std::string err;
        if (!tls_.connect(device_.ip, device_.port ? device_.port : kCastPort, 5000, &err)) {
            reportLost("cannot connect: " + err);
            return false;
        }
        {
            std::lock_guard lock(acceptMu_);
            accepts_ = {"audio/mp4",  "audio/x-m4a", "audio/aac",  "audio/mpeg", "audio/mp3", "audio/webm",
                        "audio/ogg",  "audio/flac",  "audio/x-flac", "audio/wav", "audio/x-wav"};
            pcmMime_ = "audio/wav";
        }
        lastRx_ = lastPing_ = steadyMs();
        send(kNsConnection, "receiver-0", {{"type", "CONNECT"}, {"userAgent", "ShadeTube"}});
        send(kNsReceiver, "receiver-0", {{"type", "GET_STATUS"}, {"requestId", nextRequest()}});
        log("connected (TLS)");
        return true;
    }

    void doWait(int ms) override {
        const int64_t until = steadyMs() + std::max(1, ms);
        while (!quit_ && !commandsPending()) {
            const int64_t left = until - steadyMs();
            if (left <= 0) return;
            std::string in;
            const int n = tls_.recv(in, static_cast<int>(std::min<int64_t>(left, 100)));
            if (n < 0) {
                reportLost("the connection closed");
                return;
            }
            if (n == 0) continue;
            reader_.feed(in.data(), in.size());
            while (auto m = reader_.next()) handle(*m);
            if (reader_.failed()) {
                reportLost("bad data from the device");
                return;
            }
        }
    }

    void sendLoad(const Load& l) {
        const MediaItem& item = l.item;
        json meta = {{"metadataType", 3}, {"type", 3}, {"title", item.meta.title.empty() ? "ShadeTube" : item.meta.title}};
        if (!item.meta.artist.empty()) meta["artist"] = item.meta.artist;
        if (!item.meta.album.empty()) meta["albumName"] = item.meta.album;
        if (!item.meta.coverUrl.empty()) meta["images"] = json::array({{{"url", item.meta.coverUrl}}});
        json media = {{"contentId", item.url},
                      {"contentUrl", item.url},
                      {"contentType", item.mime},
                      {"streamType", item.live ? "LIVE" : "BUFFERED"},
                      {"metadata", meta}};
        if (!item.live && item.meta.durationMs > 0) media["duration"] = item.meta.durationMs / 1000.0;
        loadRequest_ = nextRequest();
        json load = {{"type", "LOAD"},     {"requestId", loadRequest_}, {"sessionId", sessionId_},
                     {"media", media},     {"autoplay", l.autoplay}};
        if (!item.live && l.startMs > 0) load["currentTime"] = l.startMs / 1000.0;
        log("load " + item.url + " (" + item.mime + ")");
        send(kNsMedia, transportId_, load);
    }

    void startLoad(const MediaItem& item, int64_t startMs, bool autoplay) {
        const int64_t now = steadyMs();
        cur_ = item;
        sawPlaying_ = false;
        ended_ = false;
        wantPlay_ = autoplay;
        resumeAt_ = 0;
        mediaSessionId_ = 0;
        update([&](RendererStatus& s) {
            s.state = PlayState::Loading;
            s.tag = item.tag;
            s.positionMs = item.live ? 0 : std::max<int64_t>(0, startMs);
            s.sampledMs = now;
            s.durationMs = item.live ? 0 : item.meta.durationMs;
        });
        Load l{item, startMs, autoplay};
        if (transportId_.empty()) {
            waiting_ = l;
            if (!launchRequest_) {
                launchRequest_ = nextRequest();
                launchAt_ = now;
                log("launching the Default Media Receiver");
                send(kNsReceiver, "receiver-0", {{"type", "LAUNCH"}, {"appId", kDefaultMediaReceiver}, {"requestId", launchRequest_}});
            }
            return;
        }
        sendLoad(l);
    }

    void media(const char* type, json extra = json::object()) {
        if (!mediaSessionId_ || transportId_.empty()) return;
        extra["type"] = type;
        extra["mediaSessionId"] = mediaSessionId_;
        extra["requestId"] = nextRequest();
        send(kNsMedia, transportId_, extra);
    }

    void doCommand(const Cmd& c) override {
        switch (c.type) {
        case CmdType::Load: startLoad(c.item, c.ms, c.flag); break;
        case CmdType::SetNext: break;   // no gapless queue here: the next item loads when this one ends
        case CmdType::Play:
            if (!cur_) break;
            wantPlay_ = true;
            if (mediaSessionId_) media("PLAY");
            else if (!waiting_ && !loadRequest_) startLoad(*cur_, resumeAt_, true);   // the media session ended: again
            break;
        case CmdType::Pause:
            wantPlay_ = false;
            if (waiting_) waiting_->autoplay = false;
            media("PAUSE");
            break;
        case CmdType::Stop:
            media("STOP");
            cur_.reset();
            waiting_.reset();
            mediaSessionId_ = 0;
            update([](RendererStatus& s) {
                s.state = PlayState::Idle;
                s.tag = 0;
            });
            break;
        case CmdType::Seek:
            if (!cur_ || cur_->live) break;
            update([&](RendererStatus& s) {
                s.positionMs = c.ms;
                s.sampledMs = steadyMs();
            });
            if (waiting_) waiting_->startMs = c.ms;
            else if (mediaSessionId_) media("SEEK", {{"currentTime", c.ms / 1000.0}});
            else resumeAt_ = c.ms;
            break;
        case CmdType::Volume:
            send(kNsReceiver, "receiver-0",
                 {{"type", "SET_VOLUME"}, {"volume", {{"level", c.ms / 100.0}}}, {"requestId", nextRequest()}});
            update([&](RendererStatus& s) { s.volume = static_cast<int>(c.ms); });
            break;
        case CmdType::Close:
            if (c.flag && !sessionId_.empty())
                send(kNsReceiver, "receiver-0", {{"type", "STOP"}, {"sessionId", sessionId_}, {"requestId", nextRequest()}});
            if (!transportId_.empty()) send(kNsConnection, transportId_, {{"type", "CLOSE"}});
            send(kNsConnection, "receiver-0", {{"type", "CLOSE"}});
            tls_.finish(600);
            break;
        }
    }

    int doTick() override {
        const int64_t now = steadyMs();
        if (now - lastPing_ >= 5000) {
            send(kNsHeartbeat, "receiver-0", {{"type", "PING"}});
            lastPing_ = now;
        }
        if (now - lastRx_ > 20'000) {
            reportLost("the device stopped answering");
            return 0;
        }
        if (waiting_ && launchAt_ && now - launchAt_ > 20'000) {
            const uint64_t tag = waiting_->item.tag;
            waiting_.reset();
            launchRequest_ = 0;
            cur_.reset();
            update([](RendererStatus& s) { s.state = PlayState::Idle; });
            if (ev_.failed) ev_.failed(tag, "the receiver app did not start", false);
        }
        if (mediaSessionId_ && now - lastPoll_ >= 5000) {
            lastPoll_ = now;
            media("GET_STATUS");
        }
        return 250;
    }

    void handle(const CastMessage& m) {
        lastRx_ = steadyMs();
        if (m.binary) return;
        json p = json::parse(m.payload, nullptr, false);
        if (!p.is_object()) return;
        const std::string type = p.value("type", "");
        if (m.ns == kNsHeartbeat) {
            if (type == "PING") send(kNsHeartbeat, m.source, {{"type", "PONG"}});
            return;
        }
        if (m.ns == kNsConnection) {
            if (type == "CLOSE" && (m.source == "receiver-0" || (!transportId_.empty() && m.source == transportId_))) {
                if (m.source == transportId_ && cur_) reportLost("the receiver app closed");
                else if (m.source == "receiver-0") reportLost("the device closed the connection");
                transportId_.clear();
            }
            return;
        }
        if (m.ns == kNsReceiver) {
            if (type == "RECEIVER_STATUS") receiverStatus(p.value("status", json::object()));
            else if (type == "LAUNCH_ERROR" && waiting_) {
                const uint64_t tag = waiting_->item.tag;
                waiting_.reset();
                launchRequest_ = 0;
                cur_.reset();
                update([](RendererStatus& s) { s.state = PlayState::Idle; });
                if (ev_.failed) ev_.failed(tag, "LAUNCH_ERROR " + p.value("reason", std::string()), false);
            }
            return;
        }
        if (m.ns == kNsMedia) {
            if (type == "MEDIA_STATUS") {
                const int req = p.value("requestId", 0);
                if (req && req == loadRequest_) loadRequest_ = 0;
                mediaStatus(p.value("status", json::array()));
            } else if (type == "LOAD_FAILED" || type == "LOAD_CANCELLED" || type == "INVALID_REQUEST" || type == "ERROR") {
                const int req = p.value("requestId", 0);
                if (!cur_ || (req && req != loadRequest_)) return;
                loadRequest_ = 0;
                const uint64_t tag = cur_->tag;
                const bool format = type == "LOAD_FAILED" || type == "ERROR";
                cur_.reset();
                mediaSessionId_ = 0;
                update([](RendererStatus& s) { s.state = PlayState::Idle; });
                if (ev_.failed) ev_.failed(tag, type + " " + p.value("reason", std::string()), format);
            }
        }
    }

    void receiverStatus(const json& st) {
        if (st.contains("volume") && st["volume"].is_object()) {
            const auto& v = st["volume"];
            const double level = v.value("level", -1.0);
            const bool muted = v.value("muted", false);
            if (level >= 0)
                update([&](RendererStatus& s) {
                    s.volume = static_cast<int>(std::lround(level * 100));
                    s.muted = muted;
                });
        }
        std::string sid, tid;
        bool ourApp = false;
        if (st.contains("applications") && st["applications"].is_array())
            for (const auto& a : st["applications"]) {
                if (!a.is_object()) continue;
                if (a.value("appId", "") == kDefaultMediaReceiver) {
                    ourApp = true;
                    sid = a.value("sessionId", "");
                    tid = a.value("transportId", "");
                }
            }
        if (!sessionId_.empty() && (!ourApp || sid != sessionId_)) {   // closed, or another app / sender replaced it
            if (cur_) {
                reportLost("another app took over the device");
                return;
            }
            sessionId_.clear();
            transportId_.clear();
            mediaSessionId_ = 0;
        }
        if (waiting_ && ourApp && !tid.empty()) {
            sessionId_ = sid;
            transportId_ = tid;
            launchRequest_ = 0;
            send(kNsConnection, transportId_, {{"type", "CONNECT"}, {"userAgent", "ShadeTube"}});
            const Load l = *waiting_;
            waiting_.reset();
            sendLoad(l);
        }
    }

    void mediaStatus(const json& list) {
        if (!list.is_array() || list.empty()) {
            if (mediaSessionId_ && !loadRequest_) {   // the media session ended
                mediaSessionId_ = 0;
                if (cur_ && !ended_) {
                    resumeAt_ = status().positionAt(steadyMs());
                    update([](RendererStatus& s) { s.state = PlayState::Paused; });
                }
            }
            return;
        }
        const json& s = list[0];
        if (!s.is_object() || !cur_) return;
        const int64_t msid = s.value("mediaSessionId", int64_t{0});
        if (msid) mediaSessionId_ = msid;
        const std::string state = s.value("playerState", "");
        const std::string idle = s.value("idleReason", "");
        const double t = s.value("currentTime", -1.0);
        int64_t dur = 0;
        if (s.contains("media") && s["media"].is_object()) dur = static_cast<int64_t>(s["media"].value("duration", 0.0) * 1000);
        const int64_t now = steadyMs();
        auto setPos = [&](RendererStatus& st) {
            if (t >= 0 && !cur_->live) {
                st.positionMs = static_cast<int64_t>(t * 1000);
                st.sampledMs = now;
            }
            if (dur > 0 && !cur_->live) st.durationMs = dur;
        };
        if (state == "PLAYING" || state == "PAUSED" || state == "BUFFERING" || state == "LOADING") {
            if (state == "PLAYING") sawPlaying_ = true;
            const PlayState ps = state == "PLAYING" ? PlayState::Playing : state == "PAUSED" ? PlayState::Paused : PlayState::Loading;
            update([&](RendererStatus& st) {
                st.state = ps;
                setPos(st);
            });
            return;
        }
        if (state != "IDLE") return;
        if (idle == "FINISHED") {
            if (ended_) return;
            ended_ = true;
            mediaSessionId_ = 0;
            update([&](RendererStatus& st) {
                st.state = PlayState::Ended;
                st.positionMs = st.durationMs;
                st.sampledMs = now;
            });
            log("ended");
            if (ev_.ended) ev_.ended(cur_->tag);
        } else if (idle == "ERROR") {
            const uint64_t tag = cur_->tag;
            const bool format = !sawPlaying_;
            cur_.reset();
            mediaSessionId_ = 0;
            update([](RendererStatus& st) { st.state = PlayState::Idle; });
            if (ev_.failed) ev_.failed(tag, "the device could not play it", format);
        } else if (idle == "CANCELLED") {   // stopped at the device / by another sender: shown paused, play reloads
            resumeAt_ = status().positionAt(now);
            mediaSessionId_ = 0;
            update([](RendererStatus& st) { st.state = PlayState::Paused; });
        }
        // INTERRUPTED: our own next LOAD replaced it.
    }
};

} // namespace

// ---- the web player ------------------------------------------------------------------------------------------------------

namespace {

std::mutex g_browserMu;   // g_browsers
std::mutex g_sinkMu;      // g_browserSink (taken inside g_browserMu, never the other way round)
std::function<void(const std::string&, const std::string&)> g_browserSink;
class BrowserRenderer;
std::vector<BrowserRenderer*> g_browsers;   // open renderers (g_browserMu)

} // namespace

namespace {

class BrowserRenderer final : public Renderer {
public:
    BrowserRenderer(Device device, RendererEvents events) : Renderer(std::move(device), std::move(events)) {
        std::lock_guard lock(g_browserMu);
        g_browsers.push_back(this);
    }
    ~BrowserRenderer() override {
        {
            std::lock_guard lock(g_browserMu);
            std::erase(g_browsers, this);
        }
        shutdown(500);
    }

    const std::string& id() const { return device_.id; }

    // UI thread (or any): the page's report.
    void onReport(const browser::Report& r) {
        lastReport_ = steadyMs();
        // The page moved on to the queued next item by itself (its "ended" handler: no round trip, so a locked phone
        // keeps playing): that is the gapless advance.
        if (r.tag != 0 && r.tag == next_.load() && r.tag != current_.load()) {
            const uint64_t finished = current_.exchange(r.tag);
            next_ = 0;
            {
                std::lock_guard lock(loadMu_);
                if (nextLoad_) {
                    lastLoad_ = std::move(nextLoad_);
                    (*lastLoad_)["op"] = "load";
                    (*lastLoad_)["startMs"] = 0;
                    (*lastLoad_)["autoplay"] = true;
                }
                nextLoad_.reset();
            }
            update([&](RendererStatus& s) {
                s.tag = r.tag;
                s.state = PlayState::Playing;
                s.positionMs = std::max<int64_t>(0, r.positionMs);
                s.sampledMs = steadyMs();
                s.durationMs = r.durationMs;
            });
            if (ev_.advanced) ev_.advanced(finished, r.tag);
        }
        const uint64_t tag = current_.load();
        if (r.tag != tag) {
            if (r.volume >= 0) update([&](RendererStatus& s) { s.volume = r.volume; });
            return;   // about an item that was replaced meanwhile
        }
        if (r.state == "ended") {
            update([&](RendererStatus& s) {
                s.state = PlayState::Ended;
                s.positionMs = r.positionMs;
                s.sampledMs = steadyMs();
            });
            if (ev_.ended) ev_.ended(tag);
            return;
        }
        if (r.state == "error") {
            if (ev_.failed) ev_.failed(tag, r.message.empty() ? std::string("the browser could not play it") : r.message, r.format);
            return;
        }
        update([&](RendererStatus& s) {
            s.tag = tag;
            s.state = r.state == "playing" ? PlayState::Playing
                      : r.state == "paused"  ? PlayState::Paused
                      : r.state == "loading" ? PlayState::Loading
                                             : PlayState::Idle;
            s.positionMs = std::max<int64_t>(0, r.positionMs);
            s.sampledMs = steadyMs();
            if (r.durationMs > 0) s.durationMs = r.durationMs;
            if (r.volume >= 0) s.volume = r.volume;
        });
    }

    // The current load command, at the position now.
    std::string currentLoad() {
        std::lock_guard lock(loadMu_);
        if (!lastLoad_) return {};
        const auto s = status();
        nlohmann::json j = *lastLoad_;
        if (s.tag == current_.load() && s.state != PlayState::Loading) {
            j["startMs"] = s.positionAt(steadyMs());
            j["autoplay"] = s.state == PlayState::Playing;
        }
        return j.dump();
    }

    void resync() {
        const std::string msg = currentLoad();
        if (msg.empty()) return;
        sendRaw(msg);
        if (int v = status().volume; v >= 0) send({{"op", "volume"}, {"value", v}});
    }

    std::string pendingFor(uint64_t tag) {
        const uint64_t cur = current_.load();
        return cur == 0 || cur == tag ? std::string() : currentLoad();
    }

    void lose(const std::string& why) { reportLost(why); }

protected:
    bool doConnect() override {
        {
            std::lock_guard lock(acceptMu_);
            accepts_ = device_.accepts;
            pcmMime_ = "audio/wav";
        }
        lastReport_ = steadyMs();
        send({{"op", "hello"}});
        return true;
    }

    void doCommand(const Cmd& c) override {
        switch (c.type) {
        case CmdType::Load: {
            const MediaItem& it = c.item;
            current_ = it.tag;
            next_ = 0;
            nlohmann::json j = itemJson("load", it);
            j["startMs"] = c.ms;
            j["autoplay"] = c.flag;
            {
                std::lock_guard lock(loadMu_);
                lastLoad_ = j;
            }
            update([&](RendererStatus& s) {
                s.tag = it.tag;
                s.state = PlayState::Loading;
                s.positionMs = c.ms;
                s.sampledMs = steadyMs();
                s.durationMs = it.meta.durationMs;
            });
            sendRaw(j.dump());
            break;
        }
        case CmdType::SetNext: {   // the page keeps it and starts it itself when the current one ends
            queuesNext_ = true;
            if (!c.next || c.next->live) {
                next_ = 0;
                {
                    std::lock_guard lock(loadMu_);
                    nextLoad_.reset();
                }
                send({{"op", "next"}, {"clear", true}});
                break;
            }
            nlohmann::json j = itemJson("next", *c.next);
            {
                std::lock_guard lock(loadMu_);
                nextLoad_ = j;
            }
            next_ = c.next->tag;
            sendRaw(j.dump());
            break;
        }
        case CmdType::Play: send({{"op", "play"}}); break;
        case CmdType::Pause: send({{"op", "pause"}}); break;
        case CmdType::Stop:
            current_ = 0;
            next_ = 0;
            {
                std::lock_guard lock(loadMu_);
                lastLoad_.reset();
                nextLoad_.reset();
            }
            send({{"op", "stop"}});
            update([](RendererStatus& s) {
                s.state = PlayState::Idle;
                s.tag = 0;
            });
            break;
        case CmdType::Seek:
            update([&](RendererStatus& s) {
                s.positionMs = c.ms;
                s.sampledMs = steadyMs();
            });
            send({{"op", "seek"}, {"ms", c.ms}});
            break;
        case CmdType::Volume:
            update([&](RendererStatus& s) { s.volume = static_cast<int>(c.ms); });
            send({{"op", "volume"}, {"value", c.ms}});
            break;
        case CmdType::Close: send({{"op", "close"}, {"stop", c.flag}}); break;
        }
    }

    int doTick() override {
        // The page reports at least every 15 s while it is open (more often while playing); a page that stopped
        // without its stream closing (a phone that lost the network) is given up after a few minutes.
        if (steadyMs() - lastReport_.load() > 180'000) reportLost("the web player stopped answering");
        return 1000;
    }

private:
    nlohmann::json itemJson(const char* op, const MediaItem& it) const {
        return {{"op", op},          {"tab", device_.tab},     {"tag", it.tag},          {"url", pageUrl(it.url)},
                {"mime", it.mime},   {"live", it.live},        {"title", it.meta.title}, {"artist", it.meta.artist},
                {"album", it.meta.album}, {"cover", pageUrl(it.meta.coverUrl)}, {"durationMs", it.meta.durationMs}};
    }

    // Our media server's URLs as the page fetches them: through the remote's own /media/... route (same origin).
    static std::string pageUrl(const std::string& url) {
        if (url.rfind("http://127.0.0.1:", 0) != 0) return url;   // a station's own URL, a web cover
        const std::string p = pathOf(url);
        return p.empty() ? url : "/media" + p;
    }

    void send(nlohmann::json j) {
        j["tab"] = device_.tab;
        sendRaw(j.dump());
    }
    void sendRaw(const std::string& msg) {
        std::function<void(const std::string&, const std::string&)> sink;
        {
            std::lock_guard lock(g_sinkMu);
            sink = g_browserSink;
        }
        if (sink) sink(device_.remoteDevice, msg);
    }

    std::atomic<uint64_t> current_{0};
    std::atomic<uint64_t> next_{0};       // the item the page holds as its next one (0 = none)
    std::atomic<int64_t> lastReport_{0};
    std::mutex loadMu_;
    std::optional<nlohmann::json> lastLoad_;
    std::optional<nlohmann::json> nextLoad_;
};

template <class F>
void withBrowser(const std::string& id, F&& f) {
    std::lock_guard lock(g_browserMu);
    for (auto* b : g_browsers)
        if (b->id() == id) f(*b);
}

} // namespace

namespace browser {

void setSink(std::function<void(const std::string&, const std::string&)> sink) {
    std::lock_guard lock(g_sinkMu);
    g_browserSink = std::move(sink);
}

void report(const std::string& deviceId, const Report& r) {
    withBrowser(deviceId, [&](BrowserRenderer& b) { b.onReport(r); });
}

void resync(const std::string& deviceId) {
    withBrowser(deviceId, [](BrowserRenderer& b) { b.resync(); });
}

std::string pending(const std::string& deviceId, uint64_t tag) {
    std::string out;
    withBrowser(deviceId, [&](BrowserRenderer& b) { out = b.pendingFor(tag); });
    return out;
}

void gone(const std::string& deviceId) {
    withBrowser(deviceId, [&](BrowserRenderer& b) { b.lose("the web player was closed"); });
}

} // namespace browser

std::unique_ptr<Renderer> Renderer::create(const Device& device, RendererEvents events) {
    if (device.kind == Kind::Browser) return std::make_unique<BrowserRenderer>(device, std::move(events));
    if (device.kind == Kind::Cast) return std::make_unique<CastV2Renderer>(device, std::move(events));
    return std::make_unique<UpnpRenderer>(device, std::move(events));
}

} // namespace st::app::cast
