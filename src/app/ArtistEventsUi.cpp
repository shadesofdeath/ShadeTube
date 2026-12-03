// Concerts and upcoming releases in the app: the scan, the Home shelves, the artist page's parts and the settings (see
// ArtistEventsUi.h; the model is app/ArtistEvents).
#include "app/ArtistEventsUi.h"

#include "app/AppContext.h"
#include "app/BrowseModel.h"
#include "app/Components.h"
#include "app/NewReleases.h"
#include "app/PageWidgets.h"
#include "app/Router.h"
#include "app/SettingsWidgets.h"
#include "app/Social.h"
#include "app/Source.h"
#include "app/SystemOpen.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "musicbrainz/MusicBrainz.h"
#include "spotify/Auth.h"
#include "spotify/Session.h"
#include "spotify/SpotifyApi.h"
#include "ui/Layout.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#include <YoutubeExplode/Exceptions.hpp>

#ifdef _WIN32
#include <shellapi.h>
#else
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <chrono>
#include <mutex>
#include <set>
#include <thread>

namespace st::app {

using namespace catalog;
using gfx::accent;
using gfx::colors;
namespace type = gfx::type;
using CT = YoutubeExplode::CancellationToken;
using CTS = YoutubeExplode::CancellationTokenSource;
using OperationCanceled = YoutubeExplode::Exceptions::OperationCanceledException;

namespace {

constexpr int64_t kScanEverySec = 12 * 3600;     // the scan runs at most this often
constexpr int64_t kErrorBackoffSec = 45 * 60;    // after a scan that got nothing
constexpr int64_t kRateLimitMinSec = 30 * 60;    // after a 429 without (or with a shorter) Retry-After
constexpr int64_t kStartDelayMs = 60'000;        // after start: the library and Home load first
constexpr size_t kMaxArtists = 30;               // artists scanned (most played first, then followed)
constexpr int kGapMs = 1500;                     // between two artists: gentle on Spotify
constexpr size_t kPageConcerts = 5;              // concert rows on the artist page

void openUrl(const std::string& url) {
    if (url.rfind("https://", 0) == 0) sysopen::url(url);
}

std::string spotifyWebId(const std::string& uri) {
    const auto p = uri.rfind(':');
    return p == std::string::npos ? uri : uri.substr(p + 1);
}

// ---- The service ------------------------------------------------------------------------------------------------------

struct Service {
    events::Store store;
    bool demo = false;           // SHADETUBE_SPOTIFY_DEMO's artist-events.json: shown, never scanned or saved
    bool inFlight = false;
    bool dirty = false;          // an artist page updated the cache: saved at exit / with the next scan
    int64_t readyAt = 0;         // steadyMs() before which no scan starts
    std::shared_ptr<CTS> cancel;
    Lifetime life;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    std::string signature;       // what the shelves showed when listeners were last told
    std::string cities;          // the setting the signature was made with
    int64_t signedAt = 0;        // unix seconds of that signature (concerts that began drop off within a minute)
};
Service& svc() {
    static Service s;
    return s;
}

std::filesystem::path storeFile() { return paths::cacheDir() / L"artist-events.json"; }

bool enabled() { return Settings::get().artistEvents; }

// The cities "Yakınındaki konserler" looks at: the setting's, else where Spotify places the connection.
std::vector<std::string> activeCities() {
    auto cities = events::parseCities(Settings::get().concertCities);
    if (cities.empty() && !svc().store.autoCity.empty()) cities.push_back(events::foldCity(svc().store.autoCity));
    return cities;
}

std::string shelfSignature() {
    if (!enabled()) return "off";
    const int64_t now = nowUnix();
    std::string sig;
    for (const auto& n : events::nearby(svc().store, activeCities(), now, 12)) sig += n.concert.id + ";";
    sig += "|";
    for (const auto& u : events::upcoming(svc().store, now, releases::localToday(), 12)) sig += u.album.id + ";";
    return sig;
}

// Tells the listeners when what the shelves show changed (a scan, an artist page, the cities, a concert that began).
void notifyIfChanged(bool force = false) {
    auto& s = svc();
    s.cities = Settings::get().concertCities;
    s.signedAt = nowUnix();
    std::string sig = shelfSignature();
    if (!force && sig == s.signature) return;
    s.signature = std::move(sig);
    std::erase_if(s.listeners, [](const auto& l) { return l.first.expired(); });
    const auto snapshot = s.listeners;   // a listener may rebuild a page that subscribes again
    for (const auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
}

// Worker thread: the Spotify Api for public data - the session's when logged in, else one with the logged-out web
// player's token (minted on first use, renewed before it expires).
spotify::Api* publicApi(spotify::Api* session, const CT& ct) {
    if (session) return session;
    static std::mutex m;
    static spotify::Api anon;
    static int64_t expiresAtMs = 0;
    std::lock_guard lock(m);
    const int64_t nowMs = nowUnix() * 1000;
    if (!anon.hasCredentials() || (expiresAtMs != 0 && nowMs >= expiresAtMs - 120'000)) {
        const auto token = spotify::fetchAnonymousToken(ct);
        if (!token.valid()) throw spotify::ApiError(401, "Spotify: no logged-out token");
        anon.setCredentials(token.accessToken, "");
        expiresAtMs = token.expiresAtMs;
    }
    return &anon;
}

using NameIds = std::map<std::string, std::pair<std::string, int64_t>>;

// Worker thread: an artist's Spotify URI ("" = none found). A Spotify artist is itself; a MusicBrainz artist goes by its
// Spotify link; any other by an artist search whose result has exactly this (folded) name. Lookups by name are kept in
// `known` (from the cache) / `learned` (new ones).
std::string spotifyUriOf(spotify::Api* api, const ArtistRef& a, const NameIds& known, NameIds& learned, int64_t now,
                         const CT& ct) {
    if (a.id.rfind("spotify:artist:", 0) == 0) return a.id;
    const std::string key = events::foldName(a.name);
    if (key.empty()) return {};
    if (auto it = known.find(key); it != known.end() && now - it->second.second < events::kNameTtlSec) return it->second.first;
    if (auto it = learned.find(key); it != learned.end()) return it->second.first;
    std::string uri;
    if (browse::isMbid(a.id)) {
        try {
            uri = mb::spotifyArtistOf(a.id, ct);
        } catch (const OperationCanceled&) {
            throw;
        } catch (const std::exception& e) {
            ST_LOG_DEBUG("events", "musicbrainz link of {}: {}", a.id, e.what());
        }
    }
    if (uri.empty()) {
        const auto batch = api->searchMore(spotify::SearchKind::Artists, a.name, 0, 5, ct);
        for (const auto& r : batch.results.artists)
            if (events::foldName(r.name) == key) {
                uri = r.id;
                break;
            }
    }
    learned[key] = {uri, now};
    return uri;
}

void applyEntry(events::ArtistEntry e) {
    if (e.id.rfind("spotify:artist:", 0) != 0) return;
    svc().store.put(std::move(e));
    svc().dirty = true;
}

// Starts a scan when one is due: on, not in flight, past the start delay and the back-off, 12 h after the last.
void scan() {
    auto& s = svc();
    if (s.demo || s.inFlight || !enabled() || steadyMs() < s.readyAt) return;
    const int64_t now = nowUnix();
    if (now < s.store.retryAt || now - s.store.scannedAt < kScanEverySec) return;

    // The artists: the most played, then the followed ones (Spotify's when logged in, else the local library's).
    std::vector<ArtistRef> artists;
    std::set<std::string> seen;
    auto add = [&](const std::string& id, const std::string& name) {
        if (artists.size() >= kMaxArtists || name.empty()) return;
        if (seen.insert(id.empty() ? "name:" + events::foldName(name) : id).second) artists.push_back({id, name});
    };
    for (const auto& a : ctx().library.topArtists(20)) add(a.id, a.name);
    if (source::loggedIn() && ctx().session)
        for (const auto& a : ctx().session->library().artists) add(a.id, a.name);
    for (const auto& a : ctx().library.artists()) add(a.id, a.name);
    if (artists.empty()) return;

    std::set<std::string> fresh;   // answered less than 12 h ago (an artist page opened meanwhile)
    for (const auto& e : s.store.artists)
        if (now - e.fetchedAt < events::kEntryTtlSec) fresh.insert(e.id);
    std::vector<std::string> mbids;
    for (const auto& a : artists)
        if (browse::isMbid(a.id)) mbids.push_back(a.id);

    s.inFlight = true;
    s.cancel = std::make_shared<CTS>();
    const auto ct = s.cancel->token();
    struct Out {
        std::vector<events::ArtistEntry> entries;
        NameIds learned;
        std::string autoCity;
        std::vector<Album> mbUpcoming;
        bool mbAsked = false;
        int rateLimitedSec = -1;
        int ok = 0, failed = 0;
    };
    ST_LOG_INFO("events", "scanning {} artist(s)", artists.size());
    async(
        Priority::Low, s.life.ref(),
        [session = source::activeApi(), artists, known = s.store.spotifyIds, fresh, mbids,
         tomorrow = events::isoDay(releases::localToday() + 1), ct, now] {
            Out o;
            spotify::Api* api = publicApi(session, ct);
            std::string firstUri;
            for (const auto& a : artists) {
                if (ct.isCancellationRequested()) break;
                try {
                    const std::string uri = spotifyUriOf(api, a, known, o.learned, now, ct);
                    if (uri.empty()) continue;
                    if (firstUri.empty()) firstUri = uri;
                    if (fresh.count(uri)) {
                        ++o.ok;
                        continue;
                    }
                    auto e = events::entryFrom(api->artistPage(uri, ct), now);
                    if (e.id.empty()) e.id = uri;
                    if (e.name.empty()) e.name = a.name;
                    o.entries.push_back(std::move(e));
                    ++o.ok;
                } catch (const spotify::ApiError& e) {
                    if (e.status == 429) {
                        o.rateLimitedSec = e.retryAfterSec;
                        break;
                    }
                    ++o.failed;
                    ST_LOG_DEBUG("events", "{}: {}", a.name, e.what());
                }
                for (int waited = 0; waited < kGapMs && !ct.isCancellationRequested(); waited += 100)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            // Where Spotify places this connection (logged in: the account's concert location).
            if (!firstUri.empty() && o.rateLimitedSec < 0 && !ct.isCancellationRequested()) {
                try {
                    o.autoCity = api->artistConcerts(firstUri, true, ct).nearbyLocation;
                } catch (const spotify::ApiError& e) {
                    ST_LOG_DEBUG("events", "nearby location: {}", e.what());
                }
            }
            // MusicBrainz' announced release groups of the MusicBrainz artists.
            if (!mbids.empty() && !ct.isCancellationRequested()) {
                try {
                    o.mbUpcoming = mb::upcomingReleaseGroups(mbids, tomorrow, ct);
                    o.mbAsked = true;
                } catch (const OperationCanceled&) {
                    throw;
                } catch (const std::exception& e) {
                    ST_LOG_DEBUG("events", "musicbrainz upcoming: {}", e.what());
                }
            }
            return o;
        },
        [](Result<Out> r) {
            auto& s = svc();
            s.inFlight = false;
            const int64_t now = nowUnix();
            if (!r) {
                ST_LOG_WARN("events", "scan failed: {}", r.errorMessage());
                s.store.retryAt = now + kErrorBackoffSec;
                events::save(s.store, storeFile());
                return;
            }
            for (auto& e : r->entries) applyEntry(std::move(e));
            for (auto& [k, v] : r->learned) s.store.spotifyIds[k] = v;
            if (!r->autoCity.empty()) s.store.autoCity = r->autoCity;
            if (r->mbAsked) s.store.mbUpcoming = std::move(r->mbUpcoming);
            if (r->rateLimitedSec >= 0)
                s.store.retryAt = now + std::max<int64_t>(r->rateLimitedSec, kRateLimitMinSec);
            if (r->ok > 0 || r->failed == 0) s.store.scannedAt = now;
            else s.store.retryAt = std::max(s.store.retryAt, now + kErrorBackoffSec);
            // Names learned long ago are asked again (an artist may join Spotify).
            std::erase_if(s.store.spotifyIds, [&](const auto& kv) { return now - kv.second.second > 2 * events::kNameTtlSec; });
            events::save(s.store, storeFile());
            s.dirty = false;
            ST_LOG_INFO("events", "scan: {} answered, {} failed, location '{}'", r->ok, r->failed, s.store.autoCity);
            notifyIfChanged();
        });
}

// ---- Labels ------------------------------------------------------------------------------------------------------------

struct Parts {
    int y = 0, m = 0, d = 0, hh = -1, mm = -1;
    int weekday = -1;   // 0 = Sunday
};
Parts partsOf(const std::string& iso) {
    Parts p;
    if (iso.size() >= 10) {
        p.y = std::atoi(iso.substr(0, 4).c_str());
        p.m = std::atoi(iso.substr(5, 2).c_str());
        p.d = std::atoi(iso.substr(8, 2).c_str());
        using namespace std::chrono;
        const year_month_day ymd{year{p.y}, month{static_cast<unsigned>(p.m)}, day{static_cast<unsigned>(p.d)}};
        if (ymd.ok()) p.weekday = static_cast<int>(weekday{sys_days{ymd}}.c_encoding());
    }
    if (iso.size() >= 16 && iso[10] == 'T') {
        p.hh = std::atoi(iso.substr(11, 2).c_str());
        p.mm = std::atoi(iso.substr(14, 2).c_str());
    }
    return p;
}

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

// "Cumartesi 21:00" in the venue's own time.
std::wstring dayTimeLabel(const std::string& iso) {
    const Parts p = partsOf(iso);
    std::wstring s = p.weekday >= 0 ? i18n::weekdayName(p.weekday) : std::wstring();
    if (p.hh >= 0) {
        wchar_t t[8];
        swprintf(t, 8, L"%02d:%02d", p.hh, p.mm);
        s += (s.empty() ? L"" : L" ") + std::wstring(t);
    }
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

// What opening an announced release does: a Spotify one opens Spotify's page in the browser (its countdown page; the
// app's album page needs the tracks); a MusicBrainz release group opens its album page.
std::function<void()> openRelease(const Album& a) {
    if (a.id.rfind("spotify:album:", 0) == 0)
        return [url = "https://open.spotify.com/album/" + spotifyWebId(a.id)] { openUrl(url); };
    return [id = a.id] { ctx().router->navigate({RouteKind::Album, id}); };
}

// The concert's ticket sellers (Spotify's concert page lists them): one opens at once, several give a menu; none, or
// a failure, opens Spotify's page of the concert.
void openConcert(const Concert& c, gfx::Point anchor) {
    static Lifetime life;
    const std::string spotifyPage = "https://open.spotify.com/concert/" + spotifyWebId(c.id);
    async(Priority::High, life.ref(),
          [session = source::activeApi(), id = c.id] { return publicApi(session, {})->concertOffers(id); },
          [spotifyPage, anchor](Result<std::vector<spotify::Api::TicketOffer>> r) {
              if (!r || r->empty()) return openUrl(spotifyPage);
              if (r->size() == 1 || !ctx().window) return openUrl(r->front().url);
              std::vector<ui::MenuItem> items;
              for (const auto& o : *r) {
                  std::wstring label = toWide(o.provider.empty() ? o.url : o.provider);
                  items.push_back({label, "external-link", o.soldOut ? toUpperTr(tr(L"Tükendi")) : std::wstring(),
                                   [url = o.url] { openUrl(url); }});
              }
              items.push_back(ui::MenuItem::sep());
              items.push_back({tr(L"Spotify'da gör"), "spotify-link", L"", [spotifyPage] { openUrl(spotifyPage); }});
              ui::Menu::open(ctx().window, anchor, std::move(items));
          });
}

// ---- The artist page's concert rows ------------------------------------------------------------------------------------

// One concert: a date block (month over day) in a hairline square, the venue (or the bill's title) over "Cumartesi
// 21:00 · İstanbul", "YAKININDA" when it is in the user's cities, an outward arrow. Enter / a click opens the tickets.
class ConcertRow : public ui::Widget {
public:
    ConcertRow(const Concert& c, bool nearby) : concert_(c) {
        focusable = true;
        const Parts p = partsOf(c.startsAt);
        month_ = gfx::Text(p.m >= 1 && p.m <= 12 ? toUpperTr(i18n::monthAbbrev(p.m)) : std::wstring(), type::monoBadge);
        day_ = gfx::Text(p.d > 0 ? std::to_wstring(p.d) : std::wstring(), type::sectionTitle);
        title_ = gfx::Text(toWide(!c.venue.empty() ? c.venue : c.title), type::body);
        std::wstring sub = dayTimeLabel(c.startsAt);
        if (!c.city.empty()) sub += (sub.empty() ? L"" : L" · ") + toWide(c.city);
        if (!c.venue.empty() && !c.title.empty() && c.festival) sub += L" · " + toWide(c.title);
        sub_ = gfx::Text(sub, type::secondary);
        if (nearby) near_ = gfx::Text(toUpperTr(tr(L"Yakınında")), type::monoBadge);
        else if (c.festival) near_ = gfx::Text(toUpperTr(tr(L"Festival")), type::monoBadge);
        nearAccent_ = nearby;
        setTooltip(tr(L"Biletler"));
    }

    bool activatable() const override { return true; }
    bool onActivate() override {
        const Rect w = toWindow(rect());
        openConcert(concert_, {w.right() - 160, w.bottom() - 4});
        return true;
    }
    bool onMouseDown(const ui::MouseEvent& e) override {
        if (e.button != ui::MouseButton::Left) return false;
        press_.to(1, ui::motion::microMs(80));
        return true;
    }
    void onMouseUp(const ui::MouseEvent& e) override {
        press_.to(0, ui::motion::microMs(160));
        if (e.button == ui::MouseButton::Left && rect().contains(e.pos)) openConcert(concert_, e.windowPos);
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    LPCWSTR cursor() const override { return IDC_HAND; }
    float preferredHeight(float) override { return 64.f; }

    void paint(Canvas& c) override {
        const auto& col = colors();
        const Rect r = rect();
        const float h = std::max(hover_.value(), keyboardFocused() ? 1.f : 0.f);
        if (h > 0.001f) c.fillRounded(r, gfx::radii().surface, col.overlayHover.mulAlpha(h));
        const Rect box{r.x + 8, r.y + 8, 48, 48};
        c.strokeRounded(box.inset(0.5f), gfx::radii().art, Color::lerp(col.hairDefault, col.hairStrong, h));
        const float mw = std::ceil(month_.measure().w) + 1, dw = std::ceil(day_.measure().w) + 1;
        c.text(month_, {box.cx() - mw * 0.5f, box.y + 8, mw, 12}, accent().base, gfx::VAlign::Center);
        c.text(day_, {box.cx() - dw * 0.5f, box.y + 20, dw, 22}, col.fgPrimary, gfx::VAlign::Center);
        float right = r.right() - 12 - 14;
        c.icon("arrow-up-right", {right, r.cy() - 7, 14, 14}, Color::lerp(col.fgTertiary, col.fgSecondary, h));
        right -= 12;
        if (!near_.empty()) {
            const float bw = std::ceil(near_.measure().w) + 12;
            const Rect pill{right - bw, r.cy() - 8, bw, 16};
            if (nearAccent_) {
                c.fillRounded(pill, gfx::radii().badge, accent().base);
                c.text(near_, pill.inset(6, 0), accent().onAccent, gfx::VAlign::Center);
            } else {
                c.strokeRounded(pill.inset(0.5f), gfx::radii().badge, col.hairStrong);
                c.text(near_, pill.inset(6, 0), col.fgSecondary, gfx::VAlign::Center);
            }
            right -= bw + 12;
        }
        const float x = box.right() + 14, w = std::max(40.f, right - x);
        c.text(title_, {x, r.y + 12, w, 20}, col.fgPrimary, gfx::VAlign::Center);
        c.text(sub_, {x, r.y + 33, w, 18}, col.fgSecondary, gfx::VAlign::Center);
    }

private:
    Concert concert_;
    gfx::Text month_, day_, title_, sub_, near_;
    bool nearAccent_ = false;
    ui::Anim hover_, press_;
};

// The "Konserler" section: the header (how many in all; "Tümünü gör" opens Spotify's tour page when there are more
// than the rows) and the soonest concerts. Hidden until it has some.
class ConcertsSection : public ui::Column {
public:
    ConcertsSection() : ui::Column(0) { setVisible(false); }
    Lifetime life;

    void fill(const events::ArtistEntry& e) {
        clearChildren();
        std::vector<const Concert*> upcoming;
        const int64_t now = nowUnix();
        for (const auto& c : e.concerts)
            if (events::isoToUnix(c.startsAt) + 3 * 3600 >= now) upcoming.push_back(&c);
        if (upcoming.empty()) {
            setVisible(false);
            requestLayout();
            return;
        }
        const int total = std::max<int>(e.concertsTotal, static_cast<int>(upcoming.size()));
        const bool more = total > static_cast<int>(std::min(upcoming.size(), kPageConcerts));
        auto* head = add<SectionHeader>(tr(L"Konserler"), toUpperTr(i18n::plural(L"{} konser", total)),
                                        more ? tr(L"Tümünü gör") : std::wstring());
        if (more) head->onLink = [url = "https://open.spotify.com/artist/" + spotifyWebId(e.id) + "/concerts"] { openUrl(url); };
        const auto cities = activeCities();
        auto* list = add<ui::Column>(2.f);
        setSpacingBefore(list, 12);
        for (size_t i = 0; i < upcoming.size() && i < kPageConcerts; ++i)
            list->add<ConcertRow>(*upcoming[i], events::inCities(*upcoming[i], cities));
        auto* note = add<ui::Label>(toUpperTr(i18n::format(tr(L"Bilgiler: {}"), {L"Spotify"})), type::monoLabel, ui::Tone::Tertiary);
        setSpacingBefore(note, 10);
        setVisible(true);
        requestLayout();
        invalidate();
    }
};

} // namespace

// ---- Public -------------------------------------------------------------------------------------------------------------

void subscribeArtistEvents(Lifetime::Ref owner, std::function<void()> fn) {
    auto& l = svc().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    l.emplace_back(std::move(owner), std::move(fn));
}

void addNearbyConcertsShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow) {
    if (!enabled()) return;
    const auto list = events::nearby(svc().store, activeCities(), nowUnix(), 20);
    if (list.empty()) return;
    std::wstring meta;
    if (Settings::get().concertCities.empty() && !svc().store.autoCity.empty()) meta = toUpperTr(toWide(svc().store.autoCity));
    else meta = toUpperTr(toWide(Settings::get().concertCities));
    c->add<SectionHeader>(tr(L"Yakınındaki konserler"), meta);
    ui::Widget* row = makeRow ? makeRow(c) : nullptr;
    if (!row) return;
    for (const auto& n : list) {
        const Parts p = partsOf(n.concert.startsAt);
        std::wstring sub = dayTimeLabel(n.concert.startsAt);
        const std::string where = !n.concert.venue.empty() ? n.concert.venue : n.concert.city;
        if (!where.empty()) sub += (sub.empty() ? L"" : L" · ") + toWide(where);
        auto* card = row->add<MediaCard>(toWide(n.artistName), sub, n.images, MediaCard::Shape::Square, Placeholder::Artist);
        if (p.d > 0 && p.m >= 1 && p.m <= 12) card->setBadge(std::to_wstring(p.d) + L" " + toUpperTr(i18n::monthAbbrev(p.m)));
        const Concert concert = n.concert;
        card->onOpen = [concert, card] {
            const Rect w = card->toWindow(card->rect());
            openConcert(concert, {w.x + 12, w.bottom() - 8});
        };
        const std::string artistId = n.artistId;
        card->onContext = [artistId](gfx::Point at) {
            ui::Menu::open(ctx().window, at,
                           {{tr(L"Sanatçıya git"), "artist", L"", [artistId] { ctx().router->navigate({RouteKind::Artist, artistId}); }}});
        };
    }
}

void addUpcomingShelf(ui::Column* c, const std::function<ui::Widget*(ui::Column*)>& makeRow) {
    if (!enabled()) return;
    const int64_t now = nowUnix();
    const auto list = events::upcoming(svc().store, now, releases::localToday(), 20);
    if (list.empty()) return;
    c->add<SectionHeader>(tr(L"Yakında"), toUpperTr(tr(L"Duyurulan çıkışlar")));
    ui::Widget* row = makeRow ? makeRow(c) : nullptr;
    if (!row) return;
    for (const auto& u : list) {
        std::string artists;
        for (size_t i = 0; i < u.album.artists.size() && i < 2; ++i) artists += (i ? ", " : "") + u.album.artists[i].name;
        auto* card = row->add<MediaCard>(toWide(u.album.name), kindLabel(u.album) + L" · " + toWide(artists), u.album.images);
        const bool exact = u.at.size() >= 16;   // a time (Spotify): a countdown; a date: the date
        card->setBadge(toUpperTr(exact && u.when - now < 14 * 86400 ? countdownLabel(u.when - now) : dateLabel(u.at.substr(0, 10))));
        card->onOpen = openRelease(u.album);
    }
}

void addArtistConcerts(ui::Column* c, const ArtistPage& page) {
    if (!enabled()) return;
    auto* section = c->add<ConcertsSection>();
    const int64_t now = nowUnix();
    auto& s = svc();
    // A Spotify page: its overview has them (and refreshes the cache).
    if (page.artist.id.rfind("spotify:artist:", 0) == 0) {
        events::ArtistEntry e = events::entryFrom(page, now);
        section->fill(e);
        if (!s.demo) {
            applyEntry(std::move(e));
            notifyIfChanged();
        }
        return;
    }
    if (s.demo || page.artist.name.empty()) return;
    // Another catalog's artist: Spotify's overview of the same artist (its MusicBrainz link, else the exact name).
    std::string uri = page.spotifyId;
    if (uri.empty())
        if (auto it = s.store.spotifyIds.find(events::foldName(page.artist.name));
            it != s.store.spotifyIds.end() && now - it->second.second < events::kNameTtlSec) {
            if (it->second.first.empty()) return;   // asked before: Spotify doesn't have this artist
            uri = it->second.first;
        }
    if (!uri.empty())
        if (const auto* e = s.store.find(uri); e && now - e->fetchedAt < events::kEntryTtlSec) {
            section->fill(*e);
            return;
        }
    struct Out {
        events::ArtistEntry entry;
        NameIds learned;
    };
    async(Priority::Normal, section->life.ref(),
          [session = source::activeApi(), artist = ArtistRef{page.spotifyId.empty() ? page.artist.id : page.spotifyId, page.artist.name},
           known = s.store.spotifyIds, now] {
              Out o;
              spotify::Api* api = publicApi(session, {});
              const std::string uri = spotifyUriOf(api, artist, known, o.learned, now, {});
              if (uri.empty()) return o;
              o.entry = events::entryFrom(api->artistPage(uri), now);
              if (o.entry.id.empty()) o.entry.id = uri;
              return o;
          },
          [section](Result<Out> r) {
              if (!r) return;   // quietly: no section
              auto& s = svc();
              for (auto& [k, v] : r->learned) s.store.spotifyIds[k] = v;
              s.dirty = true;
              if (r->entry.id.empty()) return;
              section->fill(r->entry);
              applyEntry(r->entry);
              notifyIfChanged();
          });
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

void buildArtistEventsRows(ui::Column* c, const std::function<void()>& rebuild) {
    const auto& s = Settings::get();
    settingsSubheading(c, tr(L"Konserler"));   // its own group (the card's last one is Discord)
    settingsToggle(c, tr(L"Konserler ve yakında çıkacaklar"),
                   tr(L"En çok dinlediğin ve takip ettiğin sanatçıların konserleri ve duyurulan albümleri günde iki kez "
                      L"Spotify'ın herkese açık sanatçı sayfalarından denetlenir (Spotify hesabı gerekmez); Ana Sayfa'da "
                      L"ve sanatçı sayfalarında gösterilir. Spotify yalnızca hangi sanatçılara baktığını görür."),
                   s.artistEvents, [rebuild](bool on) {
                       Settings::get().artistEvents = on;
                       notifyIfChanged(true);
                       rebuild();
                   });
    if (!s.artistEvents) return;
    const std::string autoCity = svc().store.autoCity;
    auto* row = c->add<SettingRow>(
        tr(L"Konser şehirleri"),
        autoCity.empty() ? tr(L"\"Yakınındaki konserler\" bu şehirlerdeki konserleri gösterir; virgülle ayır. Boş bırakırsan "
                              L"Spotify'ın bağlantına göre tahmin ettiği şehir kullanılır.")
                         : i18n::format(tr(L"\"Yakınındaki konserler\" bu şehirlerdeki konserleri gösterir; virgülle ayır. "
                                           L"Boş bırakırsan Spotify'ın bağlantına göre tahmin ettiği şehir kullanılır (şu "
                                           L"an: {})."),
                                        {toWide(autoCity)}));
    auto* box = row->control<ui::TextBox>(320.f, ui::TextBox::Look::Field, tr(L"İstanbul, İzmir"));
    box->setText(toWide(s.concertCities));
    auto apply = [](const std::wstring& v) {
        auto& st = Settings::get();
        const std::string text = toUtf8(v);
        if (st.concertCities == text) return;
        st.concertCities = text;
        st.markDirty();
    };
    box->onChange = apply;
    box->onSubmit = [apply](const std::wstring& v) {
        apply(v);
        notifyIfChanged();
        toast(tr(L"Konser şehirleri kaydedildi"));
    };
}

void initArtistEvents() {
    auto& s = svc();
    // Dev: SHADETUBE_SPOTIFY_DEMO's artist-events.json stands in for the cache (never scanned, never saved).
    if (const auto demo = socialDemoDir(); !demo.empty())
        if (auto store = events::load(demo / L"artist-events.json"); !store.artists.empty() || !store.mbUpcoming.empty()) {
            s.store = std::move(store);
            s.demo = true;
        }
    if (!s.demo) s.store = events::load(storeFile());
    s.readyAt = steadyMs() + kStartDelayMs;
    s.signature = shelfSignature();
    s.cities = Settings::get().concertCities;
    s.signedAt = nowUnix();
    // Every ~2 s: a scan when one is due (cheap otherwise); once a minute (or when the cities changed) whether the
    // shelves changed (a concert that began drops off).
    ctx().housekeepingHooks.push_back([] {
        auto& s = svc();
        scan();
        if (Settings::get().concertCities != s.cities || nowUnix() - s.signedAt >= 60) notifyIfChanged();
    });
    ctx().persistHooks.push_back([] {
        auto& s = svc();
        if (s.cancel) s.cancel->cancel();
        s.life.renew();
        if (s.dirty && !s.demo) events::save(s.store, storeFile());
        s.dirty = false;
    });
}

} // namespace st::app
