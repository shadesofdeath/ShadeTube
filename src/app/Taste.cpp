// Öğrenen öneriler in the app: the feedback, the builds, the store, rerank() and the settings rows (see Taste.h).
#include "app/Taste.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/Blacklist.h"
#include "app/InternetRadio.h"
#include "app/ListenStats.h"
#include "app/PrivateSession.h"
#include "app/SettingsWidgets.h"
#include "app/SmartMix.h"
#include "app/Stations.h"
#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "player/Player.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Popups.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace st::app::taste {

using catalog::Track;

namespace {

constexpr int64_t kSaveEveryMs = 60'000;
constexpr size_t kMaxPicked = 4'000;          // remembered picks (ids), the oldest half forgotten beyond
constexpr size_t kMaxHistoryPlays = 200'000;  // newest plays a build reads

// What a build makes (shared, read-only once made).
struct Built {
    Embeddings embeddings;
    Profile profile;
    size_t plays = 0;      // the history's size it was built from
    int64_t at = 0;        // unix seconds
};

struct Pick {
    Source source = Source::Other;
    Reason reason = Reason::None;
};

// The song playing now, as the model saw it when it started.
struct Current {
    bool active = false;
    std::string id, key, artist;
    Vec x{};
    bool hasX = false;
    bool picked = false;
    uint64_t generation = 0;   // Player::queueGeneration() when it started
    int64_t durationMs = 0;
    int64_t furthestMs = 0;
    int64_t listenedMs = 0;
    bool taught = false;       // a like / block already taught the model about it
};

struct State {
    Model model = Model::prior();
    std::filesystem::path file;
    bool loaded = false;
    bool dirty = false;
    int64_t lastSaveMs = 0;
    std::shared_ptr<const Built> built;
    bool building = false;
    size_t buildPlays = 0;                 // the history's size when the last build started
    int64_t buildAt = 0;                   // steadyMs() of the last build start
    bool replayLogged = false;
    // The open settings page's rebuild, set by a "Öğrendikleri" row built before the model was ready: called once when
    // a build lands, so the row loses its "dinleme geçmişin büyüdükçe..." note (it is guarded by the page's lifetime).
    std::function<void()> rowRebuild;
    std::unordered_map<std::string, Pick> picked;   // track id -> why the app picked it
    std::deque<std::string> pickedOrder;
    std::vector<std::pair<std::string, std::string>> session;   // (key, artist) streamed in this session, newest last
    int64_t sessionEnd = 0;                // unix seconds the last song of the session ended
    Current cur;
    std::unordered_set<std::string> likedAtStart;   // ids liked when the current song started (a new like teaches)
    Lifetime life;                         // builds of the previous account are dropped
};

State& st() {
    static State s;
    return s;
}

int64_t now() { return nowUnix(); }

bool notASong(const Track& t) { return radio::isStationId(t.id) || catalog::isPodcastId(t.id); }

std::string artistOf(const Track& t) {
    for (const auto& a : t.artists)
        if (!a.name.empty()) return smartmix::foldName(a.name);
    return {};
}

int localDaypart(int64_t unix) {
    static LocalClock clock = systemLocalClock();   // UI thread only
    const int64_t local = clock(unix);
    const int64_t s = ((local % 86400) + 86400) % 86400;
    return daypartOf(static_cast<int>(s / 3600));
}

// ---- store --------------------------------------------------------------------------------------------------------------

void load() {
    auto& s = st();
    s.file = accounts::file(L"taste-model.json");
    s.model = Model::prior();
    if (const auto j = safefile::readJson(s.file)) s.model = Model::fromJson(*j);
    s.loaded = true;
    s.dirty = false;
    ST_LOG_INFO("taste", "model loaded: {} update(s), {} pick(s) heard / {} skipped", s.model.updates, s.model.pickedHeard,
                s.model.pickedSkipped);
}

void save(bool now) {
    auto& s = st();
    if (!s.loaded || !s.dirty || s.file.empty()) return;
    s.dirty = false;
    s.lastSaveMs = steadyMs();
    std::string data = s.model.toJson().dump();
    const uint64_t ticket = safefile::ticket();
    auto write = [file = s.file, data = std::move(data), ticket] {
        if (!safefile::write(file, data, {.ticket = ticket})) ST_LOG_WARN("taste", "could not write {}", toUtf8(file.wstring()));
    };
    if (now) write();
    else background(Priority::Low, std::move(write));
}

void remember(const Track& t, Source source, Reason reason) {
    auto& s = st();
    if (t.id.empty()) return;
    const bool fresh = !s.picked.contains(t.id);
    s.picked[t.id] = {source, reason};
    if (fresh) s.pickedOrder.push_back(t.id);
    if (s.pickedOrder.size() > kMaxPicked) {
        while (s.pickedOrder.size() > kMaxPicked / 2) {
            s.picked.erase(s.pickedOrder.front());
            s.pickedOrder.pop_front();
        }
    }
}

// ---- builds -------------------------------------------------------------------------------------------------------------

void build() {
    auto& s = st();
    if (s.building || !listenStats().loaded()) return;
    s.building = true;
    s.buildPlays = listenStats().playCount();
    s.buildAt = steadyMs();
    // Snapshot on the UI thread (plain data); the keys, the training and the profile on a worker.
    const auto& plays = listenStats().plays();
    const size_t from = plays.size() > kMaxHistoryPlays ? plays.size() - kMaxHistoryPlays : 0;
    std::vector<ListenStats::Play> snapshot(plays.begin() + static_cast<std::ptrdiff_t>(from), plays.end());
    std::vector<ListenStats::Track> tracks = listenStats().tracks();
    std::vector<Track> liked = ctx().library.liked();
    const bool logReplay = !s.replayLogged;
    s.replayLogged = true;
    async(Priority::Low, s.life.ref(),
          [snapshot = std::move(snapshot), tracks = std::move(tracks), liked = std::move(liked), logReplay] {
              const auto t0 = std::chrono::steady_clock::now();
              History h;
              h.tracks.reserve(tracks.size());
              for (const auto& t : tracks) {
                  const Track c = ListenStats::toCatalog(t);
                  h.tracks.push_back({smartmix::trackKey(c), artistOf(c), t.durationMs});
              }
              h.listens.reserve(snapshot.size());
              for (const auto& p : snapshot)
                  if (p.track < h.tracks.size()) h.listens.push_back({p.track, p.startedAt, p.listenedMs});
              // Imported plays are merged in time order by ListenStats already; keep it sorted anyway.
              std::stable_sort(h.listens.begin(), h.listens.end(), [](const Listen& a, const Listen& b) { return a.at < b.at; });
              std::vector<std::string> likedKeys;
              likedKeys.reserve(liked.size());
              for (const auto& t : liked) likedKeys.push_back(smartmix::trackKey(t));
              auto b = std::make_shared<Built>();
              b->embeddings = train(h);
              LocalClock clock = systemLocalClock();   // one per worker
              b->profile = buildProfile(h, b->embeddings, likedKeys, nowUnix(), [&clock](int64_t t) {
                  const int64_t local = clock(t);
                  return static_cast<int>((((local % 86400) + 86400) % 86400) / 3600);
              });
              b->plays = h.listens.size();
              b->at = nowUnix();
              const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
              ST_LOG_INFO("taste", "built from {} play(s): {} song(s), {} artist(s), {} session(s) in {} ms", h.listens.size(),
                          b->embeddings.trackIndex.size(), b->embeddings.artistIndex.size(), b->embeddings.sessions, ms);
              if (logReplay && h.listens.size() >= 2'000) {
                  const ReplayResult r = replay(h, 10, 49, 0.8, 7, 1'000);
                  ST_LOG_INFO("taste", "replay: {} case(s), hit@10 model {:.3f}, play-count baseline {:.3f}, chance 0.200",
                              r.cases, r.modelHits, r.baselineHits);
              }
              return std::shared_ptr<const Built>(std::move(b));
          },
          [](Result<std::shared_ptr<const Built>> r) {
              auto& s = st();
              s.building = false;
              if (!r) {
                  ST_LOG_WARN("taste", "build failed");
                  return;
              }
              s.built = std::move(*r);
              if (ready() && s.rowRebuild) std::exchange(s.rowRebuild, {})();
          });
}

void maybeRebuild() {
    auto& s = st();
    if (!enabled() || s.building || !listenStats().loaded()) return;
    const size_t plays = listenStats().playCount();
    const bool first = !s.built && s.buildAt == 0;
    const bool grown = plays >= s.buildPlays + kRebuildPlays || plays + kRebuildPlays <= s.buildPlays;   // an import / a clear
    const bool old = s.buildAt > 0 && steadyMs() - s.buildAt >= kRebuildHours * 3'600'000;
    if (first || grown || old) build();
}

// ---- features of a song -------------------------------------------------------------------------------------------------

Context contextNow() {
    auto& s = st();
    Context c;
    c.now = now();
    if (s.sessionEnd > 0 && c.now - s.sessionEnd > kSessionGapS) s.session.clear();
    c.recent = s.session;
    c.daypart = localDaypart(c.now);
    c.seed = static_cast<uint64_t>(c.now / 60) * 0x9e3779b97f4a7c15ull + s.session.size();
    return c;
}

Candidate candidateOf(const Track& t, Source source, int rank, int size) {
    return {smartmix::trackKey(t), artistOf(t), source, rank, size, t.listenCount};
}

const Embeddings& embeddings() {
    static const Embeddings none;
    return st().built ? st().built->embeddings : none;
}
const Profile& profile() {
    static const Profile none;
    return st().built ? st().built->profile : none;
}

// ---- feedback -----------------------------------------------------------------------------------------------------------

void teach(const Current& c, Outcome o) {
    auto& s = st();
    if (!c.hasX) return;
    const float share = c.durationMs > 0 ? static_cast<float>(c.furthestMs) / static_cast<float>(c.durationMs) : 0.f;
    const Label l = labelOf(o, c.picked, share);
    if (c.picked) {
        if (o == Outcome::Complete || o == Outcome::Like) ++s.model.pickedHeard;
        if (o == Outcome::Skip || o == Outcome::Block) ++s.model.pickedSkipped;
    }
    if (l.weight <= 0.f) {
        s.dirty = s.dirty || c.picked;
        return;
    }
    s.model.update(c.x, l.y, l.weight);
    s.dirty = true;
    ST_LOG_DEBUG("taste", "{} {} ({}): y {} weight {:.2f}, p now {:.3f}", outcomeName(o), c.key, c.picked ? "picked" : "user",
                 l.y, l.weight, s.model.predict(c.x));
}

// Keeps the furthest position and the heard time of the current song (player samples).
void sample() {
    auto& s = st();
    auto* p = ctx().player;
    if (!s.cur.active || !p || !p->current() || p->current()->id != s.cur.id) return;
    s.cur.furthestMs = std::max(s.cur.furthestMs, p->positionMs());
    if (const int64_t d = p->durationMs(); d > 0) s.cur.durationMs = d;
    if (listenStats().active() && listenStats().currentTrackId() == s.cur.id)
        s.cur.listenedMs = std::max(s.cur.listenedMs, listenStats().currentListenedMs());
}

// The current song is over: learn from how it ended. `interrupted`: the user started another queue (no signal).
void finish(bool interrupted) {
    auto& s = st();
    if (!s.cur.active) return;
    Current c = std::move(s.cur);
    s.cur = {};
    const auto o = classify(c.furthestMs, c.listenedMs, c.durationMs);
    if (o && *o != Outcome::Skip) {
        // Heard: part of the session ("now") from here on.
        s.session.emplace_back(c.key, c.artist);
        if (s.session.size() > 2 * kRecent) s.session.erase(s.session.begin());
        s.sessionEnd = now();
    }
    if (interrupted || c.taught || !o || !enabled()) return;
    teach(c, *o);
}

void trackChanged(const Track& t) {
    auto& s = st();
    auto* p = ctx().player;
    sample();
    const bool interrupted = s.cur.active && p && p->queueGeneration() != s.cur.generation;
    finish(interrupted);
    if (!p || t.id.empty() || notASong(t) || !privsession::records(privsession::Recorder::Stats)) return;
    if (t.name.empty()) return;
    Current c;
    c.active = true;
    c.id = t.id;
    c.key = smartmix::trackKey(t);
    c.artist = artistOf(t);
    c.generation = p->queueGeneration();
    c.durationMs = t.durationMs;
    const auto pick = s.picked.find(t.id);
    const bool inStation = stations::isStationContext(p->context().uri);
    c.picked = t.recommended || pick != s.picked.end() || inStation;
    if (enabled() && s.built && !c.key.empty()) {
        const Source src = pick != s.picked.end() ? pick->second.source : inStation ? Source::Similar : Source::Other;
        c.x = features(candidateOf(t, src, -1, 0), contextNow(), profile(), embeddings());
        c.hasX = true;
    }
    s.likedAtStart.clear();
    if (ctx().library.isLiked(t.id)) s.likedAtStart.insert(t.id);
    s.cur = std::move(c);
}

// A like of the playing song (not liked when it started) or a block of it: taught at once, more than an ending.
void strongSignal(Outcome o) {
    auto& s = st();
    if (!s.cur.active || s.cur.taught || !enabled() || !privsession::records(privsession::Recorder::Stats)) return;
    s.cur.taught = true;
    teach(s.cur, o);
}

} // namespace

// ---- API ----------------------------------------------------------------------------------------------------------------

bool enabled() { return Settings::get().tasteModel; }
bool ready() { return st().built != nullptr && !st().built->embeddings.empty(); }

std::vector<Track> rerank(std::vector<Track> tracks, Source source, const RerankOptions& opt) {
    auto& s = st();
    if (tracks.empty()) return tracks;
    if (!enabled() || !s.built) {
        if (opt.keep > 0 && tracks.size() > opt.keep) tracks.resize(opt.keep);
        if (opt.markPicked)
            for (const auto& t : tracks) remember(t, source, Reason::None);
        return tracks;
    }
    std::vector<Candidate> cands;
    cands.reserve(tracks.size());
    const int n = static_cast<int>(tracks.size());
    for (int i = 0; i < n; ++i) cands.push_back(candidateOf(tracks[static_cast<size_t>(i)], source, opt.sourceOrder ? i : -1, opt.sourceOrder ? n : 0));
    Context c = contextNow();
    c.discovery = opt.discovery;
    const auto ranked = rank(cands, c, profile(), embeddings(), s.model, {.keep = opt.keep, .diversity = opt.diversity});
    std::vector<Track> out;
    out.reserve(ranked.size());
    for (const auto& r : ranked) {
        out.push_back(std::move(tracks[r.index]));
        if (opt.markPicked) remember(out.back(), source, r.reason);
    }
    ST_LOG_DEBUG("taste", "reranked {} song(s) -> {}", cands.size(), out.size());
    return out;
}

std::wstring reasonText(const std::string& trackId) {
    if (!enabled()) return {};
    const auto it = st().picked.find(trackId);
    if (it == st().picked.end()) return {};
    switch (it->second.reason) {
    case Reason::Mood: return tr(L"Şu an dinlediklerine uyuyor");
    case Reason::Taste: return tr(L"Genel zevkine uyuyor");
    case Reason::Artist: return tr(L"Sık dinlediğin bir sanatçıdan");
    case Reason::Daypart: return tr(L"Günün bu saatinde dinlediklerine benziyor");
    case Reason::Liked: return tr(L"Beğendiğin bir şarkı");
    case Reason::Similar: return tr(L"Sevdiğin sanatçılara benzer");
    case Reason::Explore: return tr(L"Yeni bir şey denemen için");
    case Reason::None: break;
    }
    return {};
}

void reset() {
    auto& s = st();
    s.model = Model::prior();
    s.dirty = true;
    save(false);
    ST_LOG_INFO("taste", "model reset to the prior");
}

} // namespace st::app::taste

namespace st::app {

void initTaste() {
    using namespace taste;
    auto& c = ctx();
    load();
    c.trackChangedHooks.push_back([](const catalog::Track& t) {
        trackChanged(t);
        maybeRebuild();
    });
    c.playerChangedHooks.push_back([] {
        sample();
        // Playback stopped (the queue ran out) or nothing is current: the song is over. A song that hasn't been heard
        // yet (just starting) is not.
        auto* p = ctx().player;
        auto& s = st();
        if (!s.cur.active || !p || (s.cur.furthestMs <= 0 && s.cur.listenedMs < 1'000)) return;
        if (!p->current() || p->status() == player::Status::Idle) finish(p->queueGeneration() != s.cur.generation);
    });
    c.housekeepingHooks.push_back([] {
        sample();
        maybeRebuild();
        auto& s = st();
        if (s.dirty && steadyMs() - s.lastSaveMs >= kSaveEveryMs) save(false);
    });
    c.persistHooks.push_back([] {
        st().cur = {};   // the song playing at exit teaches nothing (the exit is not a skip)
        save(true);
    });
    // Another account: its own model; the session and the picks start over.
    c.accountLeaveHooks.push_back([] {
        auto& s = st();
        save(true);
        s.life.renew();
        s.building = false;
        s.built.reset();
        s.buildAt = 0;
        s.buildPlays = 0;
        s.cur = {};
        s.session.clear();
        s.picked.clear();
        s.pickedOrder.clear();
    });
    c.accountEnterHooks.push_back([] {
        load();
        maybeRebuild();
    });
    // The history loaded / an import landed / it was cleared: rebuild when it changed enough.
    listenStats().subscribe(st().life.ref(), [] { Dispatcher::post([] { maybeRebuild(); }); });
    c.library.subscribe(st().life.ref(), [] {
        auto& s = st();
        if (s.cur.active && !s.likedAtStart.contains(s.cur.id) && ctx().library.isLiked(s.cur.id)) strongSignal(Outcome::Like);
    });
    blacklist::onChanged([] {
        auto& s = st();
        auto* p = ctx().player;
        if (s.cur.active && p && p->current() && p->current()->id == s.cur.id && blacklist::isBlocked(*p->current()))
            strongSignal(Outcome::Block);
    });
    maybeRebuild();
}

void buildTasteRows(ui::Column* c, const std::function<void()>& rebuild) {
    using namespace taste;
    settingsToggle(c, tr(L"Öğrenen öneriler"),
                   tr(L"Nasıl dinlediğinden bu bilgisayarda öğrenir: sonuna kadar dinlediğin, atladığın, beğendiğin ve "
                      L"engellediğin şarkılar. Akıllı karıştırma, sonsuz çalma, radyo ve istasyonlar önerilerini buna göre "
                      L"sıralar. Hiçbir şey bir sunucuya gönderilmez; gizli oturumda öğrenmez."),
                   enabled(), [rebuild](bool v) {
                       Settings::get().tasteModel = v;
                       if (v) maybeRebuild();
                       rebuild();
                   });
    if (!enabled()) return;
    const auto& m = st().model;
    std::wstring desc;
    // One note at most: "Henüz bir şey öğrenmedi..." already says that more listening helps.
    if (m.updates == 0) {
        desc = tr(L"Henüz bir şey öğrenmedi. Birkaç şarkı dinledikçe önerilerin sana göre sıralanır.");
    } else {
        desc = i18n::plural(L"{} şarkıdan öğrendi", static_cast<int64_t>(m.updates));
        const uint64_t picks = m.pickedHeard + m.pickedSkipped;
        if (picks >= 5) {
            const int share = static_cast<int>(m.pickedHeard * 100 / picks);
            desc += L" · " + i18n::format(tr(L"Sonuna kadar dinlenen öneriler: %{}"), {std::to_wstring(share)});
        }
        if (!ready()) desc += std::wstring(L" · ") + tr(L"dinleme geçmişin büyüdükçe daha iyi tanır");
    }
    // Built before the model is: built again when it is (the page's rebuild is a no-op once the page is gone).
    st().rowRebuild = ready() ? std::function<void()>{} : rebuild;
    auto* row = c->add<SettingRow>(tr(L"Öğrendikleri"), desc);
    row->control<ui::Button>(96.f, ui::ButtonKind::Secondary, tr(L"Sıfırla"))->onClick = [rebuild] {
        if (!ctx().window) return;
        ui::Dialog::confirm(ctx().window, tr(L"Öğrendikleri sıfırlansın mı?"),
                            tr(L"Öneriler baştan öğrenilir. Dinleme geçmişin ve istatistiklerin olduğu gibi kalır."),
                            tr(L"Sıfırla"),
                            [rebuild] {
                                reset();
                                toast(tr(L"Öğrenen öneriler sıfırlandı"));
                                rebuild();
                            },
                            true);
    };
}

} // namespace st::app
