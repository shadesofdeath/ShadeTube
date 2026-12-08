// YouTube Music radio, endless playback and the kara liste's player wiring (see Radio.h).
#include "app/Radio.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/Snooze.h"
#include "app/ContentFilter.h"
#include "app/Source.h"
#include "app/Stations.h"
#include "app/Taste.h"
#include "catalog/TrackKind.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Window.h"
#include "ytmusic/YtMusic.h"

#include <unordered_set>

namespace st::app {

using catalog::Track;

namespace {

constexpr int kRadioTracks = 100;           // songs asked from YouTube Music's radio
constexpr size_t kEndlessSeedsPerQueue = 8; // radio fetches per queue before endless playback gives up
constexpr size_t kEndlessKeep = 50;         // songs of an endless radio appended once the taste model knows the user

struct RadioFetch {
    std::string uri;                // "ytmradio:<seed>" ("" = YouTube Music has no radio for the seed)
    std::vector<Track> tracks;
    bool failed = false;
    bool cancelled = false;         // the guard expired before the request (a newer request / app exit)
    std::string error;
};

// Worker thread: YouTube Music's radio of `seed` ("yt:<video>" or "ytm:*": its automix queue). `guard` is checked
// before the request, so a superseded fetch or one outliving the app stops there.
RadioFetch fetchRadio(const std::string& seed, const Lifetime::Ref& guard) {
    RadioFetch f;
    if (guard.expired()) {
        f.cancelled = true;
        return f;
    }
    try {
        f.tracks = ytm::radio(seed, kRadioTracks);
        if (!f.tracks.empty()) f.uri = "ytmradio:" + seed;
    } catch (const std::exception& e) {
        f.failed = true;
        f.error = e.what();
    }
    return f;
}

// What the player may use from a radio: playable, not blocked, not in `seen` (track ids; updated).
std::vector<Track> usableTracks(std::vector<Track> tracks, std::unordered_set<std::string>& seen) {
    std::vector<Track> out;
    for (auto& t : tracks) {
        if (!t.playable || t.name.empty() || (filters::keepOutOfPicks(t) || snooze::isSnoozed(t))) continue;
        if (!t.id.empty() && !seen.insert(t.id).second) continue;
        out.push_back(std::move(t));
    }
    return out;
}

Lifetime g_radioLife;   // startRadio: a newer request supersedes the one in flight

// One "Şarkı radyosu" / "Radyo başlat" request, checked again when its result arrives.
struct RadioRequest {
    std::string seed;
    std::wstring name;
    uint64_t generation = 0;   // Player::queueGeneration() when asked: another queue started meanwhile wins
    bool seedPlaying = false;  // the seed is the song that was playing: the radio follows it instead of restarting
};

void onRadio(const RadioRequest& req, Result<RadioFetch> r) {
    auto* p = ctx().player;
    if (!p || !r || r->cancelled) return;
    if (p->queueGeneration() != req.generation || !radioAvailable()) {
        ST_LOG_INFO("radio", "{}: result dropped (another queue started / the open catalog changed)", req.seed);
        return;
    }
    if (r->failed) {
        ST_LOG_WARN("radio", "{} failed: {}", req.seed, r->error);
        toast(tr(L"Radyo yüklenemedi. Bağlantını kontrol edip tekrar dene."), true);
        return;
    }
    if (r->uri.empty()) {
        toast(tr(L"YouTube Music bunun için radyo sunmuyor"), true);
        return;
    }
    std::unordered_set<std::string> seen;
    auto tracks = usableTracks(std::move(r->tracks), seen);
    if (tracks.empty()) {
        toast(tr(L"Radyoda çalınabilecek şarkı yok"), true);
        return;
    }
    // Öğrenen öneriler: the radio's songs in the model's order (the radio's own order is one of its features).
    tracks = taste::rerank(std::move(tracks), taste::Source::Radio);
    ST_LOG_INFO("radio", "{} -> {} ({} tracks)", req.seed, r->uri, tracks.size());
    // YouTube Music's radio is a queue of its own (context "ytmradio:<seed>"), not a page that can be opened.
    const player::PlayContext context{r->uri, i18n::format(tr(L"{} radyosu"), {req.name})};
    // The radio of the song that was playing: whatever plays now (that song, or the one after it if it ended
    // meanwhile) keeps playing and the radio becomes what comes next.
    if (req.seedPlaying && p->current() && p->status() != player::Status::Idle && p->status() != player::Status::Error) {
        std::erase_if(tracks, [&](const Track& t) { return t.id == req.seed; });
        p->replaceUpcoming(std::move(tracks), context);
        toast(i18n::format(tr(L"Radyo hazır: sıradaki şarkılar {} radyosundan"), {req.name}));
        return;
    }
    p->playContext(std::move(tracks), 0, context);
}

// Endless playback, per queue (Player::queueGeneration).
struct Endless {
    Lifetime life;                         // renewed with the queue: a fetch for an old queue is dropped
    uint64_t generation = 0;
    bool inFlight = false;
    std::unordered_set<std::string> tried; // seeds already fetched for this queue
};
Endless& endless() {
    static Endless e;
    return e;
}

} // namespace

std::string radioSeed(const std::string& id) {
    if (ytm::isTrackId(id)) return id;   // any YouTube video: YouTube Music's song radio
    if (!ytm::rawAlbum(id).empty() || !ytm::rawArtist(id).empty() || !ytm::rawPlaylist(id).empty()) return id;
    return {};
}

bool radioAvailable() { return source::ytmMode(); }

void startRadio(const std::string& seedUri, const std::wstring& seedName) {
    const std::string seed = radioSeed(seedUri);
    auto* p = ctx().player;
    if (seed.empty() || !radioAvailable() || !p) {
        toast(tr(L"Bunun için radyo yok"), true);
        return;
    }
    RadioRequest req;
    req.seed = seed;
    req.name = seedName.empty() ? std::wstring(L"YouTube Music") : seedName;
    req.generation = p->queueGeneration();
    const Track* cur = p->current();
    req.seedPlaying = cur && cur->id == seed && p->status() != player::Status::Idle && p->status() != player::Status::Error;
    toast(tr(L"Radyo hazırlanıyor…"));
    ST_LOG_INFO("radio", "start: {}", seed);
    g_radioLife.renew();
    async(Priority::High, g_radioLife.ref(), [seed, guard = g_radioLife.ref()] { return fetchRadio(seed, guard); },
          [req = std::move(req)](Result<RadioFetch> r) { onRadio(req, std::move(r)); });
}

void endlessCheck(bool fromPlayer) {
    auto* p = ctx().player;
    // A built station (app/Stations) is endless by itself, whatever the setting and the open catalog.
    if (p && stations::isStationContext(p->context().uri)) {
        stations::queueLow(fromPlayer);
        return;
    }
    if (!p || !Settings::get().endlessPlayback || !radioAvailable()) return;
    if (p->repeat() != RepeatMode::Off || !p->current()) return;
    if (p->isLive()) return;   // internet radio: songs are never appended to a list of stations
    if (catalog::isPodcastId(p->current()->id)) return;   // nor after a podcast episode
    // A queue that already ended only resumes through the player itself (its queue-low hook), never because a
    // setting or the kara liste changed later.
    if (!fromPlayer && p->status() == player::Status::Idle) return;
    auto& e = endless();
    if (p->queueGeneration() != e.generation) {
        e.life.renew();
        e.generation = p->queueGeneration();
        e.inFlight = false;
        e.tried.clear();
    }
    if (e.inFlight || p->remainingPlayable(2) > 1 || e.tried.size() >= kEndlessSeedsPerQueue) return;
    // Seed: the current track, else the most recent YouTube Music track of the queue. Blocked tracks never seed.
    std::string seed;
    auto consider = [&](const Track& t) {
        const std::string s = ytm::isTrackId(t.id) ? t.id : std::string{};
        if (s.empty() || e.tried.contains(s) || (filters::keepOutOfPicks(t) || snooze::isSnoozed(t))) return false;
        seed = s;
        return true;
    };
    if (!consider(*p->current())) {
        const auto& items = p->items();
        const auto& order = p->order();
        for (int i = static_cast<int>(order.size()) - 1; i >= 0; --i)
            if (consider(items[order[i]])) break;
    }
    if (seed.empty()) return;   // not a YouTube Music queue, or every seed was tried
    e.tried.insert(seed);
    e.inFlight = true;
    const uint64_t gen = e.generation;
    ST_LOG_INFO("radio", "endless: queue low, fetching the radio of {}", seed);
    async(Priority::Low, e.life.ref(),
          [seed, guard = e.life.ref()] { return fetchRadio(seed, guard); },
          [seed, gen, fromPlayer](Result<RadioFetch> r) {
              auto& en = endless();
              en.inFlight = false;
              auto* pl = ctx().player;
              if (!pl || !r || r->cancelled || pl->queueGeneration() != gen) return;
              if (r->failed) {   // no retry here: the next track start may try another seed
                  ST_LOG_WARN("radio", "endless: {} failed: {}", seed, r->error);
                  return;
              }
              std::unordered_set<std::string> seen;
              for (const auto& t : pl->items())
                  if (!t.id.empty()) seen.insert(t.id);
              auto tracks = usableTracks(std::move(r->tracks), seen);
              if (tracks.empty()) {
                  ST_LOG_INFO("radio", "endless: nothing new from {}", seed);
                  endlessCheck(fromPlayer);   // another seed, bounded by `tried`
                  return;
              }
              // The setting, repeat or the open catalog may have changed while the radio loaded.
              if (!Settings::get().endlessPlayback || pl->repeat() != RepeatMode::Off || !radioAvailable()) {
                  ST_LOG_INFO("radio", "endless: dropped the radio of {} (setting / repeat / catalog changed)", seed);
                  en.tried.erase(seed);   // turning it back on may fetch it again
                  return;
              }
              // Öğrenen öneriler: the best fits of the radio, in the model's order; the rest stays out (another seed
              // follows when these run low).
              if (taste::enabled() && taste::ready()) tracks = taste::rerank(std::move(tracks), taste::Source::Radio, {.keep = kEndlessKeep});
              else tracks = taste::rerank(std::move(tracks), taste::Source::Radio);
              const int n = pl->extend(tracks);
              ST_LOG_INFO("radio", "endless: appended {} tracks (radio of {})", n, seed);
              if (n > 0) toast(i18n::plural(L"Sonsuz çalma: {} benzer şarkı sıraya eklendi", n));
          });
}

void initPlaybackFeatures() {
    // The kara liste, in the app data folder (app/Accounts).
    blacklist::setStoreFile(accounts::file(L"blacklist.json"));
    // "30 gün ertele" (app/Snooze): skipped by the same rules until the time is up.
    snooze::setStoreFile(accounts::file(L"snoozed.json"));
    ctx().housekeepingHooks.push_back([] { snooze::prune(); });   // an ended snooze: the lists drop its badge
    if (auto* p = ctx().player) {
        p->shouldSkip = [](const Track& t) { return filters::skipsInPlayback(t) || snooze::isSnoozed(t); };   // kara liste, skipped explicit, snoozed
        p->onQueueLow = [] { endlessCheck(true); };
    }
    // A block / unblock: the player re-picks its prepared next track, lists repaint their badges, and blocking the
    // rest of the queue may leave it low.
    blacklist::onChanged([] {
        if (auto* p = ctx().player) p->skipRulesChanged();
        if (auto* w = ctx().window) w->invalidate();
        endlessCheck();
    });
    snooze::onChanged([] {
        if (auto* p = ctx().player) p->skipRulesChanged();
        if (auto* w = ctx().window) w->invalidate();
        endlessCheck();
    });
    // App exit (App::persist runs before the player is destroyed): radio / endless work that is still queued is skipped
    // and a fetch that has not sent its request yet stops.
    ctx().persistHooks.push_back([] {
        g_radioLife.renew();
        endless().life.renew();
        endless().inFlight = false;
    });
}

} // namespace st::app
