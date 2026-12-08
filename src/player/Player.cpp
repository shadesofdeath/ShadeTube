#include "player/Player.h"

#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/Env.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Utf.h"
#include "player/AudioCache.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <random>

namespace st::player {

namespace {
// The (single) player instance, for the timer callbacks.
Player* g_timerOwner = nullptr;
#ifndef _WIN32
uint64_t g_prefetchTick = 0;   // Dispatcher::postDelayed id of the next prefetch check
#endif

// Milliseconds of a monotonic clock (Windows: GetTickCount64, as before).
uint64_t tickMs() {
#ifdef _WIN32
    return GetTickCount64();
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}
constexpr int64_t kPrefetchWindowMs = 25'000;
constexpr int64_t kAutoMixPrefetchWindowMs = 75'000;   // the next song is analysed for an AutoMix: earlier
} // namespace

audio::EngineEvents Player::makeEvents() {
    audio::EngineEvents ev;
    ev.onState = [this](audio::State s, uint64_t tag) {
        const uint64_t at = tickMs();   // when the engine said so (the UI thread may take a while to hear it)
        Dispatcher::post([this, s, tag, at] { onEngineState(s, tag, at); });
    };
    ev.onEnded = [this](uint64_t f, uint64_t n) { Dispatcher::post([this, f, n] { onEngineEnded(f, n); }); };
    ev.onError = [this](audio::ErrorKind k, const std::string& m, uint64_t tag) {
        Dispatcher::post([this, k, m, tag] { onEngineError(k, m, tag); });
    };
    ev.onTitle = [this](const std::string& title, uint64_t tag) { Dispatcher::post([this, title, tag] { onEngineTitle(title, tag); }); };
    ev.onPreview = [this](audio::State s, uint64_t tag) { Dispatcher::post([this, s, tag] { onEnginePreview(s, tag); }); };
    return ev;
}

Player::Player(youtube::MatchService& matcher) : matcher_(matcher) {
    engine_ = std::make_unique<audio::AudioEngine>(makeEvents());
    allowWebm_ = audio::AudioEngine::supportsWebm();
    const auto& s = Settings::get();
#ifdef __ANDROID__
    engine_->setVolume(1.f);   // Android: the system's media volume alone (no volume control in the app)
#else
    engine_->setVolume(s.volume);
#endif
    applyAudioSettings();
    shuffle_ = s.shuffle;
    repeat_ = s.repeat;
    ST_LOG_INFO("player", "webm/opus decode supported: {}", allowWebm_);
    // Prefetch check every second (cheap; only does work near the end of a track).
    g_timerOwner = this;
#ifdef _WIN32
    timer_ = SetTimer(nullptr, 0, 1000, [](HWND, UINT, UINT_PTR, DWORD) {
        if (g_timerOwner) g_timerOwner->maybePrefetch();
    });
#else
    static void (*arm)() = nullptr;
    arm = [] {
        g_prefetchTick = Dispatcher::postDelayed(std::chrono::seconds(1), [] {
            if (!g_timerOwner) return;
            g_timerOwner->maybePrefetch();
            arm();
        });
    };
    arm();
#endif
}

Player::~Player() {
#ifdef _WIN32
    if (timer_) KillTimer(nullptr, timer_);
#else
    Dispatcher::cancelDelayed(g_prefetchTick);
#endif
    g_timerOwner = nullptr;
    if (resolveCts_) resolveCts_->cancel();
    if (prefetchCts_) prefetchCts_->cancel();
    if (previewCts_) previewCts_->cancel();
    remote_.reset();
    engine_.reset();   // joins the engine thread before members die
}

const Track* Player::current() const {
    if (pos_ < 0 || pos_ >= static_cast<int>(order_.size())) return nullptr;
    return &items_[order_[pos_]];
}

int64_t Player::positionMs() const {
    if (pendingSeekMs_ >= 0) return pendingSeekMs_;
    if (outTag() != currentTag_) return 0;
    return outPosition();
}

int64_t Player::durationMs() const {
    if (live_) return 0;
    const int64_t d = outTag() == currentTag_ ? outDuration() : 0;
    if (d > 0) return d;
    const Track* t = current();
    return t ? t->durationMs : 0;
}

float Player::bufferedFraction() const {
    if (remote_) return 0.f;
    return engine_->currentTag() == currentTag_ ? engine_->bufferedFraction() : 0.f;
}

void Player::notify() {
    if (onChanged) onChanged();
}

// --- queue management --------------------------------------------------------------------------------

void Player::rebuildOrder(int keepItemIndex) {
    const int n = static_cast<int>(items_.size());
    order_.resize(n);
    for (int i = 0; i < n; ++i) order_[i] = i;
    if (shuffle_ && n > 1) {
        std::mt19937 rng(std::random_device{}());
        std::shuffle(order_.begin(), order_.end(), rng);
        // The kept (current) item goes first so "next" walks the shuffled remainder.
        if (keepItemIndex >= 0) {
            auto it = std::find(order_.begin(), order_.end(), keepItemIndex);
            std::rotate(order_.begin(), it, it + 1);
        }
        pos_ = keepItemIndex >= 0 ? 0 : -1;
    } else {
        pos_ = keepItemIndex;
    }
}

void Player::playContext(std::vector<Track> tracks, int startIndex, PlayContext context) {
    if (CommandArgs a{&tracks, startIndex}; filtered(Command::PlayContext, a)) return;
    // Skip unplayable (local / region-locked) items when choosing the start.
    std::vector<Track> playable;
    playable.reserve(tracks.size());
    int start = 0;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        if (!tracks[i].playable || tracks[i].name.empty()) continue;
        if (i <= startIndex) start = static_cast<int>(playable.size());
        playable.push_back(std::move(tracks[i]));
    }
    if (playable.empty()) return;
    if (startIndex < 0) {
        // No row picked (header play / shuffle): start on a track the player may choose by itself.
        std::vector<int> candidates;
        for (int i = 0; i < static_cast<int>(playable.size()); ++i)
            if (!shouldSkip || !shouldSkip(playable[i])) candidates.push_back(i);
        if (candidates.empty()) {
            if (onError) onError(tr(L"Listedeki tüm şarkılar kara listede"));
            return;
        }
        start = shuffle_ ? candidates[std::random_device{}() % candidates.size()] : candidates.front();
    }
    items_ = std::move(playable);
    context_ = std::move(context);
    ++queueGen_;
    failStreak_ = 0;
    dropPrepared();
    rebuildOrder(start);
    loadCurrent(0, true);
}

void Player::playContextAt(std::vector<Track> tracks, int startIndex, PlayContext context, int64_t startMs, bool autoplay) {
    std::vector<Track> playable;
    playable.reserve(tracks.size());
    int start = 0;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        if (!tracks[i].playable || tracks[i].name.empty()) continue;
        if (i <= startIndex) start = static_cast<int>(playable.size());
        playable.push_back(std::move(tracks[i]));
    }
    if (playable.empty()) return;
    items_ = std::move(playable);
    context_ = std::move(context);
    ++queueGen_;
    failStreak_ = 0;
    dropPrepared();
    rebuildOrder(start);
    if (shuffle_ && items_.size() > 1) {   // the given order is the order (a guest mirrors the host's play order)
        for (size_t i = 0; i < order_.size(); ++i) order_[i] = static_cast<int>(i);
        pos_ = start;
    }
    retries_ = 0;
    endedAtEnd_ = false;
    preloadFailed_.clear();
    clearLiveTitle();
    startResolve(pos_, std::max<int64_t>(0, startMs), autoplay, false);
    if (const Track* t = current(); t && onTrackChanged) onTrackChanged(*t);
    notify();
}

int Player::firstPlayable(const std::vector<Track>& tracks) const {
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i)
        if (tracks[i].playable && !tracks[i].name.empty() && (!shouldSkip || !shouldSkip(tracks[i]))) return i;
    return -1;
}

int Player::extend(const std::vector<Track>& tracks) {
    if (CommandArgs a{&tracks}; filtered(Command::Extend, a)) return 0;
    if (items_.empty()) return 0;   // nothing to continue: callers start a context instead
    int added = 0;
    for (const auto& t : tracks) {
        if (!t.playable || t.name.empty()) continue;
        items_.push_back(t);
        order_.push_back(static_cast<int>(items_.size()) - 1);
        ++added;
    }
    if (added == 0) return 0;
    // The queue had already run out: go on with the first new track.
    if (endedAtEnd_ && status_ == Status::Idle) {
        if (const int next = playableFrom(pos_ + 1, 1); next >= 0) {
            pos_ = next;
            loadCurrent(0, true);
            return added;
        }
    }
    notify();
    return added;
}

void Player::skipRulesChanged() {
    // Blocking the prepared track, or unblocking one before it, changes what plays next: prepare again (the 1 s
    // prefetch tick does). A prefetch in flight is dropped too.
    if (!prepared_ || prepared_->orderIndex != upcomingSlot()) dropPrepared();
    notify();
}

int Player::dropRecommendations() {
    std::vector<char> drop(items_.size(), 0);
    int dropped = 0;
    for (int i = pos_ + 1; i < static_cast<int>(order_.size()); ++i) {
        if (items_[order_[i]].recommended && !drop[order_[i]]) {
            drop[order_[i]] = 1;
            ++dropped;
        }
    }
    if (dropped == 0) return 0;
    // Compact items_ too (the slots before the current one never hold a dropped item: only upcoming ones go).
    std::vector<int> newIndex(items_.size(), -1);
    std::vector<Track> kept;
    kept.reserve(items_.size() - dropped);
    for (size_t i = 0; i < items_.size(); ++i) {
        if (drop[i]) continue;
        newIndex[i] = static_cast<int>(kept.size());
        kept.push_back(std::move(items_[i]));
    }
    std::vector<int> order;
    order.reserve(order_.size());
    for (int item : order_)
        if (!drop[item]) order.push_back(newIndex[item]);
    items_ = std::move(kept);
    order_ = std::move(order);   // pos_ is unchanged: everything removed lay after it
    dropPrepared();
    notify();
    return dropped;
}

void Player::clearRecommended(const std::string& trackId) {
    bool changed = false;
    for (auto& t : items_) {
        if (t.recommended && t.id == trackId) {
            t.recommended = false;
            changed = true;
        }
    }
    if (changed) notify();
}

int Player::updateTrackInfo(const Track& t) {
    int changed = 0;
    for (auto& item : items_) {
        if (item.id != t.id) continue;
        item.name = t.name;
        item.artists = t.artists;
        item.album = t.album;
        item.trackNumber = t.trackNumber;
        if (t.durationMs > 0) item.durationMs = t.durationMs;
        ++changed;
    }
    if (changed) notify();
    return changed;
}

bool Player::skipped(int orderIndex) const {
    return shouldSkip && shouldSkip(items_[order_[orderIndex]]);
}

int Player::playableFrom(int orderIndex, int step) const {
    for (int i = orderIndex; i >= 0 && i < static_cast<int>(order_.size()); i += step)
        if (!skipped(i)) return i;
    return -1;
}

int Player::countPlayable() const {
    int n = 0;
    for (int i = 0; i < static_cast<int>(order_.size()); ++i)
        if (!skipped(i)) ++n;
    return n;
}

int Player::upcomingSlot() const {
    if (pos_ < 0 || pos_ >= static_cast<int>(order_.size())) return -1;
    if (repeat_ == RepeatMode::One) return pos_;
    if (const int next = playableFrom(pos_ + 1, 1); next >= 0) return next;
    return repeat_ == RepeatMode::All && !shuffle_ ? playableFrom(0, 1) : -1;   // shuffle reorders on wrap
}

void Player::dropPrepared() {
    prepared_.reset();
    prefetchTag_ = 0;
    if (prefetchCts_) {
        prefetchCts_->cancel();
        prefetchCts_.reset();
    }
    outClearPreload();
}

int Player::remainingPlayable(int limit) const {
    int n = 0;
    for (int i = std::max(pos_ + 1, 0); i < static_cast<int>(order_.size()) && n < limit; ++i)
        if (!skipped(i)) ++n;
    return n;
}

// Asked after a track starts and when the queue runs out; posted so the handler never runs inside a load. A station
// list is not extended with songs.
void Player::checkQueueLow() {
    if (!onQueueLow || repeat_ != RepeatMode::Off || live_) return;
    Dispatcher::post([this, ref = life_.ref()] {
        if (ref.expired() || !onQueueLow || repeat_ != RepeatMode::Off || !current()) return;
        if (remainingPlayable(2) <= 1) onQueueLow();
    });
}

void Player::replaceUpcoming(std::vector<Track> tracks, PlayContext context) {
    if (CommandArgs a{&tracks}; filtered(Command::ReplaceUpcoming, a)) return;
    const Track* cur = current();
    if (!cur) {
        playContext(std::move(tracks), 0, std::move(context));
        return;
    }
    std::vector<Track> items{*cur};
    for (auto& t : tracks)
        if (t.playable && !t.name.empty()) items.push_back(std::move(t));
    items_ = std::move(items);
    context_ = std::move(context);
    ++queueGen_;
    failStreak_ = 0;
    dropPrepared();
    rebuildOrder(0);   // the current track (item 0) stays at the play slot; shuffle mixes the rest
    notify();
    checkQueueLow();
}

void Player::playNext(const Track& track) {
    if (commandFilter) {
        const std::vector<Track> one{track};
        if (CommandArgs a{&one}; filtered(Command::PlayNext, a)) return;
    }
    if (items_.empty()) {
        playContext({track}, 0, {"queue", tr(L"Sıra")});
        return;
    }
    items_.push_back(track);
    items_.back().queued = true;   // the user's own pick: the queue panel's "Sırada"
    order_.insert(order_.begin() + pos_ + 1, static_cast<int>(items_.size()) - 1);
    dropPrepared();
    notify();
}

void Player::enqueue(const std::vector<Track>& tracks) {
    if (CommandArgs a{&tracks}; filtered(Command::Enqueue, a)) return;
    if (items_.empty()) {
        playContext(tracks, 0, {"queue", tr(L"Sıra")});
        return;
    }
    // The user's queue plays before the rest of the context (as Spotify's does): after the run of queued songs that
    // follows the current one, in front of the context's next song. Nothing queued yet: right after the current one.
    int at = std::clamp(pos_ + 1, 0, static_cast<int>(order_.size()));
    while (at < static_cast<int>(order_.size()) && items_[order_[at]].queued) ++at;
    int added = 0;
    for (const auto& t : tracks) {
        if (!t.playable) continue;
        items_.push_back(t);
        items_.back().queued = true;
        order_.insert(order_.begin() + at + added, static_cast<int>(items_.size()) - 1);
        ++added;
    }
    if (added == 0) return;
    // What plays next may have changed: prepare again (the prefetch tick does).
    if (prepared_ && prepared_->orderIndex >= at) dropPrepared();
    notify();
}

int Player::insertAt(int orderIndex, const std::vector<Track>& tracks) {
    if (CommandArgs a{&tracks, orderIndex}; filtered(Command::InsertAt, a)) return 0;
    if (items_.empty()) {
        const int n = static_cast<int>(std::count_if(tracks.begin(), tracks.end(),
                                                     [](const Track& t) { return t.playable && !t.name.empty(); }));
        if (n > 0) playContext(tracks, 0, {"queue", tr(L"Sıra")});
        return n;
    }
    const int at = std::clamp(orderIndex, pos_ + 1, static_cast<int>(order_.size()));
    int added = 0;
    for (const auto& t : tracks) {
        if (!t.playable || t.name.empty()) continue;
        items_.push_back(t);
        items_.back().queued = !t.recommended;   // smart shuffle's picks are no user picks
        order_.insert(order_.begin() + at + added, static_cast<int>(items_.size()) - 1);
        ++added;
    }
    if (added == 0) return 0;
    // What plays next may have changed: prepare again (the prefetch tick does).
    if (prepared_ && prepared_->orderIndex >= at) dropPrepared();
    // The queue had already run out: go on with the first new track (as extend()).
    if (endedAtEnd_ && status_ == Status::Idle) {
        if (const int next = playableFrom(pos_ + 1, 1); next >= 0) {
            pos_ = next;
            loadCurrent(0, true);
            return added;
        }
    }
    notify();
    return added;
}

void Player::jumpTo(int orderIndex) {
    if (CommandArgs a{nullptr, orderIndex}; filtered(Command::JumpTo, a)) return;
    if (orderIndex < 0 || orderIndex >= static_cast<int>(order_.size())) return;
    failStreak_ = 0;
    pos_ = orderIndex;
    loadCurrent(0, true);
}

void Player::removeAt(int orderIndex) {
    if (CommandArgs a{nullptr, orderIndex}; filtered(Command::RemoveAt, a)) return;
    if (orderIndex < 0 || orderIndex >= static_cast<int>(order_.size()) || orderIndex == pos_) return;
    order_.erase(order_.begin() + orderIndex);
    if (orderIndex < pos_) --pos_;
    // The prepared slot can lie beyond skipped rows: keep it pointing at the same item (a prefetch in flight re-checks
    // its slot when it lands).
    if (prepared_) {
        if (prepared_->orderIndex == orderIndex) dropPrepared();
        else if (orderIndex < prepared_->orderIndex) --prepared_->orderIndex;
    }
    notify();
}

void Player::move(int from, int to) {
    if (CommandArgs a{nullptr, from, to}; filtered(Command::Move, a)) return;
    const int n = static_cast<int>(order_.size());
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    const int item = order_[from];
    order_.erase(order_.begin() + from);
    order_.insert(order_.begin() + to, item);
    if (from == pos_) pos_ = to;
    else {
        if (from < pos_ && to >= pos_) --pos_;
        else if (from > pos_ && to <= pos_) ++pos_;
    }
    dropPrepared();
    notify();
}

bool Player::reorderUpcoming(const std::vector<int>& next) {
    if (pos_ < 0 || (commandFilter && unfiltered_ == 0)) return false;
    const auto from = order_.begin() + pos_ + 1;
    if (static_cast<size_t>(order_.end() - from) != next.size() || !std::is_permutation(from, order_.end(), next.begin()))
        return false;
    if (std::equal(from, order_.end(), next.begin())) return true;
    std::copy(next.begin(), next.end(), from);
    dropPrepared();
    notify();
    return true;
}

void Player::clearQueue() {
    if (filtered(Command::ClearQueue)) return;
    if (pos_ < 0) return;
    const int cur = order_[pos_];
    order_ = {cur};
    pos_ = 0;
    dropPrepared();
    notify();
}

bool Player::restoreOrder(const std::vector<int>& order, int pos) {
    const int n = static_cast<int>(items_.size());
    if (pos_ < 0 || pos < 0 || pos >= static_cast<int>(order.size()) || order[pos] != order_[pos_]) return false;
    std::vector<char> listed(static_cast<size_t>(n), 0);
    for (int i : order) {
        if (i < 0 || i >= n || listed[i]) return false;
        listed[i] = 1;
    }
    if (filtered(Command::Move)) return false;
    std::vector<int> restored = order;
    for (int i : order_)
        if (!listed[i]) restored.push_back(i);   // added after the clear
    order_ = std::move(restored);
    pos_ = pos;
    dropPrepared();
    notify();
    return true;
}

void Player::setShuffle(bool on) {
    if (CommandArgs a{nullptr, on ? 1 : 0}; shuffle_ != on && filtered(Command::Shuffle, a)) return;
    if (shuffle_ == on) return;
    shuffle_ = on;
    Settings::get().shuffle = on;
    Settings::get().markDirty();
    if (!items_.empty()) {
        const int cur = pos_ >= 0 ? order_[pos_] : -1;
        rebuildOrder(cur);
        dropPrepared();
    }
    notify();
}

void Player::setRepeat(RepeatMode mode) {
    if (CommandArgs a{nullptr, static_cast<int>(mode)}; filtered(Command::Repeat, a)) return;
    repeat_ = mode;
    Settings::get().repeat = mode;
    Settings::get().markDirty();
    dropPrepared();
    notify();
}

void Player::cycleRepeat() {
    setRepeat(repeat_ == RepeatMode::Off ? RepeatMode::All : repeat_ == RepeatMode::All ? RepeatMode::One : RepeatMode::Off);
}

void Player::setVolume(float v) {
    if (remote_) {   // the device's own volume; this PC's stays as it was
        remote_->setVolume(v);
        return;
    }
    engine_->setVolume(v);
    Settings::get().volume = v;
    Settings::get().markDirty();
}

// --- transport ----------------------------------------------------------------------------------------

void Player::applyAudioSettings() {
    const auto& s = Settings::get();
    audio::EqSettings eq;
    eq.enabled = s.eqEnabled;
    eq.preampDb = s.eqPreampDb;
    for (size_t i = 0; i < eq.gainsDb.size() && i < s.eqGains.size(); ++i) eq.gainsDb[i] = s.eqGains[i];
    engine_->setEqualizer(eq);
    engine_->setCrossfeed(audio::crossfeedFromId(s.crossfeed));
    engine_->setOutputDevice(toWide(s.outputDeviceId));
    // SHADETUBE_EXCLUSIVE=1 / 0 overrides the setting (the player test programs and a sandboxed app in exclusive mode).
    static const int forced = [] {
        const std::string v = envVar("SHADETUBE_EXCLUSIVE");
        return v.empty() ? -1 : (v[0] == '1' ? 1 : 0);
    }();
    engine_->setExclusive(forced >= 0 ? forced == 1 : s.exclusiveAudio);
}

float Player::speedFor(const Track& t) {
    const auto& s = Settings::get();
    return catalog::isPodcastId(t.id) ? s.podcastSpeed : s.musicSpeed;
}

float Player::speed() const {
    const Track* t = current();
    return !t || live_ || remote_ ? 1.f : speedFor(*t);
}

void Player::setSpeed(float speed) {
    if (CommandArgs a{nullptr, -1, -1, static_cast<int64_t>(speed * 1000)}; filtered(Command::Speed, a)) return;
    const Track* t = current();
    if (!t || live_ || remote_) return;
    speed = std::clamp(speed, 0.5f, 3.f);
    auto& s = Settings::get();
    (catalog::isPodcastId(t->id) ? s.podcastSpeed : s.musicSpeed) = speed;
    s.markDirty();
    engine_->setSpeed(speed);
    // A prepared next item carries the old speed (and a crossfade that only works at 1x): prepare it again.
    if (prepared_) dropPrepared();
    notify();
}

void Player::refreshSpeech() {
    const Track* t = current();
    if (!t || live_ || !currentTag_ || remote_) return;   // a cast device plays it as it is
    engine_->setSpeech(currentTag_, speechOf(*t));
}

void Player::togglePause() {
    if (filtered(Command::TogglePause)) return;
    if (status_ == Status::Playing || status_ == Status::Buffering) pause();
    else play();
}

void Player::play() {
    if (!current() || filtered(Command::Play)) return;
    // Nothing loaded in the engine (restored session, error, end of queue): resolve and start.
    if (status_ == Status::Error || status_ == Status::Idle || currentTag_ == 0 || outTag() != currentTag_) {
        loadCurrent(std::max<int64_t>(0, positionMs()), true);
        return;
    }
    if (remote_) remote_->play();
    else engine_->play();
}

void Player::pause() {
    if (filtered(Command::Pause)) return;
    if (remote_) remote_->pause();
    else engine_->pause();
}

void Player::seek(int64_t ms) {
    if (!current() || live_) return;
    if (CommandArgs a{nullptr, -1, -1, ms}; filtered(Command::Seek, a)) return;
    // An item whose length is not known yet (resolving, no catalog duration) takes the position as it is: the engine
    // keeps it within the track once it knows.
    const int64_t dur = durationMs();
    ms = dur > 0 ? std::clamp<int64_t>(ms, 0, std::max<int64_t>(0, dur - 250)) : std::max<int64_t>(0, ms);
    if (status_ == Status::Resolving) {
        pendingSeekMs_ = ms;
        return;
    }
    if (remote_) remote_->seek(ms);
    else engine_->seek(ms);
    pendingSeekMs_ = ms;   // shown until the engine reports the new position
    Dispatcher::post([this] { pendingSeekMs_ = -1; });
    notify();
}

void Player::next() {
    if (filtered(Command::Next)) return;
    failStreak_ = 0;
    advance(true);
}

void Player::previous() {
    if (!current() || filtered(Command::Previous)) return;
    failStreak_ = 0;
    const int prev = pos_ > 0 ? playableFrom(pos_ - 1, -1) : -1;
    if (live_ && prev < 0) return;   // a station has no start to go back to
    if (!live_ && (positionMs() > 3000 || prev < 0)) {
        seek(0);
        if (status_ == Status::Paused) play();
        return;
    }
    pos_ = prev;
    loadCurrent(0, true);
}

void Player::advance(bool userInitiated) {
    if (order_.empty()) return;
    if (!userInitiated && repeat_ == RepeatMode::One) {
        loadCurrent(0, true);
        return;
    }
    // Blocked items (shouldSkip) are passed over; the wrap (repeat all / "next" on the last track) restarts at the
    // first playable slot.
    if (const int next = playableFrom(pos_ + 1, 1); next >= 0) {
        pos_ = next;
    } else if (repeat_ != RepeatMode::Off || userInitiated) {
        if (playableFrom(0, 1) < 0) {   // everything is blocked: stay on the finished item (Play replays it)
            if (pos_ < 0) pos_ = 0;
            stopAtEnd();
            return;
        }
        if (shuffle_) rebuildOrder(-1);
        pos_ = playableFrom(0, 1);
    } else {
        stopAtEnd();
        return;
    }
    loadCurrent(0, true);
}

void Player::stopAtEnd() {
    status_ = Status::Idle;
    outStop();
    endedAtEnd_ = true;
    notify();
    checkQueueLow();
}

void Player::scheduleErrorAdvance() {
    errorTag_ = currentTag_;
#ifdef _WIN32
    SetTimer(nullptr, 0, 1500, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        // Only if the failed load is still the current one (the user may have picked another track meanwhile).
        if (Player* p = g_timerOwner; p && p->status_ == Status::Error && p->currentTag_ == p->errorTag_) p->advanceAfterError();
    });
#else
    Dispatcher::postDelayed(std::chrono::milliseconds(1500), [] {
        // Only if the failed load is still the current one (the user may have picked another track meanwhile).
        if (Player* p = g_timerOwner; p && p->status_ == Status::Error && p->currentTag_ == p->errorTag_) p->advanceAfterError();
    });
#endif
}

// A track failed for good (no YouTube match, unreadable file, stream error): go on with the next track the player may
// pick. Never back onto the failed slot, and a failure streak as long as the playable queue stops instead of looping.
void Player::advanceAfterError() {
    if (order_.empty()) return;
    ++failStreak_;
    const int failed = pos_;
    int next = playableFrom(pos_ + 1, 1);
    if (next < 0) {
        if (repeat_ == RepeatMode::Off) {   // the queue ran out (endless playback may still extend it)
            failStreak_ = 0;
            stopAtEnd();
            return;
        }
        next = playableFrom(0, 1);   // repeat one / all: wrap, without reshuffling
    }
    if (next < 0 || next == failed || failStreak_ >= std::max(1, countPlayable())) {
        ST_LOG_WARN("player", "{} failures in a row: stopping", failStreak_);
        failStreak_ = 0;
        status_ = Status::Idle;
        outStop();
        if (onError) onError(tr(L"Çalınabilir şarkı bulunamadı"));
        notify();
        return;
    }
    pos_ = next;
    loadCurrent(0, true);
}

void Player::useMatch(const youtube::Match& match) {
    const Track* t = current();
    if (!t || live_ || direct_ || filtered(Command::UseMatch)) return;
    matcher_.pin(t->id, match);
    const int64_t at = positionMs();
    loadCurrent(at, status_ != Status::Paused);
}

void Player::matchChanged(const std::string& trackId) {
    const int slot = upcomingSlot();
    const bool next = slot >= 0 && slot < static_cast<int>(order_.size()) && items_[order_[slot]].id == trackId;
    if ((prepared_ && prepared_->trackId == trackId) || (next && prefetchTag_ != 0)) dropPrepared();
}

// --- loading --------------------------------------------------------------------------------------------

// Loudness normalisation (Settings::normalizeVolume) brings every track to Settings::loudnessTarget: YouTube reports a
// stream's loudness against its -14 LUFS reference, local files carry ReplayGain (a gain to -18 LUFS). Without the
// peak levels boosts stay modest (+4 dB, +8 dB at the loud / very loud targets) and the engine's limiter catches their peaks.
namespace {
double maxBoostDb() { return Settings::get().loudnessTarget >= -12 ? 8.0 : 4.0; }
} // namespace

audio::StreamSource Player::sourceFor(const Resolution& res, uint64_t tag, int64_t durationHint, bool keep) const {
    const youtube::Resolved& r = res.r;
    audio::StreamSource s;
    if (!res.cachePath.empty()) {
        s.localPath = res.cachePath;   // mapped read-only, like a download
    } else {
        s.url = r.stream.url;
        s.contentLength = r.stream.contentLength;
        // The whole stream arrived: the song cache keeps it (on the download thread; the playing buffer is untouched).
        if (keep && cache_)
            if (auto song = AudioCache::songFor(r, res.profile, res.trackId))
                s.onComplete = [cache = cache_, song = std::move(*song)](const uint8_t* data, int64_t length) {
                    cache->store(song, data, length);
                };
    }
    s.mimeType = r.stream.mimeType;
    s.durationMsHint = durationHint;
    s.tag = tag;
    const auto& st = Settings::get();
    if (st.normalizeVolume && r.stream.loudnessDb)
        s.gainDb = static_cast<float>(std::clamp(st.loudnessTarget + 14 - *r.stream.loudnessDb, -20.0, maxBoostDb()));
    return s;
}

audio::StreamSource Player::localSource(const std::wstring& path, uint64_t tag, int64_t durationHint) const {
    audio::StreamSource s;
    s.localPath = path;
    s.mimeType = localMimeType(path);
    s.durationMsHint = durationHint;
    s.tag = tag;
    const auto& st = Settings::get();
    if (st.normalizeVolume) {
        s.replayGain = true;
        s.gainDb = static_cast<float>(st.loudnessTarget + 18);
        s.maxBoostDb = static_cast<float>(maxBoostDb());
    }
    return s;
}

int Player::crossfadeInto(int orderIndex) const {
    const int sec = Settings::get().crossfadeSec;
    const Track* a = current();
    if (remote_) return 0;   // a cast device plays one item after the other
    if (sec <= 0 || !a || orderIndex < 0 || orderIndex >= static_cast<int>(order_.size()) || orderIndex == pos_) return 0;
    const Track& b = items_[order_[orderIndex]];
    // An album playing in order stays gapless (live records, DJ mixes and concept albums flow into the next track).
    if (!a->album.id.empty() && a->album.id == b.album.id &&
        (a->trackNumber <= 0 || b.trackNumber <= 0 || b.trackNumber == a->trackNumber + 1))
        return 0;
    // Spoken word never fades into music or the next episode; nor does anything play faster or slower.
    if (catalog::isPodcastId(a->id) || catalog::isPodcastId(b.id)) return 0;
    if (speedFor(*a) != 1.f || speedFor(b) != 1.f) return 0;
    return sec * 1000;
}

audio::Transition Player::transitionFor(const Track& t) const {
    const auto& s = Settings::get();
    if (s.transition == "crossfade") return audio::Transition::Crossfade;
    // AutoMix: songs only (an episode never mixes), and not while following a listen-together host: the host's song
    // changes are what a guest follows, a beat-matched overlap would only stretch the drift between them.
    if (s.transition == "automix" && s.crossfadeSec > 0 && !followingHost_ && !catalog::isPodcastId(t.id))
        return audio::Transition::AutoMix;
    return audio::Transition::Smart;
}

void Player::loadCurrent(int64_t startMs, bool autoplay) {
    const Track* t = current();
    if (!t) return;
    retries_ = 0;
    endedAtEnd_ = false;
    preloadFailed_.clear();
    clearLiveTitle();
    // Gapless handoff already prepared for exactly this slot?
    if (prepared_ && prepared_->orderIndex == pos_ && startMs == 0) {
        currentTag_ = prepared_->tag;
        currentCacheKey_ = prepared_->cacheKey;
        currentLocal_ = !prepared_->source.localPath.empty() && currentCacheKey_.empty();
        live_ = false;
        direct_ = false;
        if (currentLocal_) match_.reset();
        else match_ = prepared_->resolved.match;
        stream_ = prepared_->resolved.stream;
        loadStartedAt_ = autoplay ? tickMs() : 0;
        loadVia_ = "preloaded";
        outOpen(prepared_->source, *t, 0, autoplay);
        prepared_.reset();
        status_ = Status::Buffering;
        if (onTrackChanged) onTrackChanged(*t);
        notify();
        checkQueueLow();
        return;
    }
    dropPrepared();
    // A podcast episode continues where it was left (asked only for a start from the beginning).
    if (startMs == 0 && startPositionFor) startMs = std::max<int64_t>(0, startPositionFor(*t));
    startResolve(pos_, startMs, autoplay, false);
    if (onTrackChanged) onTrackChanged(*t);
    notify();
    checkQueueLow();
}

std::string Player::localMimeType(const std::wstring& path) {
    const size_t dot = path.rfind(L'.');
    if (dot == std::wstring::npos || path.find_first_of(L"\\/", dot) != std::wstring::npos) return {};
    std::wstring ext = path.substr(dot + 1);
    for (auto& ch : ext) ch = static_cast<wchar_t>(towlower(ch));
    // Media Foundation byte-stream handlers are registered by these types (HKLM ...\ByteStreamHandlers). Ogg and
    // WebM / Matroska with Opus or Vorbis don't need one: the engine sniffs them and decodes them itself.
    static const std::pair<const wchar_t*, const char*> kTypes[] = {
        {L"mp3", "audio/mpeg"},  {L"m4a", "audio/mp4"},      {L"mp4", "audio/mp4"},   {L"m4b", "audio/mp4"},
        {L"aac", "audio/aac"},   {L"adts", "audio/aac"},     {L"flac", "audio/flac"}, {L"wav", "audio/wav"},
        {L"wave", "audio/wav"},  {L"wma", "audio/x-ms-wma"}, {L"ogg", "audio/ogg"},   {L"oga", "audio/ogg"},
        {L"opus", "audio/ogg"},  {L"webm", "audio/webm"},    {L"weba", "audio/webm"}, {L"mka", "audio/x-matroska"},
    };
    for (const auto& [e, mime] : kTypes)
        if (ext == e) return mime;
    return {};
}

// Worker thread. The song cache first: the video this track plays (as MatchService::resolve() would pick it) in the
// format the current quality picks is played from its file, without a request. Otherwise the usual resolve; when it
// fails (offline, YouTube refusing), any cached format of the song; when it picked a format another quality setting
// already cached, that file.
Player::Resolution Player::resolveSong(youtube::MatchService& matcher, AudioCache* cache, const Track& track, bool webm,
                                       bool low, bool refresh, bool canWebm, const YoutubeExplode::CancellationToken& ct) {
    Resolution res;
    res.profile = AudioCache::profile(webm, low, matcher.premiumActive());
    res.trackId = track.id;
    std::optional<youtube::Match> known = matcher.cachedMatch(track.id);   // listen together, manual or persisted
    // A kept match that isn't the remix the track names: resolve() looks again, so not its cached stream now.
    if (known && matcher.keptMatchStale(track)) known.reset();
    // A song that names its video (YouTube Music, a pasted link: "yt:<videoId>", also when a copy lost Track::videoId).
    std::string pinned = track.videoId;
    if (pinned.empty() && track.id.size() == 14 && track.id.rfind("yt:", 0) == 0) pinned = track.id.substr(3);
    if (!known && !pinned.empty()) {
        youtube::Match m;
        m.videoId = pinned;
        m.title = track.name;
        m.score = 100;
        m.manual = true;
        known = std::move(m);
    }
    auto fromCache = [&res](AudioCache::Hit& hit, youtube::Match match) {
        res.r.match = std::move(match);
        res.r.stream = hit.song.stream();
        res.cachePath = std::move(hit.path);
        res.cacheKey = hit.song.key;
        return res;
    };
    if (cache && !refresh && known)
        if (auto hit = cache->find(known->videoId, res.profile, track.id)) {
            // Maksimum: a cached stream without Premium audio while the song's other candidates are due a look
            // (MatchService::preferPremium) is resolved instead.
            if (youtube::isPremiumItag(hit->song.itag) || !matcher.premiumSearchDue(*known)) return fromCache(*hit, *known);
        }
    try {
        res.r = matcher.resolveForPlayback(track, webm, low, refresh, ct);
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        auto hit = cache ? cache->findAny(known ? known->videoId : std::string{}, track.id, canWebm) : std::nullopt;
        if (!hit) throw;
        ST_LOG_WARN("player", "\"{}\" could not be resolved ({}): playing its cached stream {}", track.name, e.what(), hit->song.key);
        youtube::Match m = known && known->videoId == hit->song.videoId ? *known : hit->song.match;
        return fromCache(*hit, std::move(m));
    }
    if (cache && !res.r.match.videoId.empty() && res.r.stream.itag > 0)
        if (auto hit = cache->findFormat(res.r.match.videoId, res.r.stream.itag, res.profile, track.id)) {
            youtube::Match m = res.r.match;
            return fromCache(*hit, std::move(m));
        }
    return res;
}

void Player::startResolve(int orderIndex, int64_t startMs, bool autoplay, bool bypassStreamCache) {
    if (resolveCts_) resolveCts_->cancel();
    resolveCts_ = std::make_shared<YoutubeExplode::CancellationTokenSource>();
    const uint64_t tag = ++tagCounter_;
    currentTag_ = tag;
    status_ = Status::Resolving;
    match_.reset();
    currentCacheKey_.clear();
    loadStartedAt_ = autoplay ? tickMs() : 0;
    loadVia_ = "network";
    pendingSeekMs_ = startMs > 0 ? startMs : -1;
    outStop();   // release the previous track's buffers right away

    const Track track = items_[order_[orderIndex]];

    // Internet radio: an endless stream straight from the station (no match, no duration; a start position only
    // matters to tracks, so a restored station resumes live).
    const std::optional<LiveStream> live = liveStreamFor ? liveStreamFor(track) : std::nullopt;
    live_ = live.has_value();
    direct_ = false;
    if (live) {
        currentLocal_ = false;
        loadVia_ = "station";
        stream_ = {};
        pendingSeekMs_ = -1;
        status_ = Status::Buffering;
        audio::StreamSource s;
        s.url = live->url;
        s.mimeType = live->mimeType;
        s.live = true;
        s.allowLocalNetwork = live->allowLocalNetwork;
        s.tag = tag;
        outOpen(s, track, 0, autoplay);
        notify();
        return;
    }

    // Offline: a downloaded track plays straight from its file — no YouTube match/stream.
    const std::wstring localPath = localFileFor ? localFileFor(track.id) : std::wstring{};
    currentLocal_ = !localPath.empty();
    if (!localPath.empty()) {
        match_.reset();
        stream_ = {};
        loadVia_ = "file";
        status_ = Status::Buffering;
        audio::StreamSource s = localSource(localPath, tag, track.durationMs);
        s.speed = speedFor(track);
        s.transition = transitionFor(track);
        s.speech = speechOf(track);
        outOpen(s, track, startMs, autoplay);
        notify();
        return;
    }

    // Podcast episode: its own media URL (redirects resolved on a worker first), no YouTube match.
    if (std::optional<DirectStream> direct = directStreamFor ? directStreamFor(track) : std::nullopt) {
        direct_ = true;
        match_.reset();
        stream_ = {};
        loadVia_ = "feed";
        auto open = [this, tag, startMs, autoplay, track, durationMs = track.durationMs, speed = speedFor(track),
                     speech = speechOf(track)](const DirectStream& d) {
            status_ = Status::Buffering;
            audio::StreamSource s;
            s.url = d.url;
            s.mimeType = d.mimeType;
            s.contentLength = d.contentLength;
            s.durationMsHint = durationMs;
            s.tag = tag;
            s.speed = speed;
            s.speech = speech;
            s.userAgent = d.userAgent;
            // A seek made while it resolved (seek() keeps it in pendingSeekMs_) wins over the position it started for.
            outOpen(s, track, pendingSeekMs_ >= 0 ? pendingSeekMs_ : startMs, autoplay);
            notify();
        };
        if (!direct->resolve) {
            open(*direct);
            return;
        }
        auto token = resolveCts_->token();
        async(
            Priority::High, life_.ref(), [resolve = direct->resolve, token] { return resolve(token); },
            [this, tag, open, track](Result<DirectStream> r) {
                if (tag != currentTag_) return;   // superseded
                if (r) {
                    open(*r);
                    return;
                }
                const std::string err = r.errorMessage();
                if (err.find("canceled") != std::string::npos) return;
                lastError_ = err;
                status_ = Status::Error;
                pendingSeekMs_ = -1;
                ST_LOG_WARN("player", "episode \"{}\" unavailable: {}", track.name, err);
                if (onError) onError(tr(L"Bölüm çalınamadı — sonrakine geçiliyor"));
                notify();
                scheduleErrorAdvance();
            });
        notify();
        return;
    }

    const bool webm = webmAllowed() && Settings::get().quality != AudioQuality::Normal;
    const bool low = Settings::get().quality == AudioQuality::Normal;
    auto token = resolveCts_->token();
    auto* matcher = &matcher_;
    async(
        Priority::High, life_.ref(),
        [matcher, cache = cache_, track, webm, low, token, bypassStreamCache, canWebm = webmAllowed(),
         drop = std::exchange(dropCacheKey_, {})]() {
            if (cache && !drop.empty()) cache->remove(drop);
            return resolveSong(*matcher, cache, track, webm, low, bypassStreamCache, canWebm, token);
        },
        [this, tag, startMs, autoplay, track](Result<Resolution> r) {
            if (tag != currentTag_) return;   // superseded
            if (!r) {
                const std::string err = r.errorMessage();
                if (err.find("canceled") != std::string::npos) return;
                lastError_ = err;
                status_ = Status::Error;
                pendingSeekMs_ = -1;
                ST_LOG_WARN("player", "resolve failed for \"{}\": {}", track.name, err);
                if (onError)
                    onError(i18n::format(tr(L"\"{}\" için YouTube eşleşmesi bulunamadı"), {toWide(track.name)}));
                notify();
                scheduleErrorAdvance();   // skip ahead after a short pause so the user sees what happened
                return;
            }
            match_ = r->r.match;
            stream_ = r->r.stream;
            currentCacheKey_ = r->cacheKey;
            if (!r->cacheKey.empty()) {
                loadVia_ = "song cache";
                ST_LOG_INFO("player", "\"{}\" plays from the song cache ({}, {} KB)", track.name, r->cacheKey, r->r.stream.contentLength >> 10);
            }
            status_ = Status::Buffering;
            audio::StreamSource s = sourceFor(*r, tag, track.durationMs, true);
            s.speed = speedFor(track);
            s.transition = transitionFor(track);
            outOpen(s, track, pendingSeekMs_ >= 0 ? pendingSeekMs_ : startMs, autoplay);   // a seek made meanwhile wins
            notify();
        });
}

void Player::maybePrefetch() {
    // Nothing is preloaded for or after a live item: a station never ends, and opening one early would stream it.
    // A crossfade needs the next track ready, so it implies preloading.
    const bool preload = remote_ || Settings::get().preloadNext || Settings::get().crossfadeSec > 0;
    if (!preload || status_ != Status::Playing || prepared_ || prefetchTag_ || live_) return;
    const int64_t dur = durationMs(), posMs = positionMs();
    if (dur <= 0 || dur - posMs > kAutoMixPrefetchWindowMs) return;
    const int nextPos = upcomingSlot();   // blocked items are passed over, like advance()
    if (nextPos < 0) return;
    // AutoMix analyses both songs (once both are downloaded) and may start mixing up to ~50 s before the end.
    const bool automix = crossfadeInto(nextPos) > 0 && transitionFor(items_[order_[nextPos]]) == audio::Transition::AutoMix;
    if (!automix && dur - posMs > kPrefetchWindowMs) return;
    const Track track = items_[order_[nextPos]];
    if (liveStreamFor && liveStreamFor(track)) return;
    if (directStreamFor && directStreamFor(track)) return;   // an episode opens when it starts
    if (track.id == preloadFailed_) return;
    // Downloads and local files: nothing to resolve, the engine prepares them straight from disk (gapless / crossfade).
    if (const std::wstring path = localFileFor ? localFileFor(track.id) : std::wstring{}; !path.empty()) {
        Prepared p{++tagCounter_, nextPos, track.id, {}};
        p.source = localSource(path, p.tag, track.durationMs);
        p.source.crossfadeMs = crossfadeInto(nextPos);
        p.source.transition = transitionFor(track);
        p.source.speed = speedFor(track);
        p.source.speech = speechOf(track);
        prepared_ = std::move(p);
        outPreload(prepared_->source, track);
        return;
    }
    const uint64_t tag = ++tagCounter_;
    prefetchTag_ = tag;
    if (prefetchCts_) prefetchCts_->cancel();
    prefetchCts_ = std::make_shared<YoutubeExplode::CancellationTokenSource>();
    auto token = prefetchCts_->token();
    const bool webm = webmAllowed() && Settings::get().quality != AudioQuality::Normal;
    const bool low = Settings::get().quality == AudioQuality::Normal;
    auto* matcher = &matcher_;
    // Tied to the track it was issued for: any track change or slot move meanwhile rejects the result.
    const uint64_t forTag = currentTag_;
    const int forPos = pos_;
    async(
        Priority::Low, life_.ref(),
        [matcher, cache = cache_, track, webm, low, token, canWebm = webmAllowed()] {
            return resolveSong(*matcher, cache, track, webm, low, false, canWebm, token);
        },
        [this, tag, nextPos, track, forTag, forPos](Result<Resolution> r) {
            if (prefetchTag_ != tag) return;
            prefetchTag_ = 0;
            prefetchCts_.reset();
            if (!r) return;   // resolved again when it becomes current
            if (currentTag_ != forTag || pos_ != forPos) return;
            // The queue may have changed meanwhile: keep it only if the same track still plays next.
            if (upcomingSlot() != nextPos || items_[order_[nextPos]].id != track.id) return;
            Prepared p{tag, nextPos, track.id, r->r};
            p.source = sourceFor(*r, tag, track.durationMs, true);
            p.source.crossfadeMs = crossfadeInto(nextPos);
            p.source.transition = transitionFor(track);
            p.source.speed = speedFor(track);
            p.cacheKey = r->cacheKey;
            prepared_ = std::move(p);
            outPreload(prepared_->source, track);
            ST_LOG_DEBUG("player", "preloaded next{}: {}", r->cacheKey.empty() ? "" : " (song cache)", track.name);
        });
}

// --- output: the engine or a cast device ---------------------------------------------------------------------------

void Player::outOpen(const audio::StreamSource& s, const Track& track, int64_t startMs, bool autoplay) {
    if (remote_) remote_->open(s, track, startMs, autoplay);
    else engine_->open(s, startMs, autoplay);
}

void Player::outPreload(const audio::StreamSource& s, const Track& track) {
    if (remote_) remote_->preload(s, track);
    else engine_->preload(s);
}

void Player::outClearPreload() {
    if (remote_) remote_->clearPreload();
    else engine_->clearPreload();
}

void Player::outStop() {
    if (remote_) remote_->stop();
    else engine_->stop();
}

void Player::setRemoteOutput(std::shared_ptr<RemoteOutput> output, bool keepPlaying) {
    if (output == remote_) return;
    stopPreview();
    // What plays (or was about to) continues on the new output where it is.
    const bool wasPlaying = isPlaying() || (status_ == Status::Resolving && loadStartedAt_ != 0);
    const int64_t at = live_ ? 0 : std::max<int64_t>(0, positionMs());
    const bool loaded = current() && currentTag_ != 0 && status_ != Status::Idle && status_ != Status::Error;
    dropPrepared();
    outStop();
    remote_ = std::move(output);
    if (remote_) {
        engine_->stop();
        remote_->setEvents(makeEvents());
    }
    ST_LOG_INFO("player", "output: {}{}", remote_ ? "cast device" : "this PC",
                loaded ? (wasPlaying && keepPlaying ? ", playing on" : ", paused") : "");
    if (loaded) {
        const int keepRetries = retries_;
        startResolve(pos_, at, wasPlaying && keepPlaying, false);
        retries_ = keepRetries;
    } else if (current() && !live_ && at > 0) {
        pendingSeekMs_ = at;   // a restored / stopped item: play starts it there
    }
    notify();
}

// --- engine events ------------------------------------------------------------------------------------------

void Player::onEngineState(audio::State s, uint64_t tag, uint64_t at) {
    if (tag != currentTag_) return;
    switch (s) {
    case audio::State::Loading: status_ = Status::Buffering; break;
    case audio::State::Playing:
        status_ = Status::Playing;
        if (loadStartedAt_) {   // how long the item took from the click (or the track change) to its first sound
            if (const Track* t = current())
                ST_LOG_INFO("player", "\"{}\" playing after {} ms ({})", t->name, at > loadStartedAt_ ? at - loadStartedAt_ : 0,
                            loadVia_);
            loadStartedAt_ = 0;
        }
        // Catalog items without a duration (manual / restored) learn it from the decoder.
        if (pos_ >= 0 && pos_ < static_cast<int>(order_.size()) && items_[order_[pos_]].durationMs <= 0)
            items_[order_[pos_]].durationMs = static_cast<int>(outDuration());
        pendingSeekMs_ = -1;
        retries_ = 0;
        failStreak_ = 0;
        break;
    case audio::State::Paused: status_ = Status::Paused; break;
    case audio::State::Error: status_ = Status::Error; break;
    case audio::State::Ended:
    case audio::State::Idle: break;
    }
    notify();
}

bool Player::followPrepared() {
    // Its slot is re-checked against the queue (it may have moved, or left).
    int slot = prepared_->orderIndex;
    const int n = static_cast<int>(order_.size());
    if (slot < 0 || slot >= n || items_[order_[slot]].id != prepared_->trackId) {
        slot = -1;
        for (int i = std::max(pos_ + 1, 0); i < n && slot < 0; ++i)
            if (items_[order_[i]].id == prepared_->trackId) slot = i;
    }
    if (slot < 0) {
        prepared_.reset();
        return false;
    }
    pos_ = slot;
    currentTag_ = prepared_->tag;
    currentCacheKey_ = prepared_->cacheKey;
    currentLocal_ = !prepared_->source.localPath.empty() && currentCacheKey_.empty();
    loadStartedAt_ = 0;   // already audible (or failed before it was)
    if (currentLocal_) match_.reset();
    else match_ = prepared_->resolved.match;
    stream_ = prepared_->resolved.stream;
    prepared_.reset();
    retries_ = 0;
    live_ = false;
    direct_ = false;
    clearLiveTitle();
    return true;
}

void Player::onEngineEnded(uint64_t finished, uint64_t next) {
    if (finished != currentTag_) return;
    if (next != 0 && prepared_ && prepared_->tag == next) {
        // Gapless: the engine is already playing the prepared track.
        if (!followPrepared()) {   // the prepared item left the queue: load what really comes next
            advance(false);
            return;
        }
        status_ = Status::Playing;
        if (const Track* t = current(); t && onTrackChanged) onTrackChanged(*t);
        notify();
        checkQueueLow();
        return;
    }
    advance(false);
}

void Player::onEngineError(audio::ErrorKind kind, const std::string& message, uint64_t tag) {
    if (kind == audio::ErrorKind::Device) {
        // No output device opens (another app holds it exclusively, it was unplugged before Windows picked another
        // default, there is none): nothing is wrong with the item. The engine reports it once per outage, keeps trying
        // and shows Loading (Buffering here) meanwhile, so the item, its position and its song-cache file stay, and it
        // plays on by itself once a device opens. Never a skip, a re-resolve or a dropped cache file.
        ST_LOG_WARN("player", "audio device unavailable: {}", message);
        if (onError) onError(tr(L"Ses aygıtı açılamadı — aygıt kullanılabilir olunca çalma sürecek"));
        return;
    }
    bool promoted = false;
    if (prepared_ && tag == prepared_->tag) {
        // The engine reports errors only for the track it plays (a preload that fails is dropped without an event and
        // opened anew when its turn comes). So it had moved on to the prepared track at the current one's end, gapless
        // or crossfading (its onEnded comes only once it is heard), and that failed before a sound of it was heard: a
        // network drop or a refused stream URL in the last seconds. The player follows it there and handles the failure
        // as the current item's (retried from its start, the song cache, or skipped).
        if (!followPrepared()) {   // it left the queue meanwhile: what really comes next
            ST_LOG_WARN("player", "the next item failed before it was heard (it left the queue): {}", message);
            advance(false);
            return;
        }
        promoted = true;
        status_ = Status::Buffering;
        if (const Track* t = current()) {
            ST_LOG_WARN("player", "\"{}\" failed after the handoff, before it was heard", t->name);
            if (onTrackChanged) onTrackChanged(*t);
        }
        notify();
        checkQueueLow();
    }
    if (tag != currentTag_) return;
    ST_LOG_WARN("player", "engine error ({}): {}", static_cast<int>(kind), message);
    if (live_) {
        // The engine already reconnected as often as makes sense (or the format can't play): no retry loop here.
        lastError_ = message;
        status_ = Status::Error;
        if (const Track* t = current(); t && onLiveFailed) {
            const Track station = *t;
            const auto handler = onLiveFailed;
            handler(station, kind);
        }
        if (onError)
            onError(kind == audio::ErrorKind::UnsupportedFormat ? tr(L"Bu radyo yayınının biçimi desteklenmiyor")
                                                                : tr(L"Radyo yayınına bağlanılamadı"));
        notify();
        scheduleErrorAdvance();
        return;
    }
    if (currentLocal_) {
        // A local file: no YouTube stream to refresh or fall back from (and a file Media Foundation can't decode must
        // not turn off Opus for the YouTube streams of this session).
        lastError_ = message;
        status_ = Status::Error;
        if (onError)
            onError(kind == audio::ErrorKind::UnsupportedFormat
                        ? tr(L"Bu dosya biçimi çalınamıyor — sonraki şarkıya geçiliyor")
                        : tr(L"Dosya okunamadı — sonraki şarkıya geçiliyor"));
        notify();
        scheduleErrorAdvance();
        return;
    }
    const int64_t at = promoted ? 0 : outPosition();   // the engine's position is still the previous item's
    if (!currentCacheKey_.empty()) {
        // The cached file did not play (damaged since its check, a decoder gone): it goes, and the song is resolved
        // again from the network (refresh: the cache is not asked first), where it was.
        ST_LOG_WARN("player", "cached stream {} failed ({}): resolving again", currentCacheKey_, message);
        dropCacheKey_ = currentCacheKey_;   // removed by the resolve's worker before it looks anything up
        startResolve(pos_, at, status_ != Status::Paused, true);
        return;
    }
    if (direct_) {
        // A podcast episode: a dropped / expired media URL is resolved again (it may have moved) and continues where it
        // was; anything else, or a third failure, moves on.
        if (kind == audio::ErrorKind::Network && retries_ < 2) {
            const int keepRetries = retries_ + 1;
            startResolve(pos_, at, true, true);
            retries_ = keepRetries;
            return;
        }
        lastError_ = message;
        status_ = Status::Error;
        if (onError)
            onError(kind == audio::ErrorKind::UnsupportedFormat ? tr(L"Bu bölümün ses biçimi çalınamıyor — sonrakine geçiliyor")
                                                                : tr(L"Bölüm çalınamadı — sonrakine geçiliyor"));
        notify();
        scheduleErrorAdvance();
        return;
    }
    if (kind == audio::ErrorKind::UnsupportedFormat && allowWebm_ && !remote_) {
        // The engine decodes Opus / Vorbis WebM itself, so this is a stream it can't read at all (another codec in
        // WebM, a damaged file): fall back to AAC for the rest of the session.
        allowWebm_ = false;
        startResolve(pos_, at, true, true);
        return;
    }
    if (kind == audio::ErrorKind::Network && retries_ < 2) {
        ++retries_;
        const int keepRetries = retries_;
        // Most likely an expired/throttled URL: fetch a fresh manifest and continue where we were.
        startResolve(pos_, at, true, true);
        retries_ = keepRetries;
        return;
    }
    lastError_ = message;
    status_ = Status::Error;
    if (onError) onError(tr(L"Oynatma hatası — sonraki şarkıya geçiliyor"));
    notify();
    scheduleErrorAdvance();
}

void Player::onEngineTitle(const std::string& title, uint64_t tag) {
    if (tag != currentTag_ || !live_) return;
    std::wstring text = toWide(title);
    if (text == liveTitle_) return;
    liveTitle_ = std::move(text);
    if (onLiveTitle) onLiveTitle(liveTitle_);
    notify();
}

void Player::clearLiveTitle() {
    if (liveTitle_.empty()) return;
    liveTitle_.clear();
    if (onLiveTitle) onLiveTitle(liveTitle_);
}

// --- session persistence ---------------------------------------------------------------------------------------

void Player::saveSession() const {
    // Kept tiny on purpose: ids + minimal display data of up to 500 items per queue — a window of the play order around
    // the current track (endless playback grows queues past 500), with the current track's id to re-find it. The active
    // queue is the top level (as before several queues); the others are under "queues" (player/Queues.h).
    nlohmann::json j = QueueSet::stateToJson(items_, order_, pos_, context_, live_ ? 0 : positionMs(), shuffle_, repeat_);
    j["queues"] = queues_.toJson();
    // Saved at exit: core/SafeFile (flushed .tmp + rename, the previous queue kept as .old) - never truncated in place.
    if (!safefile::write(paths::appData() / L"session.json", j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)))
        ST_LOG_WARN("player", "session.json not saved");
}

void Player::restoreSession() {
    // Something may play (listen together gives a guest its own queue back this way): it stops, and nothing of the
    // old queue stays (a missing or empty session.json leaves the queue empty). At startup this changes nothing.
    const bool hadQueue = !items_.empty();
    if (resolveCts_) resolveCts_->cancel();
    dropPrepared();
    outStop();
    currentTag_ = 0;
    match_.reset();
    stream_ = {};
    currentCacheKey_.clear();
    loadStartedAt_ = 0;
    live_ = direct_ = currentLocal_ = false;
    clearLiveTitle();
    pendingSeekMs_ = -1;
    items_.clear();
    order_.clear();
    pos_ = -1;
    status_ = Status::Idle;
    context_ = {};
    queues_ = QueueSet{};
    try {
        restoreSessionFile();
    } catch (const std::exception& e) {   // a hand-edited / foreign session.json (wrong field types): start empty
        ST_LOG_WARN("player", "session.json ignored: {}", e.what());
        items_.clear();
        order_.clear();
        pos_ = -1;
        queues_ = QueueSet{};
    }
    if ((hadQueue && items_.empty()) || (items_.empty() && queues_.size() > 1)) notify();
}

void Player::restoreSessionFile() {
    using json = nlohmann::json;
    // A damaged file is set aside (.corrupt) and the previous copy (.old) loaded (core/SafeFile).
    const auto loaded = safefile::readJson(paths::appData() / L"session.json", [](const json& v) { return v.is_object(); });
    if (!loaded) return;
    const json& j = *loaded;
    // The other queues (several queues; a session of an older version has none).
    if (const auto q = j.find("queues"); q != j.end() && !queues_.fromJson(*q))
        ST_LOG_WARN("player", "session.json: the queue list is unreadable, one queue kept");
    // The active queue: items without a name are dropped, the current track found again by its id; the item order
    // comes back from the saved ranks, so an unshuffle after a restart gives the context's order.
    QueueState s = QueueSet::stateFromJson(j);
    if (s.items.empty()) return;
    items_ = std::move(s.items);
    order_ = std::move(s.order);
    pos_ = s.pos;
    context_ = std::move(s.context);
    pendingSeekMs_ = s.positionMs;
    live_ = liveStreamFor && liveStreamFor(items_[order_[pos_]]).has_value();   // a station: shown live, resumes live
    if (live_) pendingSeekMs_ = -1;
    status_ = Status::Paused;   // shown in the player bar; pressing play resolves and resumes
    notify();
}

// --- several queues (player/Queues.h) ------------------------------------------------------------------------------
// Only the active queue lives in the members above; a switch stores it in the set and installs another one. Everything
// here goes through the command filter (listen together: a guest never changes the host's queues).

QueueState Player::captureQueue() const {
    QueueState s;
    s.items = items_;
    s.order = order_;
    s.pos = pos_;
    s.context = context_;
    // A station resumes live; a queue that ran out starts its last song again.
    s.positionMs = live_ || (status_ == Status::Idle && endedAtEnd_) ? 0 : std::max<int64_t>(0, positionMs());
    s.shuffle = shuffle_;
    s.repeat = repeat_;
    return s;
}

bool Player::playingOrLoading() const {
    return status_ == Status::Playing || status_ == Status::Buffering ||
           (status_ == Status::Resolving && loadStartedAt_ != 0);   // resolving to play (not a paused load)
}

void Player::installQueue(QueueState q, bool autoplay) {
    if (resolveCts_) resolveCts_->cancel();
    dropPrepared();
    outStop();   // the engine, or the cast device (a paused / empty queue must not leave it playing the old song)
    currentTag_ = 0;
    match_.reset();
    stream_ = {};
    currentCacheKey_.clear();
    loadStartedAt_ = 0;
    live_ = direct_ = currentLocal_ = false;
    clearLiveTitle();
    pendingSeekMs_ = -1;
    retries_ = 0;
    failStreak_ = 0;
    endedAtEnd_ = false;
    preloadFailed_.clear();
    const bool any = q.normalize();
    items_ = std::move(q.items);
    order_ = std::move(q.order);
    pos_ = q.pos;
    context_ = std::move(q.context);
    shuffle_ = q.shuffle;
    repeat_ = q.repeat;
    auto& s = Settings::get();   // the player bar and the next start show the active queue's modes
    s.shuffle = shuffle_;
    s.repeat = repeat_;
    s.markDirty();
    ++queueGen_;
    if (!any) {   // an empty queue: nothing plays
        status_ = Status::Idle;
        notify();
        return;
    }
    status_ = Status::Paused;
    if (autoplay) {   // its song from its position (a track change: history, scrobbling and the views follow)
        loadCurrent(q.positionMs, true);
        return;
    }
    // Paused: shown like a restored session (nothing loads, nothing counts as played); play resolves and resumes there.
    live_ = liveStreamFor && liveStreamFor(items_[order_[pos_]]).has_value();
    pendingSeekMs_ = live_ ? -1 : q.positionMs;
    notify();
}

bool Player::switchQueue(int index) {
    if (index < 0 || index >= queues_.size() || index == queues_.active()) return false;
    if (CommandArgs a{nullptr, index}; filtered(Command::SwitchQueue, a)) return false;
    const bool autoplay = playingOrLoading();
    auto next = queues_.activate(index, captureQueue());
    if (!next) return false;
    ST_LOG_INFO("player", "switched to queue \"{}\" ({} songs, {})", toUtf8(queues_.displayName(index)), next->items.size(),
                autoplay ? "playing" : "paused");
    installQueue(std::move(*next), autoplay);
    saveSession();
    return true;
}

int Player::newQueue(std::wstring name) {
    if (queues_.full()) return -1;
    if (CommandArgs a{nullptr, queues_.size()}; filtered(Command::SwitchQueue, a)) return -1;
    const int index = queues_.add(std::move(name));
    if (index < 0) return -1;
    if (auto empty = queues_.activate(index, captureQueue())) installQueue(std::move(*empty), false);
    saveSession();
    return index;
}

int Player::moveUpcomingToNewQueue(std::wstring name) {
    if (queues_.full() || pos_ < 0 || pos_ + 1 >= static_cast<int>(order_.size())) return -1;
    if (filtered(Command::EditQueues)) return -1;
    // The new queue: the upcoming slots in their play order, as items in their item order (an unshuffle there gives the
    // context's order of what was moved).
    QueueState moved;
    std::vector<int> slots(order_.begin() + pos_ + 1, order_.end());
    std::vector<int> byItem = slots;
    std::sort(byItem.begin(), byItem.end());
    std::vector<int> newIndex(items_.size(), -1);
    for (int item : byItem) {
        newIndex[static_cast<size_t>(item)] = static_cast<int>(moved.items.size());
        moved.items.push_back(items_[static_cast<size_t>(item)]);
    }
    for (int item : slots) moved.order.push_back(newIndex[static_cast<size_t>(item)]);
    moved.pos = 0;
    moved.context = context_;
    moved.shuffle = shuffle_;
    moved.repeat = repeat_;
    const int index = queues_.add(std::move(name), std::move(moved));
    if (index < 0) return -1;
    // This queue ends with the playing song (clearQueue's cut, without its filter: this is one command).
    std::vector<char> keep(items_.size(), 0);
    for (int i = 0; i <= pos_; ++i) keep[static_cast<size_t>(order_[static_cast<size_t>(i)])] = 1;
    std::vector<int> remap(items_.size(), -1);
    std::vector<Track> kept;
    for (size_t i = 0; i < items_.size(); ++i)
        if (keep[i]) {
            remap[i] = static_cast<int>(kept.size());
            kept.push_back(std::move(items_[i]));
        }
    order_.resize(static_cast<size_t>(pos_ + 1));
    for (int& item : order_) item = remap[static_cast<size_t>(item)];
    items_ = std::move(kept);
    dropPrepared();
    notify();
    checkQueueLow();   // endless playback may go on from the playing song
    saveSession();
    return index;
}

bool Player::renameQueue(int index, std::wstring name) {
    if (index < 0 || index >= queues_.size()) return false;
    if (CommandArgs a{nullptr, index}; filtered(Command::EditQueues, a)) return false;
    if (!queues_.rename(index, std::move(name))) return false;
    notify();
    saveSession();
    return true;
}

bool Player::deleteQueue(int index) {
    if (index < 0 || index >= queues_.size() || queues_.size() <= 1) return false;
    if (index == queues_.active()) {
        const int neighbour = index > 0 ? index - 1 : index + 1;
        if (CommandArgs a{nullptr, neighbour}; filtered(Command::SwitchQueue, a)) return false;
        const bool autoplay = playingOrLoading();
        auto next = queues_.activate(neighbour, QueueState{});   // the queue being deleted keeps nothing
        if (!next) return false;
        installQueue(std::move(*next), autoplay);
    } else if (CommandArgs a{nullptr, index}; filtered(Command::EditQueues, a)) {
        return false;
    }
    const bool removed = queues_.remove(index);
    notify();
    saveSession();
    return removed;
}

int Player::queueSize(int index) const {
    if (index < 0 || index >= queues_.size()) return 0;
    return index == queues_.active() ? static_cast<int>(order_.size()) : static_cast<int>(queues_.at(index).state.order.size());
}

// --- song preview ----------------------------------------------------------------------------------------------

uint64_t Player::startPreview(const Track& track, int64_t startMs, bool keepMainRunning) {
    stopPreview();
    if (track.name.empty() || !track.playable || remote_) return 0;   // nothing over a cast device
    if (liveStreamFor && liveStreamFor(track)) return 0;          // a station has nothing to sample
    if (directStreamFor && directStreamFor(track)) return 0;      // nor is a podcast episode a song
    const uint64_t id = ++previewId_;
    const uint64_t tag = ++tagCounter_;
    previewTag_ = tag;
    previewKeepMain_ = keepMainRunning;
    setPreviewState(PreviewState::Resolving);
    // A download / local file plays from disk (offline too).
    if (const std::wstring path = localFileFor ? localFileFor(track.id) : std::wstring{}; !path.empty()) {
        openPreview(localSource(path, tag, track.durationMs), startMs, track, nullptr, track.durationMs);
        return id;
    }
    previewCts_ = std::make_shared<YoutubeExplode::CancellationTokenSource>();
    auto token = previewCts_->token();
    const bool webm = allowWebm_ && Settings::get().quality != AudioQuality::Normal;
    const bool low = Settings::get().quality == AudioQuality::Normal;
    auto* matcher = &matcher_;
    // A sample reads the song cache like any play, but never adds to it.
    async(
        Priority::High, life_.ref(),
        [matcher, cache = cache_, track, webm, low, token, canWebm = allowWebm_] {
            return resolveSong(*matcher, cache, track, webm, low, false, canWebm, token);
        },
        [this, tag, startMs, track](Result<Resolution> r) {
            if (tag != previewTag_ || previewState_ != PreviewState::Resolving) return;   // stopped / replaced
            previewCts_.reset();
            if (!r) {
                const std::string err = r.errorMessage();
                if (err.find("canceled") != std::string::npos) return;
                ST_LOG_WARN("player", "preview: no stream for \"{}\": {}", track.name, err);
                previewTag_ = 0;
                setPreviewState(PreviewState::Failed);
                return;
            }
            const youtube::Match& m = r->r.match;
            const int64_t duration = m.durationSec > 0 ? m.durationSec * 1000LL : track.durationMs;
            openPreview(sourceFor(*r, tag, track.durationMs, false), startMs, track, &m, duration);
        });
    return id;
}

void Player::openPreview(audio::StreamSource s, int64_t startMs, const Track& track, const youtube::Match* match,
                         int64_t durationMs) {
    if (startMs < 0) {
        if (previewStartFor) startMs = previewStartFor(track, match, durationMs);
        else startMs = durationMs > 30'000 ? durationMs * 35 / 100 : 0;
    }
    s.speed = 1;          // a sample plays as it is, whatever the queue's speed
    s.crossfadeMs = 0;
    ST_LOG_INFO("player", "preview \"{}\" from {} ms{}", track.name, startMs, previewKeepMain_ ? " (current item keeps running)" : "");
    engine_->openPreview(s, std::max<int64_t>(0, startMs), !previewKeepMain_);
}

void Player::stopPreview() {
    if (previewState_ == PreviewState::Idle) return;
    if (previewCts_) {
        previewCts_->cancel();
        previewCts_.reset();
    }
    previewTag_ = 0;   // its late results and engine events are ignored
    engine_->stopPreview();
    setPreviewState(PreviewState::Idle);
}

void Player::setPreviewState(PreviewState s) {
    if (s == previewState_) return;
    previewState_ = s;
    if (onPreview) {
        const auto handler = onPreview;   // may start another preview
        handler(previewId_, s);
    }
}

void Player::onEnginePreview(audio::State s, uint64_t tag) {
    if (tag == 0 || tag != previewTag_) return;
    switch (s) {
    case audio::State::Playing: setPreviewState(PreviewState::Playing); break;
    case audio::State::Error:
        previewTag_ = 0;
        setPreviewState(PreviewState::Failed);
        break;
    case audio::State::Ended:   // it played to its end: the current item is back
        previewTag_ = 0;
        setPreviewState(PreviewState::Idle);
        break;
    default: break;
    }
}

} // namespace st::player
