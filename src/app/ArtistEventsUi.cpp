// Upcoming releases in the app: the scan, the Home shelf, the artist page's card and the setting (see ArtistEventsUi.h;
// the model is app/ArtistEvents).
#include "app/ArtistEventsUi.h"

#include "app/AppContext.h"
#include "app/BrowseModel.h"
#include "app/Components.h"
#include "app/NewReleases.h"
#include "app/PageWidgets.h"
#include "app/Router.h"
#include "app/SettingsWidgets.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "musicbrainz/MusicBrainz.h"
#include "ui/Layout.h"

#include <algorithm>
#include <set>

namespace st::app {

using namespace catalog;
using CTS = YoutubeExplode::CancellationTokenSource;

namespace {

constexpr int64_t kScanEverySec = 12 * 3600;     // the scan runs at most this often
constexpr int64_t kErrorBackoffSec = 45 * 60;    // after a scan that failed
constexpr int64_t kStartDelayMs = 60'000;        // after start: the library and Home load first
constexpr size_t kMaxArtists = 30;               // artists scanned (most played first, then followed)

// ---- The service ------------------------------------------------------------------------------------------------------

struct Service {
    events::Store store;
    bool inFlight = false;
    int64_t readyAt = 0;         // steadyMs() before which no scan starts
    std::shared_ptr<CTS> cancel;
    Lifetime life;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    std::string signature;       // what the shelf showed when listeners were last told
    int64_t signedAt = 0;        // unix seconds of that signature (releases that came out drop off within a minute)
};
Service& svc() {
    static Service s;
    return s;
}

std::filesystem::path storeFile() { return paths::cacheDir() / L"artist-events.json"; }

bool enabled() { return Settings::get().artistEvents; }

std::string shelfSignature() {
    if (!enabled()) return "off";
    std::string sig;
    for (const auto& u : events::upcoming(svc().store, nowUnix(), releases::localToday(), 12)) sig += u.album.id + ";";
    return sig;
}

// Tells the listeners when what the shelf shows changed (a scan, the switch, a release that came out).
void notifyIfChanged(bool force = false) {
    auto& s = svc();
    s.signedAt = nowUnix();
    std::string sig = shelfSignature();
    if (!force && sig == s.signature) return;
    s.signature = std::move(sig);
    std::erase_if(s.listeners, [](const auto& l) { return l.first.expired(); });
    const auto snapshot = s.listeners;   // a listener may rebuild a page that subscribes again
    for (const auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
}

// Starts a scan when one is due: on, not in flight, past the start delay and the back-off, 12 h after the last.
void scan() {
    auto& s = svc();
    if (s.inFlight || !enabled() || steadyMs() < s.readyAt) return;
    const int64_t now = nowUnix();
    if (now < s.store.retryAt || now - s.store.scannedAt < kScanEverySec) return;

    // The artists: the most played, then the followed ones. MusicBrainz answers for its own artists (MBIDs) only.
    std::vector<std::string> mbids;
    std::set<std::string> seen;
    auto add = [&](const std::string& id) {
        if (mbids.size() < kMaxArtists && browse::isMbid(id) && seen.insert(id).second) mbids.push_back(id);
    };
    for (const auto& a : ctx().library.topArtists(20)) add(a.id);
    for (const auto& a : ctx().library.artists()) add(a.id);
    if (mbids.empty()) return;

    s.inFlight = true;
    s.cancel = std::make_shared<CTS>();
    ST_LOG_INFO("events", "scanning {} artist(s)", mbids.size());
    async(
        Priority::Low, s.life.ref(),
        [mbids, tomorrow = events::isoDay(releases::localToday() + 1), ct = s.cancel->token()] {
            return mb::upcomingReleaseGroups(mbids, tomorrow, ct);
        },
        [](Result<std::vector<Album>> r) {
            auto& s = svc();
            s.inFlight = false;
            const int64_t now = nowUnix();
            if (!r) {
                ST_LOG_WARN("events", "scan failed: {}", r.errorMessage());
                s.store.retryAt = now + kErrorBackoffSec;
                events::save(s.store, storeFile());
                return;
            }
            s.store.mbUpcoming = std::move(*r);
            s.store.scannedAt = now;
            events::save(s.store, storeFile());
            ST_LOG_INFO("events", "scan: {} announced release group(s)", s.store.mbUpcoming.size());
            notifyIfChanged();
        });
}

// ---- Labels ------------------------------------------------------------------------------------------------------------

// "20 Ara 2026" / "Ara 2026" / "2026".
std::wstring dateLabel(const std::string& iso) {
    const int y = iso.size() >= 4 ? std::atoi(iso.substr(0, 4).c_str()) : 0;
    const int m = iso.size() >= 7 ? std::atoi(iso.substr(5, 2).c_str()) : 0;
    const int d = iso.size() >= 10 ? std::atoi(iso.substr(8, 2).c_str()) : 0;
    if (y <= 0) return {};
    std::wstring s = std::to_wstring(y);
    if (m >= 1 && m <= 12) s = i18n::monthAbbrev(m) + L" " + s;
    if (d >= 1 && m >= 1 && m <= 12) s = std::to_wstring(d) + L" " + s;
    return s;
}

// "5 gün kaldı" / "3 sa 12 dk kaldı" / "12 dk kaldı".
std::wstring countdownLabel(int64_t seconds) {
    const auto cd = events::countdown(seconds);
    std::wstring left;
    if (cd.days > 0) left = i18n::plural(L"{} gün", cd.days);
    else if (cd.hours > 0) left = i18n::format(tr(L"{} sa {} dk"), {std::to_wstring(cd.hours), std::to_wstring(cd.minutes)});
    else left = i18n::format(tr(L"{} dk"), {std::to_wstring(cd.minutes)});
    return i18n::format(tr(L"{} kaldı"), {left});
}

std::wstring kindLabel(const Album& a) {
    std::string t = a.primaryType;
    std::transform(t.begin(), t.end(), t.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (t == "single") return tr(L"Tekli");
    if (t == "ep") return L"EP";
    if (t == "compilation") return tr(L"Derleme");
    return tr(L"Albüm");
}

// Opening an announced release: its album page (a MusicBrainz release group).
std::function<void()> openRelease(const Album& a) {
    return [id = a.id] { ctx().router->navigate({RouteKind::Album, id}); };
}

} // namespace

// ---- Public -------------------------------------------------------------------------------------------------------------

void subscribeArtistEvents(Lifetime::Ref owner, std::function<void()> fn) {
    auto& l = svc().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    l.emplace_back(std::move(owner), std::move(fn));
}

void addUpcomingShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow) {
    if (!enabled()) return;
    const auto list = events::upcoming(svc().store, nowUnix(), releases::localToday(), 20);
    if (list.empty()) return;
    c->add<SectionHeader>(tr(L"Yakında"), toUpperTr(tr(L"Duyurulan çıkışlar")));
    ui::Widget* row = makeRow ? makeRow(c) : nullptr;
    if (!row) return;
    for (const auto& u : list) {
        std::string artists;
        for (size_t i = 0; i < u.album.artists.size() && i < 2; ++i) artists += (i ? ", " : "") + u.album.artists[i].name;
        auto* card = row->add<MediaCard>(toWide(u.album.name), kindLabel(u.album) + L" · " + toWide(artists), u.album.images);
        card->setBadge(toUpperTr(dateLabel(u.at.substr(0, 10))));
        card->onOpen = openRelease(u.album);
    }
}

std::optional<UpcomingCard> artistUpcomingCard(const ArtistPage& page) {
    if (!enabled()) return std::nullopt;
    const auto u = events::upcomingOf(page, releases::localToday());
    if (!u) return std::nullopt;
    const int64_t now = nowUnix();
    UpcomingCard card;
    std::wstring label = toUpperTr(tr(L"Yakında"));
    if (const std::wstring date = dateLabel(u->at.substr(0, std::min<size_t>(u->at.size(), 10))); !date.empty())
        label += L" · " + toUpperTr(date);
    card.label = label;
    card.title = toWide(u->album.name);
    card.subtitle = kindLabel(u->album);
    if (u->at.size() >= 10 && u->when > now) card.subtitle += L" · " + countdownLabel(u->when - now);
    card.images = u->album.images;
    card.open = openRelease(u->album);
    return card;
}

void buildArtistEventsRows(ui::Column* c, const std::function<void()>&) {
    settingsSubheading(c, tr(L"Yakında"));   // its own group (the card's last one is Discord)
    settingsToggle(c, tr(L"Duyurulan çıkışlar"),
                   tr(L"En çok dinlediğin ve takip ettiğin MusicBrainz sanatçılarının duyurulan albümleri günde iki kez "
                      L"MusicBrainz'den denetlenir; Ana Sayfa'da \"Yakında\" rafında ve sanatçı sayfalarında gösterilir."),
                   Settings::get().artistEvents, [](bool on) {
                       Settings::get().artistEvents = on;
                       notifyIfChanged(true);
                   });
}

void initArtistEvents() {
    auto& s = svc();
    s.store = events::load(storeFile());
    // Versions before 0.18 also kept Spotify's artist overviews here (concerts, Spotify's announced releases, the
    // name -> Spotify id lookups and the connection's city): there is nothing to show them with any more.
    if (!s.store.artists.empty() || !s.store.spotifyIds.empty() || !s.store.autoCity.empty()) {
        s.store.artists.clear();
        s.store.spotifyIds.clear();
        s.store.autoCity.clear();
        events::save(s.store, storeFile());
    }
    s.readyAt = steadyMs() + kStartDelayMs;
    s.signature = shelfSignature();
    s.signedAt = nowUnix();
    // Every ~2 s: a scan when one is due (cheap otherwise); once a minute whether the shelf changed (a release that came
    // out drops off).
    ctx().housekeepingHooks.push_back([] {
        auto& s = svc();
        scan();
        if (nowUnix() - s.signedAt >= 60) notifyIfChanged();
    });
    ctx().persistHooks.push_back([] {
        auto& s = svc();
        if (s.cancel) s.cancel->cancel();
        s.life.renew();
    });
}

} // namespace st::app
