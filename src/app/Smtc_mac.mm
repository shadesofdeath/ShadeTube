// Smtc on macOS (see Smtc.h): MediaPlayer's MPNowPlayingInfoCenter (the Now Playing module in Control Center and the
// menu bar, the lock screen) and MPRemoteCommandCenter (the media keys F7-F9, AirPods / headphone buttons, the Now
// Playing controls). macOS routes the media keys to the app that last published Now Playing info with a playing state.
//
// Commands arrive on the main thread (GTK 4's macOS backend runs the NSApplication loop there) and are still posted
// through st::Dispatcher like on the other platforms, guarded by a shared flag so none runs after destruction.
// The cover: fetched once per URL on a worker (http::getLimited), handed to Now Playing as an MPMediaItemArtwork.
// Volume, Raise, Quit and OpenUri have no Now Playing counterpart.
#include "app/Smtc.h"

#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/Log.h"

#import <AppKit/AppKit.h>
#import <MediaPlayer/MediaPlayer.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace st::app {

namespace {

constexpr const char* kTag = "nowplaying";

NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string coverUrl(const catalog::Track& t) {
    const auto* img = catalog::pickImage(t.album.images, 480);
    if (!img) return {};
    const std::string& u = img->url;
    return u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0 ? u : std::string{};
}

} // namespace

struct Smtc::Impl {
    bool ready = false;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    Lifetime life;
    NSMutableArray* targets = [NSMutableArray array];   // (command, token) pairs to remove on destruction

    // What Now Playing shows.
    std::string trackKey;
    std::string title, artist, album;
    bool playing = false;
    int64_t position = 0, positionAt = 0, duration = 0;
    std::string coverFor;                 // the cover URL `artwork` belongs to
    MPMediaItemArtwork* artwork = nil;

    void publish() {
        NSMutableDictionary* info = [NSMutableDictionary dictionary];
        info[MPMediaItemPropertyTitle] = ns(title);
        if (!artist.empty()) info[MPMediaItemPropertyArtist] = ns(artist);
        if (!album.empty()) info[MPMediaItemPropertyAlbumTitle] = ns(album);
        if (duration > 0) info[MPMediaItemPropertyPlaybackDuration] = @(duration / 1000.0);
        info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = @(position / 1000.0);
        info[MPNowPlayingInfoPropertyPlaybackRate] = @(playing ? 1.0 : 0.0);
        info[MPNowPlayingInfoPropertyMediaType] = @(MPNowPlayingInfoMediaTypeAudio);
        if (artwork) info[MPMediaItemPropertyArtwork] = artwork;
        MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
        center.nowPlayingInfo = info;
        center.playbackState = playing ? MPNowPlayingPlaybackStatePlaying : MPNowPlayingPlaybackStatePaused;
    }
};

Smtc::Smtc() : impl_(std::make_unique<Impl>()) {}

Smtc::~Smtc() {
    if (!impl_) return;
    impl_->alive->store(false);
    if (impl_->ready) {
        for (NSArray* pair in impl_->targets) [(MPRemoteCommand*)pair[0] removeTarget:pair[1]];
        MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
        center.nowPlayingInfo = nil;
        center.playbackState = MPNowPlayingPlaybackStateStopped;
    }
}

bool Smtc::init(void*) {
    Impl& d = *impl_;
    if (d.ready) return true;
    MPRemoteCommandCenter* cc = [MPRemoteCommandCenter sharedCommandCenter];
    auto alive = d.alive;
    // A command posts its action to the UI thread; `self` may be gone by then (alive), the callback may be unset.
    auto add = [&](MPRemoteCommand* command, const char* name, std::function<void(MPRemoteCommandEvent*)> action) {
        command.enabled = YES;
        // The block's own copy: inside this [&] lambda `alive` is a C++ reference to init()'s local, and a block
        // captures a reference as a reference, not the object (it dangled once init() returned: a crash on F8).
        std::shared_ptr<std::atomic<bool>> live = alive;
        id token = [command addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent* event) {
            if (!live->load()) return MPRemoteCommandHandlerStatusCommandFailed;
            ST_LOG_DEBUG(kTag, "command {}", name);
            action(event);
            return MPRemoteCommandHandlerStatusSuccess;
        }];
        [d.targets addObject:@[ command, token ]];
    };
    auto button = [this, alive](Button b) {
        return [this, alive, b](MPRemoteCommandEvent*) {
            Dispatcher::post([this, alive, b] {
                if (alive->load() && onButton) onButton(b);
            });
        };
    };
    add(cc.playCommand, "play", button(Button::Play));
    add(cc.pauseCommand, "pause", button(Button::Pause));
    add(cc.stopCommand, "stop", button(Button::Stop));
    add(cc.nextTrackCommand, "next", button(Button::Next));
    add(cc.previousTrackCommand, "previous", button(Button::Previous));
    add(cc.togglePlayPauseCommand, "toggle", [this, alive](MPRemoteCommandEvent*) {
        Dispatcher::post([this, alive] {
            if (alive->load() && onButton) onButton(impl_->playing ? Button::Pause : Button::Play);
        });
    });
    add(cc.changePlaybackPositionCommand, "seek", [this, alive](MPRemoteCommandEvent* e) {
        const auto ms = static_cast<int64_t>(std::llround(((MPChangePlaybackPositionCommandEvent*)e).positionTime * 1000.0));
        Dispatcher::post([this, alive, ms] {
            if (alive->load() && onSeek) onSeek(ms);
        });
    });
    add(cc.changeShuffleModeCommand, "shuffle", [this, alive](MPRemoteCommandEvent* e) {
        const bool on = ((MPChangeShuffleModeCommandEvent*)e).shuffleType != MPShuffleTypeOff;
        Dispatcher::post([this, alive, on] {
            if (alive->load() && onShuffle) onShuffle(on);
        });
    });
    add(cc.changeRepeatModeCommand, "repeat", [this, alive](MPRemoteCommandEvent* e) {
        const MPRepeatType r = ((MPChangeRepeatModeCommandEvent*)e).repeatType;
        const Loop loop = r == MPRepeatTypeOne ? Loop::Track : r == MPRepeatTypeAll ? Loop::Playlist : Loop::None;
        Dispatcher::post([this, alive, loop] {
            if (alive->load() && onLoop) onLoop(loop);
        });
    });
    d.ready = true;
    ST_LOG_INFO(kTag, "Now Playing and media keys (MPRemoteCommandCenter)");
    return true;
}

bool Smtc::ready() const { return impl_->ready; }

void Smtc::setTrack(const catalog::Track& t) {
    Impl& d = *impl_;
    if (!d.ready) return;
    const std::string artist = t.artistLine();
    const std::string key = t.id + "\x1f" + t.name + "\x1f" + artist;
    if (key == d.trackKey) return;
    const bool newTrack = d.trackKey.empty() || key.substr(0, key.find('\x1f')) != d.trackKey.substr(0, d.trackKey.find('\x1f'));
    d.trackKey = key;
    d.title = t.name;
    d.artist = artist;
    d.album = t.album.name;
    if (newTrack) {
        d.position = 0;
        d.positionAt = nowMs();
        d.duration = t.durationMs > 0 ? t.durationMs : 0;
    }
    const std::string cover = coverUrl(t);
    if (cover != d.coverFor) {
        d.coverFor = cover;
        d.artwork = nil;
    }
    d.publish();
    if (cover.empty() || d.artwork) return;

    async(
        Priority::Low, d.life.ref(),
        [cover] {
            http::Limits limits;
            limits.maxBytes = 4 * 1024 * 1024;
            limits.timeout = std::chrono::seconds(20);
            limits.accept = [](std::string_view type) { return type.starts_with("image/"); };
            auto r = http::getLimited(cover, limits);
            if (r.statusCode < 200 || r.statusCode >= 300 || r.body.empty()) throw std::runtime_error(std::format("HTTP {}", r.statusCode));
            return std::move(r.body);
        },
        [this, cover](Result<std::string> r) {
            Impl& d = *impl_;
            if (!d.ready || d.coverFor != cover) return;   // another track by now
            if (!r) {
                ST_LOG_DEBUG(kTag, "cover not loaded: {}", r.errorMessage());
                return;
            }
            NSImage* image = [[NSImage alloc] initWithData:[NSData dataWithBytes:r->data() length:r->size()]];
            if (!image) return;
            d.artwork = [[MPMediaItemArtwork alloc] initWithBoundsSize:image.size
                                                        requestHandler:^NSImage*(CGSize) { return image; }];
            d.publish();
        });
}

void Smtc::setPlaying(bool playing) {
    Impl& d = *impl_;
    if (!d.ready || d.playing == playing) return;
    // Keep the position where it is now: Now Playing extrapolates it from the last update at the rate.
    if (d.playing) d.position += nowMs() - d.positionAt;
    d.positionAt = nowMs();
    d.playing = playing;
    d.publish();
}

void Smtc::setTimeline(int64_t positionMs, int64_t durationMs) {
    Impl& d = *impl_;
    if (!d.ready) return;
    const int64_t duration = durationMs > 0 ? durationMs : 0;
    const int64_t expected = d.position + (d.playing ? nowMs() - d.positionAt : 0);
    // Now Playing moves the position itself while playing: publish only a new length or a jump (a seek, a stall).
    if (duration == d.duration && std::llabs(positionMs - expected) < 1500) return;
    d.position = positionMs;
    d.positionAt = nowMs();
    d.duration = duration;
    d.publish();
}

void Smtc::setNavigation(bool canPrevious, bool canNext) {
    if (!impl_->ready) return;
    MPRemoteCommandCenter* cc = [MPRemoteCommandCenter sharedCommandCenter];
    cc.previousTrackCommand.enabled = canPrevious;
    cc.nextTrackCommand.enabled = canNext;
}

void Smtc::clear() {
    Impl& d = *impl_;
    if (!d.ready || d.trackKey.empty()) return;
    d.trackKey.clear();
    d.coverFor.clear();
    d.artwork = nil;
    d.playing = false;
    MPNowPlayingInfoCenter* center = [MPNowPlayingInfoCenter defaultCenter];
    center.nowPlayingInfo = nil;
    center.playbackState = MPNowPlayingPlaybackStateStopped;
}

void Smtc::setVolume(double) {}   // Now Playing shows the system volume

void Smtc::setShuffle(bool on) {
    if (!impl_->ready) return;
    [MPRemoteCommandCenter sharedCommandCenter].changeShuffleModeCommand.currentShuffleType = on ? MPShuffleTypeItems : MPShuffleTypeOff;
}

void Smtc::setLoop(Loop loop) {
    if (!impl_->ready) return;
    [MPRemoteCommandCenter sharedCommandCenter].changeRepeatModeCommand.currentRepeatType =
        loop == Loop::Track ? MPRepeatTypeOne : loop == Loop::Playlist ? MPRepeatTypeAll : MPRepeatTypeOff;
}

} // namespace st::app
