// The YouTube Music sync of likes and playlists (app/YtmSync, issue #21): the engine's wiring and its rows in Ayarlar ›
// Bağlantılar › YouTube Music, under the listening history's.
//
// Wiring: the session is YouTube Music history's (app/YtmHistory: its cookies and account, its refusals); nothing goes
// out in a private session; a pass lists Beğenilen Şarkılar (Spotify's while logged in, else the local ones) and the
// picked playlists, and finds each song's YouTube video through the matcher (youtube/MatchService::findMatch: the kept
// match, the song's own video, else a search). Library changes start a pass 30 s later, a corrected match
// ("Yanlış eşleşme?") 3 s later. The preview opens when the user started the pass, else a toast offers it.
#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/InternetRadio.h"
#include "app/PrivateSession.h"
#include "app/SettingsWidgets.h"
#include "app/Source.h"
#include "app/YtmHistory.h"
#include "app/YtmSync.h"
#include "catalog/TrackKind.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/Env.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "spotify/Session.h"
#include "spotify/SpotifyApi.h"
#include "ui/Popups.h"
#include "ui/Window.h"
#include "youtube/MatchService.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace st::app {

using ui::Button;
using ui::ButtonKind;

namespace {

constexpr const char* kTag = "ytmsync";
using CT = YoutubeExplode::CancellationToken;
using CTS = YoutubeExplode::CancellationTokenSource;

constexpr int kMatchChangedMs = 3000;           // a corrected match: soon, a few corrections in a row together
constexpr int kStartDelayMs = 60'000;           // the first pass after the start (the start's own work first)
constexpr int64_t kNoMatchTtl = 24 * 3600;      // a song without a match is searched again after this (this run)
constexpr int kMaxLookupFailures = 5;           // searches failing in a row: the rest of the pass waits

struct State {
    std::unique_ptr<YtmSync> sync;
    Lifetime life;
    std::shared_ptr<CTS> cts = std::make_shared<CTS>();   // the listing / matching on its way (exit, account switch)
    uint64_t fingerprint = 0;                             // the synced collections when last looked at
    std::unordered_map<std::string, int64_t> noMatch;     // track id -> when the matcher found nothing
    bool spotifyIn = false;                               // logged in to Spotify when the session last notified
    int toastedSongs = -1;                                // the confirmation toast: not again for the same plan
    int64_t toastedAt = 0;
};

State& g() {
    static State s;
    return s;
}

YtmSync* engine() { return g().sync.get(); }

// Dev (screenshots): SHADETUBE_YTMSYNC_DEMO=1 starts the first pass 2 s after the start and opens the preview of a pass
// that did not come from the user at once (instead of the toast's "Gözden geçir").
bool demo() {
    static const bool on = !envVar("SHADETUBE_YTMSYNC_DEMO").empty();
    return on;
}

// ---- the library, listed and matched --------------------------------------------------------------------------------

// A collection to sync, taken on the UI thread.
struct Source {
    std::string key;          // "local", "spotify:user:<name>" (Beğenilen Şarkılar) or the playlist's id
    std::string name;
    bool liked = false;
    bool listed = true;       // false: not listable now (logged out, another Spotify account's, a deleted list)
    std::string spotifyUri;   // listed on the worker; "" = `tracks` already holds it
    std::vector<catalog::Track> tracks;
};

struct Collected {
    ytms::Desired desired;
    std::vector<std::string> noMatch;   // tracks searched without a match
};

void pauseFor(std::chrono::milliseconds ms, const CT& ct) {
    for (auto left = ms; left.count() > 0 && !ct.isCancellationRequested(); left -= std::chrono::milliseconds(50))
        std::this_thread::sleep_for(std::min(left, std::chrono::milliseconds(50)));
    ct.throwIfCancellationRequested();
}

// Worker: every page of a Spotify playlist / Liked Songs (a short pause between pages). `complete`: all its rows came.
std::vector<catalog::Track> listSpotify(spotify::Api* api, const std::string& uri, const CT& ct, bool& complete) {
    std::vector<catalog::Track> out;
    complete = false;
    int offset = 0;
    for (int page = 0; page < 200; ++page) {   // at most 20 000 rows
        ct.throwIfCancellationRequested();
        auto p = api->playlistTracks(uri, offset, 100, ct);
        const int next = p.nextOffset >= 0 ? p.nextOffset : offset + static_cast<int>(p.items.size());
        for (auto& t : p.items) out.push_back(std::move(t));
        if (next >= p.total) {
            complete = true;
            break;
        }
        if (next <= offset) break;
        offset = next;
        pauseFor(std::chrono::milliseconds(300), ct);
    }
    return out;
}

bool ownVideo(const catalog::Track& t) {
    return !t.videoId.empty() || (t.id.size() == 14 && t.id.rfind("yt:", 0) == 0);
}

// No YouTube video to look for: a file of the user's, a podcast episode, a radio station.
bool notASong(const catalog::Track& t) {
    return t.id.empty() || t.id.rfind("local:", 0) == 0 || catalog::isPodcastId(t.id) || radio::isStationId(t.id);
}

// Worker: the collections listed, each song matched once.
Collected collectWork(std::vector<Source> sources, spotify::Api* api, youtube::MatchService* matcher,
                      const std::unordered_set<std::string>& skip, const CT& ct,
                      const std::function<void(int, int)>& progress) {
    Collected out;
    std::unordered_map<std::string, bool> incomplete;   // a Spotify listing that stopped short
    bool listedOne = false;
    for (auto& s : sources) {
        if (s.spotifyUri.empty() || !s.listed) continue;
        if (!api) {
            s.listed = false;
            continue;
        }
        try {
            if (listedOne) pauseFor(std::chrono::milliseconds(1000), ct);
            listedOne = true;
            bool complete = false;
            s.tracks = listSpotify(api, s.spotifyUri, ct, complete);
            if (!complete) incomplete[s.key] = true;
        } catch (...) {
            if (ct.isCancellationRequested()) throw;
            s.listed = false;   // nothing about it this pass: no removals from a list that could not be read
            ST_LOG_WARN(kTag, "a Spotify collection could not be listed");
        }
    }

    enum class Got { Video, None, Unsettled };
    std::unordered_map<std::string, std::pair<Got, std::string>> found;   // track id -> (outcome, video)
    std::vector<const catalog::Track*> order;
    for (const auto& s : sources)
        if (s.listed)
            for (const auto& t : s.tracks)
                if (!t.id.empty() && found.emplace(t.id, std::make_pair(Got::Unsettled, std::string{})).second) order.push_back(&t);
    const int total = static_cast<int>(order.size());
    int failures = 0, done = 0;
    bool givenUp = false;
    progress(0, total);
    for (const catalog::Track* t : order) {
        auto& [got, video] = found[t->id];
        bool searched = false;
        if (notASong(*t)) {
            got = Got::None;
        } else {
            const bool search = !matcher->cachedMatch(t->id) && !ownVideo(*t);
            if (search && skip.contains(t->id)) {
                got = Got::None;
            } else if (search && givenUp) {
                got = Got::Unsettled;
            } else {
                try {
                    const auto m = matcher->findMatch(*t, ct);
                    got = m && !m->videoId.empty() ? Got::Video : Got::None;
                    if (m) video = m->videoId;
                    if (search) {
                        searched = true;
                        failures = 0;
                        if (!m) out.noMatch.push_back(t->id);
                        pauseFor(std::chrono::milliseconds(250), ct);   // gently: one search at a time
                    }
                } catch (...) {
                    if (ct.isCancellationRequested()) throw;
                    got = Got::Unsettled;
                    if (++failures >= kMaxLookupFailures && !givenUp) {
                        givenUp = true;
                        ST_LOG_WARN(kTag, "{} searches failed in a row: the remaining songs wait for the next pass", failures);
                    }
                }
            }
        }
        ++done;
        if (searched || done % 25 == 0 || done == total) progress(done, total);
    }

    auto& d = out.desired;
    for (auto& s : sources) {
        ytms::Wanted w;
        w.key = s.key;
        w.name = s.name;
        w.listed = s.listed;
        w.complete = s.listed && !incomplete.contains(s.key);
        std::unordered_set<std::string> seen;
        for (const auto& t : s.tracks) {
            const auto it = found.find(t.id);
            if (it == found.end()) continue;
            if (it->second.first == Got::Unsettled) w.complete = false;   // no removals while a song is not looked up
            else if (it->second.first == Got::Video && seen.insert(it->second.second).second) w.videos.push_back(it->second.second);
        }
        // Liked songs come newest first; liked oldest first, YouTube Music shows them in the same order.
        if (s.liked) {
            std::reverse(w.videos.begin(), w.videos.end());
            d.liked = std::move(w);
        } else {
            d.lists.push_back(std::move(w));
        }
    }
    for (const auto& [id, r] : found) {
        if (r.first == Got::None) ++d.unmatched;
        else if (r.first == Got::Unsettled) ++d.unsettled;
    }
    return out;
}

const catalog::Playlist* spotifyPlaylist(const std::string& id) {
    auto* sess = ctx().session;
    if (!sess || !source::loggedIn()) return nullptr;
    for (const auto& p : sess->library().playlists)
        if (p.id == id) return &p;
    return nullptr;
}

// UI thread: what the engine asks for at the start of a pass.
void collect(YtmSync::CollectDone done, YtmSync::Progress progress) {
    auto& st = g();
    auto* sess = ctx().session;
    auto* matcher = ctx().matcher;
    // Which liked songs are the user's is known once Spotify answered (the session subscription starts a pass then).
    if (!st.sync || !matcher || (sess && sess->state() == spotify::SessionState::Connecting)) return done(std::nullopt);
    const bool spotifyIn = source::loggedIn();
    const std::string user = accounts::currentUser();
    auto& lib = ctx().library;
    std::vector<Source> sources;
    if (st.sync->likedOn()) {
        Source s;
        s.liked = true;
        if (spotifyIn) {
            s.key = user;
            s.spotifyUri = spotify::Api::kLikedSongsUri;
        } else {
            s.key = ytms::kLocalLiked;
            s.tracks = lib.liked();
        }
        sources.push_back(std::move(s));
    }
    for (const auto& [key, name] : st.sync->lists()) {
        Source s;
        s.key = key;
        s.name = name;
        if (source::isSpotifyId(key)) {
            const catalog::Playlist* p = spotifyPlaylist(key);
            s.listed = p != nullptr;
            if (p) {
                s.name = p->name;
                s.spotifyUri = key;
            }
        } else if (const auto* p = lib.playlist(key); p && lib.playlistTracks(key)) {
            s.name = p->name;
            s.tracks = *lib.playlistTracks(key);
        } else {
            s.listed = false;
        }
        sources.push_back(std::move(s));
    }
    std::unordered_set<std::string> skip;
    const int64_t now = nowUnix();
    std::erase_if(st.noMatch, [&](const auto& e) { return now - e.second > kNoMatchTtl; });
    for (const auto& [id, at] : st.noMatch) skip.insert(id);
    spotify::Api* api = spotifyIn ? source::activeApi() : nullptr;
    const CT ct = st.cts->token();
    auto report = [progress](int d, int t) { Dispatcher::post([progress, d, t] { progress(d, t); }); };
    // `api` and `matcher` belong to App: the exit cancels `ct` (persist hook) and App waits for the pool.
    async(
        Priority::Low, st.life.ref(),
        [sources = std::move(sources), api, matcher, skip = std::move(skip), ct, report]() mutable {
            return collectWork(std::move(sources), api, matcher, skip, ct, report);
        },
        [done, user](Result<Collected> r) {
            if (!r) {
                ST_LOG_WARN(kTag, "listing the library failed: {}", r.errorMessage());
                return done(std::nullopt);
            }
            if (accounts::currentUser() != user) return done(std::nullopt);   // another Spotify account meanwhile
            const int64_t t = nowUnix();
            for (const auto& id : r->noMatch) g().noMatch[id] = t;
            done(std::move(r->desired));
        });
}

// What the synced collections hold now (cheap; the library notifies on every song start too).
uint64_t fingerprint() {
    auto* e = engine();
    if (!e) return 0;
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    const std::hash<std::string> hs;
    mix(source::loggedIn());
    mix(hs(accounts::currentUser()));
    auto& lib = ctx().library;
    if (e->likedOn()) {
        if (source::loggedIn() && ctx().session) {
            uint64_t x = 0;
            for (const auto& id : ctx().session->library().likedIds) x ^= hs(id);
            mix(x);
            mix(ctx().session->library().likedIds.size());
        } else {
            for (const auto& t : lib.liked()) mix(hs(t.id));
        }
    }
    for (const auto& [key, name] : e->lists()) {
        mix(hs(key));
        if (const auto* p = spotifyPlaylist(key)) {
            mix(static_cast<uint64_t>(p->totalTracks));
        } else if (const auto* tracks = lib.playlistTracks(key)) {
            for (const auto& t : *tracks) mix(hs(t.id));
        }
    }
    return h;
}

void libraryChanged() {
    auto* e = engine();
    if (!e || !e->active()) return;
    const uint64_t fp = fingerprint();
    if (fp == g().fingerprint) return;
    g().fingerprint = fp;
    e->syncSoon(YtmSync::kDebounceMs);
}

// ---- texts, the preview, the toasts ---------------------------------------------------------------------------------

std::wstring accountText() {
    auto* h = ctx().ytmHistory;
    if (!h || !h->connected()) return {};
    std::wstring who = toWide(h->accountName());
    if (!h->accountHandle().empty()) who += L" (" + toWide(h->accountHandle()) + L")";
    return who;
}

std::wstring stopReason(ytms::Stop why, const std::string& detail) {
    std::wstring s;
    switch (why) {
    case ytms::Stop::None:
    case ytms::Stop::User: s = tr(L"Sen durdurdun."); break;
    case ytms::Stop::SignedOut:
        s = tr(L"Google oturumu artık kabul etmiyor. Yeniden giriş yapınca kaldığı yerden sürer.");
        break;
    case ytms::Stop::Forbidden: s = tr(L"YouTube Music bu değişikliğe izin vermedi."); break;
    case ytms::Stop::RateLimited:
        s = tr(L"YouTube Music şimdilik daha fazla değişiklik kabul etmiyor. ShadeTube'un bir sonraki açılışında ya da "
               L"Sürdür ile kaldığı yerden sürer.");
        break;
    case ytms::Stop::Network: s = tr(L"YouTube Music'e ulaşılamadı."); break;
    case ytms::Stop::Unexpected: s = tr(L"YouTube Music beklenmeyen bir yanıt verdi."); break;
    }
    if (!detail.empty() && why != ytms::Stop::User) s += L" (" + toWide(detail) + L")";
    return s;
}

std::wstring previewText(const ytms::Plan& p) {
    std::wstring t;
    if (const std::wstring who = accountText(); !who.empty())
        t = i18n::format(tr(L"YouTube Music hesabında ({}):"), {who}) + L"\n";
    auto line = [&t](int n, const std::wstring& text) {
        if (n > 0) t += L"•  " + text + L"\n";
    };
    line(p.likes, i18n::plural(L"{} şarkı beğenilecek", p.likes));
    line(p.creates, i18n::plural(L"{} liste oluşturulacak", p.creates));
    line(p.adds, i18n::plural(L"{} şarkı listelere eklenecek", p.adds));
    line(p.unlikes, i18n::plural(L"{} beğeni geri alınacak", p.unlikes));
    line(p.removes, i18n::plural(L"{} şarkı listelerden çıkarılacak", p.removes));
    line(p.alreadyLiked, i18n::plural(L"{} şarkı zaten beğenilmiş: olduğu gibi kalır", p.alreadyLiked));
    line(p.unmatched, i18n::plural(L"{} şarkının eşleşmesi yok: atlanır", p.unmatched));
    line(p.unsettled, i18n::plural(L"{} şarkı şimdilik aranamadı: sonra denenir", p.unsettled));
    t += L"\n";
    t += tr(L"Geri alınan ve çıkarılan yalnızca ShadeTube'un daha önce eklediğidir; YouTube Music'te kendin yaptıklarına "
            L"dokunulmaz. Değişiklikler saniyede bir gönderilir; Ayarlar'dan istediğin an durdurabilirsin.");
    return t;
}

void openPreview() {
    auto* e = engine();
    auto* w = ctx().window;
    if (!e || !w || e->phase() != YtmSync::Phase::Confirm || !e->pending()) return;
    const int songs = e->pending()->songs();
    const size_t ops = e->pending()->ops.size();
    auto* d = ui::Dialog::open(w, tr(L"YouTube Music senkronu"), previewText(*e->pending()), 520);
    d->addButton(tr(L"Vazgeç"), ButtonKind::Ghost, [] {
        if (auto* e2 = engine()) e2->decline();
    });
    d->addButton(tr(L"Senkronize et"), ButtonKind::Primary, [songs, ops] {
        auto* e2 = engine();
        if (!e2 || !e2->pending()) return;
        // A new pass changed the plan while the preview was open: show the new one.
        if (e2->pending()->songs() != songs || e2->pending()->ops.size() != ops) return Dispatcher::post([] { openPreview(); });
        e2->confirm();
    });
}

void confirmNeeded(bool userAsked) {
    auto* e = engine();
    if (!e || !e->pending()) return;
    if (userAsked || demo()) return openPreview();
    auto& st = g();
    const int songs = e->pending()->songs();
    const int64_t now = nowUnix();
    if (songs == st.toastedSongs && now - st.toastedAt < 6 * 3600) return;   // said already
    st.toastedSongs = songs;
    st.toastedAt = now;
    if (auto* w = ctx().window)
        ui::Toasts::show(w, i18n::plural(L"YouTube Music senkronu onayını bekliyor: {} değişiklik", songs), ui::ToastKind::Info,
                         tr(L"Gözden geçir"), [] { openPreview(); });
}

std::wstring statusText() {
    auto* e = engine();
    if (!e) return {};
    std::wstring s;
    switch (e->phase()) {
    case YtmSync::Phase::Off: s = tr(L"Kapalı."); break;
    case YtmSync::Phase::Waiting:
        s = privsession::active() ? tr(L"Gizli oturum açık: bitince sürer.") : tr(L"Google hesabınla giriş yapınca başlar.");
        break;
    case YtmSync::Phase::Preparing:
        s = e->total() > 0 ? i18n::format(tr(L"Şarkılar eşleştiriliyor: {} / {}"),
                                          {std::to_wstring(e->done()), std::to_wstring(e->total())})
                           : std::wstring(tr(L"Kitaplığın listeleniyor…"));
        break;
    case YtmSync::Phase::Reading: s = tr(L"YouTube Music'teki beğenilerin okunuyor…"); break;
    case YtmSync::Phase::Confirm:
        s = e->pending() ? i18n::plural(L"Onayını bekliyor: {} değişiklik", e->pending()->songs()) : std::wstring{};
        break;
    case YtmSync::Phase::Sending:
        s = i18n::format(tr(L"Senkron: {} / {}"), {std::to_wstring(e->done()), std::to_wstring(e->total())});
        break;
    case YtmSync::Phase::Stopped:
        s = std::wstring(tr(L"Durdu.")) + L" " + stopReason(e->stopReason(), e->stopDetail());
        if (const int n = e->queuedSongs(); n > 0) s += L" " + i18n::plural(L"{} değişiklik bekliyor.", n);
        break;
    case YtmSync::Phase::Idle:
        s = e->lastSync() > 0 ? i18n::format(tr(L"Güncel. Son senkron: {}."), {relativeTime(e->lastSync())})
                              : std::wstring(tr(L"Henüz senkronize edilmedi."));
        break;
    }
    if (e->phase() == YtmSync::Phase::Idle && e->lastUnmatched() > 0)
        s += L" " + i18n::plural(L"{} şarkının eşleşmesi yok.", e->lastUnmatched());
    const auto& l = e->ledger();
    if (!l.likes.empty() || !l.lists.empty())
        s += L"\n" + i18n::format(tr(L"ShadeTube'un ekledikleri: {}, {}."),
                                  {i18n::plural(L"{} beğeni", static_cast<long long>(l.likes.size())),
                                   i18n::plural(L"{} liste", static_cast<long long>(l.lists.size()))});
    return s;
}

// ---- the rows -----------------------------------------------------------------------------------------------------------

// The status and the action that fits it; the page is rebuilt when the phase changes, the text follows the progress.
class SyncStatusRow : public SettingRow {
public:
    explicit SyncStatusRow(const std::function<void()>& rebuild) : SettingRow(tr(L"Senkron durumu"), statusText()) {
        auto* e = engine();
        phase_ = e->phase();
        using P = YtmSync::Phase;
        auto button = [this](std::wstring label, const char* icon, ButtonKind kind, std::function<void()> fn) {
            auto* b = control<Button>(150.f, kind, std::move(label), icon);
            b->onClick = std::move(fn);
        };
        switch (phase_) {
        case P::Idle:
        case P::Waiting:
            button(tr(L"Şimdi senkronize et"), "refresh", ButtonKind::Secondary, [] {
                if (auto* e2 = engine()) e2->syncNow();
            });
            break;
        case P::Confirm: button(tr(L"Gözden geçir"), "list", ButtonKind::Primary, [] { openPreview(); }); break;
        case P::Sending:
            button(tr(L"Durdur"), "stop", ButtonKind::Secondary, [] {
                if (auto* e2 = engine()) e2->stop();
            });
            break;
        case P::Stopped:
            button(tr(L"Sürdür"), "play", ButtonKind::Primary, [] {
                if (auto* e2 = engine()) e2->resume();
            });
            break;
        default: break;
        }
        e->subscribe(life_.ref(), [this, rebuild] {
            auto* e2 = engine();
            if (!e2) return;
            if (e2->phase() != phase_) return rebuild();
            setDescription(statusText());
        });
    }

private:
    YtmSync::Phase phase_;
    Lifetime life_;
};

std::wstring listsText() {
    auto* e = engine();
    std::wstring s = tr(L"Seçtiğin her çalma listesi için YouTube Music'te gizli bir liste oluşturulur ve güncel tutulur.");
    if (!e || e->lists().empty()) return s;
    std::wstring names;
    for (const auto& [key, name] : e->lists()) {
        if (!names.empty()) names += L", ";
        const catalog::Playlist* p = source::isSpotifyId(key) ? spotifyPlaylist(key) : ctx().library.playlist(key);
        names += p ? toWide(p->name) : toWide(name);
    }
    return s + L"\n" + i18n::plural(L"Seçili {} liste:", static_cast<long long>(e->lists().size())) + L" " + names;
}

void pickList(const std::string& key, const std::string& name) {
    auto* e = engine();
    if (!e) return;
    e->setListPicked(key, name, !e->listPicked(key));
    g().fingerprint = fingerprint();
}

std::vector<ui::MenuItem> pickerItems(const std::shared_ptr<ui::Menu*>& menu) {
    auto* e = engine();
    std::vector<ui::MenuItem> items;
    if (!e) return items;
    auto refresh = [menu] {
        if (*menu) (*menu)->replaceItems(pickerItems(menu));
    };
    std::unordered_set<std::string> shown;
    auto add = [&](const std::string& id, const std::string& name, const std::wstring& note) {
        ui::MenuItem it{toWide(name), "playlist", note, [id, name, refresh] {
                            pickList(id, name);
                            refresh();
                        }};
        it.checked = e->listPicked(id);
        it.keepOpen = true;
        items.push_back(std::move(it));
        shown.insert(id);
    };
    for (const auto& p : ctx().library.playlists()) add(p.id, p.name, {});
    if (source::loggedIn() && ctx().session)
        for (const auto& p : ctx().session->library().playlists)
            if (p.id != spotify::Api::kLikedSongsUri && source::isSpotifyId(p.id)) add(p.id, p.name, L"Spotify");
    // Picked lists that are not here now (another Spotify account's, a deleted one): listed to be unpicked.
    for (const auto& [key, name] : e->lists()) {
        if (shown.contains(key)) continue;
        add(key, name, {});
        items.back().tooltip = tr(L"Bu liste şu an yok (silinmiş ya da başka bir Spotify hesabının). Seçimi kaldırabilirsin.");
    }
    if (items.empty()) {
        ui::MenuItem none{tr(L"Henüz çalma listen yok"), "", {}, {}};
        none.enabled = false;
        items.push_back(std::move(none));
    }
    return items;
}

void openPicker(Button* anchor, const std::function<void()>& rebuild) {
    if (!ctx().window || !engine()) return;
    auto menu = std::make_shared<ui::Menu*>(nullptr);
    const gfx::Rect r = anchor->toWindow(anchor->rect());
    *menu = ui::Menu::open(ctx().window, {r.x, r.bottom() + 4}, pickerItems(menu), true);
    if (*menu)
        (*menu)->onClosed = [menu, rebuild] {
            *menu = nullptr;
            rebuild();
        };
}

} // namespace

// ---- the app's side ---------------------------------------------------------------------------------------------------

void ytmSyncMatchChanged(const catalog::Track&) {
    if (auto* e = engine(); e && e->active()) e->syncSoon(kMatchChangedMs);
}

void buildYtmSyncRows(ui::Column* c, const std::function<void()>& rebuild) {
    auto* e = engine();
    if (!e || !ctx().ytmHistory) return;
    settingsSubheading(c, tr(L"YouTube Music senkronu"));
    settingsToggle(c, tr(L"Beğenilen Şarkılar'ı senkronize et"),
                   tr(L"Beğendiğin şarkılar YouTube Music'te de beğenilir, her biri ShadeTube'un eşleştirdiği video olarak. "
                      L"Bir şarkının beğenisini kaldırırsan ShadeTube'un yaptığı beğeni de geri alınır."),
                   e->likedOn(), [rebuild](bool v) {
                       auto* e2 = engine();
                       if (!e2) return;
                       const bool was = e2->active();
                       e2->setLikedOn(v);
                       g().fingerprint = fingerprint();
                       if (v && ctx().ytmHistory && ctx().ytmHistory->sessionCookies().empty())
                           toast(tr(L"Göndermek için Google hesabınla giriş yap."));
                       if (was != e2->active()) rebuild();
                   });
    auto* lists = c->add<SettingRow>(tr(L"Senkronize edilen listeler"), listsText());
    auto* pick = lists->control<Button>(150.f, ButtonKind::Secondary, tr(L"Listeleri seç"), "playlist");
    pick->setDropdown(true);
    pick->onClick = [pick, rebuild] { openPicker(pick, rebuild); };
    if (e->active() || e->queued() > 0) c->add<SyncStatusRow>(rebuild);
    c->add<SettingRow>(tr(L"Nasıl çalışır"),
                       tr(L"Tek yönlüdür: ShadeTube'dan YouTube Music'e. Eşleşmesi olmayan şarkılar atlanır; bir şarkının "
                          L"eşleşmesini düzeltirsen (Yanlış eşleşme?) YouTube Music'te de değişir. ShadeTube yalnızca kendi "
                          L"eklediği beğenileri ve şarkıları geri alır: kendi yaptıklarına dokunulmaz, senkronu kapatmak "
                          L"hiçbir şey silmez. Büyük değişikliklerden önce onayın istenir; gizli oturumda hiçbir şey "
                          L"gönderilmez."));
}

void initYtmSync() {
    auto& st = g();
    st.sync = std::make_unique<YtmSync>();
    YtmSync& s = *st.sync;
    s.session = []() -> std::optional<YtmSync::Session> {
        auto* h = ctx().ytmHistory;
        if (!h) return std::nullopt;
        auto jar = h->sessionCookies();
        if (jar.empty()) return std::nullopt;
        return YtmSync::Session{std::move(jar), h->accountKey()};
    };
    s.answered = [](const std::vector<std::string>& setCookies, bool refused) {
        if (auto* h = ctx().ytmHistory) h->sessionAnswered(setCookies, refused);
    };
    s.privateSession = [] { return privsession::active(); };
    s.collect = [](YtmSync::CollectDone done, YtmSync::Progress progress) { collect(std::move(done), std::move(progress)); };
    s.onConfirmNeeded = [](bool userAsked) { confirmNeeded(userAsked); };
    s.onStopped = [](ytms::Stop why) {
        auto* e = engine();
        toast(i18n::format(tr(L"YouTube Music senkronu durdu: {}"), {stopReason(why, e ? e->stopDetail() : std::string{})}), true);
    };
    s.load();
    st.fingerprint = fingerprint();
    ctx().library.subscribe(st.life.ref(), [] { libraryChanged(); });
    if (auto* sess = ctx().session) {
        st.spotifyIn = source::loggedIn();
        sess->subscribe(st.life.ref(), [] {
            auto& s2 = g();
            // Logged out while a Spotify list was being read: it stops (its pages would no longer come).
            if (s2.spotifyIn && !source::loggedIn()) {
                s2.cts->cancel();
                s2.cts = std::make_shared<CTS>();
            }
            s2.spotifyIn = source::loggedIn();
            libraryChanged();
        });
        sess->subscribePlaylistEdits(st.life.ref(), [](const spotify::PlaylistEdit& ed) {
            if (auto* e = engine(); e && e->listPicked(ed.uri)) e->syncSoon(YtmSync::kDebounceMs);
        });
    }
    // A private session ended: what waited goes out.
    privsession::onChanged([] {
        Dispatcher::post([] {
            if (auto* e = engine()) e->tick();
        });
    });
    ctx().housekeepingHooks.push_back([] {
        if (auto* e = engine()) e->tick();
    });
    // Another Spotify account: a listing of the old one's stops; the new one's collections are looked at.
    ctx().accountLeaveHooks.push_back([] {
        g().cts->cancel();
        g().cts = std::make_shared<CTS>();
    });
    ctx().accountEnterHooks.push_back([] { libraryChanged(); });
    // Exit: the listing / matching and the request on their way stop; the queue is saved and goes on at the next start.
    ctx().persistHooks.push_back([] {
        g().cts->cancel();
        if (auto* e = engine()) e->shutdown();
    });
    if (s.active()) s.syncSoon(demo() ? 2000 : kStartDelayMs);
    ST_LOG_INFO(kTag, "{}; {} like(s) and {} list(s) in the ledger, {} request(s) queued", s.active() ? "on" : "off",
                s.ledger().likes.size(), s.ledger().lists.size(), s.queued());
}

} // namespace st::app
