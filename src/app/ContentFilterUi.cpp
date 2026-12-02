// İçerik filtreleri, the app side (see ContentFilterUi.h).
#include "app/ContentFilterUi.h"

#include "app/AppContext.h"
#include "app/ContentFilter.h"
#include "app/GenreLookup.h"
#include "app/Radio.h"
#include "app/SettingsWidgets.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "ui/Window.h"

#include <chrono>

namespace st::app {

namespace filters {

namespace {

constexpr int64_t kFirstCheckMs = 30'000;        // after start: the network is busy with the first page
constexpr int64_t kCheckEveryMs = 10 * 60'000;   // then: is the copy a week old?

struct UiState {
    Lifetime life;            // renewed when the AI filter goes off (a load / fetch in flight is dropped)
    bool metaRead = false;    // the cache's meta was read (status for Ayarlar)
    bool loading = false;     // the cached list is being read
    bool loaded = false;      // ... and was (or there is none): the list in use is the newest we have
    bool fetching = false;
    bool fetchAfterLoad = false, manualAfterLoad = false;
    AiListMeta meta;          // of the copy in use (or the cached copy while none is)
    int64_t nextCheckMs = 0;  // steadyMs() of the next refresh check
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
};

UiState& ui() {
    static UiState s;
    return s;
}

std::filesystem::path cacheDir() { return paths::cacheDir() / L"content-filters"; }

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void notifyStatus() {
    auto& l = ui().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    const auto copy = l;
    for (const auto& [ref, fn] : copy)
        if (!ref.expired() && fn) fn();
}

bool aiOn() { return policy().ai != AiMode::Off; }

void fetch(bool manual) {
    auto& s = ui();
    if (s.fetching) return;
    s.fetching = true;
    notifyStatus();
    const AiListMeta current = s.meta;
    const auto inUse = aiList();
    const size_t entries = inUse ? inUse->entries : 0;
    async(Priority::Low, s.life.ref(),
          [current, entries] {
              FetchResult r = fetchAiList(current, entries, unixNow());
              if (r.kind == FetchResult::Kind::Updated && !saveAiListText(cacheDir(), r.text))
                  ST_LOG_WARN("filters", "could not write the AI list's cache");
              saveAiListMeta(cacheDir(), r.meta);
              r.text.clear();
              r.text.shrink_to_fit();
              return r;
          },
          [manual](Result<FetchResult> r) {
              auto& s = ui();
              s.fetching = false;
              s.nextCheckMs = steadyMs() + kCheckEveryMs;
              if (!r) {
                  s.meta.checkedAt = unixNow();
                  s.meta.error = r.errorMessage();
              } else {
                  s.meta = r->meta;
                  if (r->kind == FetchResult::Kind::Updated && aiOn()) setAiList(r->list);
              }
              notifyStatus();
              if (!manual) return;
              if (r && r->kind != FetchResult::Kind::Failed)
                  toast(i18n::format(tr(L"Yapay zekâ listesi güncel: {}"), {i18n::plural(L"{} sanatçı", static_cast<int64_t>(s.meta.entries))}));
              else
                  toast(tr(L"Yapay zekâ listesi indirilemedi. Elindeki kopya kullanılmaya devam ediyor."), true);
          });
}

// The cached copy (only the meta when the AI filter is off): read on a worker.
void loadCache() {
    auto& s = ui();
    if (s.loading) return;
    s.loading = true;
    const bool withList = aiOn();
    struct Out {
        AiListMeta meta;
        std::shared_ptr<const AiList> list;
    };
    async(Priority::Low, s.life.ref(),
          [withList] {
              Out o;
              o.meta = loadAiListMeta(cacheDir());
              if (withList)
                  if (auto text = loadAiListText(cacheDir()); text && !text->empty()) {
                      auto l = std::make_shared<AiList>(parseAiList(*text));
                      if (l->entries > 0) o.list = std::move(l);
                  }
              return o;
          },
          [withList](Result<Out> r) {
              auto& s = ui();
              s.loading = false;
              s.metaRead = true;
              if (r) {
                  // A fetch that finished meanwhile is newer than the file read before it.
                  if (r->meta.fetchedAt >= s.meta.fetchedAt) s.meta = r->meta;
                  if (withList && aiOn() && r->list && !aiList()) {
                      ST_LOG_INFO("filters", "AI list: {} entries from the cache ({})", r->list->entries, s.meta.source);
                      setAiList(r->list);
                  }
              }
              s.loaded = withList && aiOn();
              if (aiOn() && !s.loaded) {   // the filter went on while only the meta was read: the list now
                  loadCache();
                  return;
              }
              const bool manual = s.manualAfterLoad;
              const bool due = s.fetchAfterLoad && refreshDue(s.meta, unixNow());
              s.fetchAfterLoad = s.manualAfterLoad = false;
              notifyStatus();
              if (manual || (due && aiOn())) fetch(manual);
          });
}

// The AI filter's state changed: hold the list while it is on, drop it when it is off.
void syncList() {
    auto& s = ui();
    if (aiOn()) {
        if (!s.loaded && !s.loading) loadCache();
        return;
    }
    if (aiList() || s.loading || s.fetching) {
        s.life.renew();   // a read / fetch in flight is dropped (a fetch's files are still written)
        s.loading = s.fetching = false;
        s.loaded = false;
        setAiList(nullptr);
        notifyStatus();
    }
}

void housekeeping() {
    auto& s = ui();
    if (!aiOn() || s.fetching || s.loading || steadyMs() < s.nextCheckMs) return;
    s.nextCheckMs = steadyMs() + kCheckEveryMs;
    if (refreshDue(s.meta, unixNow())) fetch(false);
}

void toggleAi(const catalog::ArtistRef& a) {
    const AiVerdict v = aiVerdict(a);
    const bool listed = listVerdict(a) != AiVerdict::No;   // the list names it (or its name)
    const bool nowAi = certain(v) || v == AiVerdict::Name;
    // Back to the list's word when it agrees with the user, else the user's own mark.
    if (nowAi) setCorrection(a, listed ? std::optional<bool>(false) : std::nullopt);
    else setCorrection(a, listed ? std::nullopt : std::optional<bool>(true));
    const std::wstring name = toWide(a.name);
    toast(i18n::format(nowAi ? tr(L"\"{}\" artık yapay zekâ sayılmıyor") : tr(L"\"{}\" yapay zekâ olarak işaretlendi"), {name}));
}

bool aiForMenu(const catalog::ArtistRef& a) {
    const AiVerdict v = aiVerdict(a);
    return certain(v) || v == AiVerdict::Name;
}

} // namespace

void applySettings() {
    const auto& st = Settings::get();
    setPolicy({aiModeFrom(st.aiFilter), st.skipExplicit});
    syncList();
    if (aiOn() && ui().loaded && !ui().fetching && refreshDue(ui().meta, unixNow())) fetch(false);
    else if (aiOn() && ui().loading) ui().fetchAfterLoad = true;
}

ListStatus listStatus() {
    const auto& s = ui();
    ListStatus st;
    const auto l = aiList();
    st.entries = l ? l->entries : s.meta.entries;
    st.fetchedAt = s.meta.fetchedAt;
    st.source = s.meta.source;
    st.error = s.meta.error;
    st.busy = s.fetching;
    return st;
}

void refreshNow() {
    auto& s = ui();
    if (s.fetching) return;
    if (aiOn() && !s.loaded) {   // the cached copy first (the fetch sends its ETag)
        s.manualAfterLoad = true;
        if (!s.loading) loadCache();
        return;
    }
    fetch(true);
}

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { ui().listeners.emplace_back(std::move(owner), std::move(fn)); }

void addAiMenuItems(std::vector<ui::MenuItem>& items, const std::vector<catalog::ArtistRef>& credits) {
    if (!aiOn()) return;
    std::vector<catalog::ArtistRef> named;
    for (const auto& a : credits)
        if (!a.name.empty()) named.push_back(a);
    if (named.empty()) return;
    if (named.size() == 1) {
        const auto a = named[0];
        const bool ai = aiForMenu(a);
        items.push_back({ai ? tr(L"Yapay zekâ değil") : tr(L"Yapay zekâ olarak işaretle"), ai ? "check" : "sparkle", L"",
                         [a] { toggleAi(a); }});
        return;
    }
    ui::MenuItem sub{tr(L"Yapay zekâ olarak işaretle…"), "sparkle", L"", {}};
    sub.submenu = [named] {
        std::vector<ui::MenuItem> out;
        for (const auto& a : named) {
            ui::MenuItem it{toWide(a.name), "artist", L"", [a] { toggleAi(a); }};
            it.checked = aiForMenu(a);   // checked = counted as AI; picking it toggles
            out.push_back(std::move(it));
        }
        return out;
    };
    items.push_back(std::move(sub));
}

} // namespace filters

// ---- Ayarlar › İçerik filtreleri ---------------------------------------------------------------------------------------

namespace {

// The AI list's status line: "11.160 sanatçı · 2 gün önce güncellendi · CennoxX/spotify-ai-blocker".
std::wstring listStatusText() {
    const auto s = filters::listStatus();
    if (s.busy) return tr(L"Güncelleniyor…");
    std::wstring out;
    if (s.entries > 0) {
        out = i18n::plural(L"{} sanatçı", static_cast<int64_t>(s.entries));
        if (s.fetchedAt > 0) out += L" · " + i18n::format(tr(L"{} güncellendi"), {relativeTime(s.fetchedAt)});
        if (!s.source.empty()) out += L" · " + toWide(s.source);
    } else {
        out = filters::policy().ai == filters::AiMode::Off ? tr(L"Henüz indirilmedi. Filtre açılınca indirilir.")
                                                           : tr(L"Henüz indirilmedi.");
    }
    if (!s.error.empty()) out += L"\n" + i18n::format(tr(L"Son deneme başarısız: {}"), {toWide(s.error)});
    return out;
}

// The status row: rebuilt (the page's rebuild) when the status changes while it is shown.
class AiListRow : public SettingRow {
public:
    AiListRow(const std::function<void()>& rebuild)
        : SettingRow(tr(L"Yapay zekâ sanatçı listesi"),
                     listStatusText() + L"\n" +
                         tr(L"Topluluğun listesi: CennoxX/spotify-ai-blocker (MIT). Kaynakları: loved.music "
                            L"(https://loved.music, CC BY 4.0), Zoundhub (CC BY 4.0), eye-wave/spotify-ai-blocklist (GPL-3.0). "
                            L"Haftada bir güncellenir; çevrimdışıyken son kopya kullanılır.")) {
        auto* b = control<ui::Button>(140.f, ui::ButtonKind::Secondary, tr(L"Şimdi güncelle"));
        b->setEnabled(!filters::listStatus().busy);
        b->onClick = [] { filters::refreshNow(); };
        filters::subscribe(life_.ref(), [rebuild] { rebuild(); });
    }

private:
    Lifetime life_;
};

} // namespace

void buildContentFilterRows(ui::Column* c, const std::function<void()>& rebuild) {
    auto& st = Settings::get();
    // Yapay zekâ ile üretilmiş müzik: Kapalı / İşaretle / Gizle.
    auto* ai = c->add<SettingRow>(
        tr(L"Yapay zekâ ile üretilmiş müzik"),
        tr(L"Açıkken topluluk listesindeki yapay zekâ sanatçıları radyoda, sonsuz çalmada, akıllı karıştırmada, önerilerde, "
           L"Senin için listelerinde, Ana Sayfa raflarında ve yeni çıkanlarda yer almaz. İşaretle: şarkılarda, aramada ve "
           L"sanatçı sayfasında \"AI\" etiketi. Gizle: aramada ve sanatçı sayfalarında hiç görünmez. Kendi listelerin olduğu "
           L"gibi kalır."));
    const int aiSel = st.aiFilter == "mark" ? 1 : st.aiFilter == "hide" ? 2 : 0;
    auto* seg = ai->control<Segmented>(240.f, std::vector<std::wstring>{tr(L"Kapalı"), tr(L"İşaretle"), tr(L"Gizle")}, aiSel);
    seg->onChange = [rebuild](int i) {
        auto& s = Settings::get();
        const std::string before = s.aiFilter;
        s.aiFilter = filters::aiModeName(i == 1 ? filters::AiMode::Mark : i == 2 ? filters::AiMode::Hide : filters::AiMode::Off);
        s.markDirty();
        filters::applySettings();
        if ((before == "off") != (s.aiFilter == "off")) rebuild();   // the status row's wording
    };
    c->add<AiListRow>(rebuild);
    // The user's corrections ("Yapay zekâ değil" / "Yapay zekâ olarak işaretle"), newest first.
    if (const auto& corr = filters::corrections(); !corr.empty()) {
        settingsSubheading(c, tr(L"Düzeltmelerin"));
        for (const auto& k : corr) {
            std::wstring desc = k.ai ? tr(L"Yapay zekâ olarak işaretlendi") : tr(L"Yapay zekâ değil");
            if (const std::wstring rel = relativeTime(k.at); !rel.empty()) desc += L" · " + rel;
            auto* row = c->add<SettingRow>(toWide(k.name), desc);
            auto* b = row->control<ui::Button>(96.f, ui::ButtonKind::Secondary, tr(L"Kaldır"));
            b->onClick = [k, rebuild] {
                filters::setCorrection({k.id, k.name}, std::nullopt);
                rebuild();
            };
        }
        c->add<Spacer>(8.f);
    }
    // Müstehcen içerik: İzin ver / Atla.
    auto* ex = c->add<SettingRow>(
        tr(L"Müstehcen içerik"),
        tr(L"Atla: Spotify ve YouTube Music'in müstehcen (E) olarak işaretlediği şarkılar soluk görünür; sırada, radyoda, "
           L"sonsuz çalmada ve önerilerde atlanır. Listede tıkladığın şarkı yine çalar. MusicBrainz ve yerel dosyalar bu "
           L"bilgiyi vermez: onlar her zaman çalar."));
    auto* exSeg = ex->control<Segmented>(200.f, std::vector<std::wstring>{tr(L"İzin ver"), tr(L"Atla")}, st.skipExplicit ? 1 : 0);
    exSeg->onChange = [](int i) {
        auto& s = Settings::get();
        s.skipExplicit = i == 1;
        s.markDirty();
        filters::applySettings();
    };
    // Türler: where the genre chips, "tür:" and the rule lists' Tür field get their data.
    genrelookup::buildSettingsRows(c, rebuild);
}

void initContentFilters() {
    const auto& st = Settings::get();
    filters::setPolicy({filters::aiModeFrom(st.aiFilter), st.skipExplicit});
    filters::loadCache();   // the list while the AI filter is on, else only its meta (the status in Ayarlar)
    filters::ui().nextCheckMs = steadyMs() + filters::kFirstCheckMs;   // a refresh, when due, waits for the first page
    ctx().housekeepingHooks.push_back([] { filters::housekeeping(); });
    // Any change: the player re-picks its prepared next song, rows repaint their badges / dimming, endless playback
    // looks at the queue again (skipping explicit songs may leave it low).
    filters::onChanged([] {
        if (auto* p = ctx().player) p->skipRulesChanged();
        if (auto* w = ctx().window) w->invalidate();
        endlessCheck();
    });
    // Exit (or a logoff): work in flight is dropped; should the app go on (WM_ENDSESSION without an end), it starts again.
    ctx().persistHooks.push_back([] {
        auto& s = filters::ui();
        s.life.renew();
        if (s.loading) s.loaded = false;
        s.loading = s.fetching = false;
    });
    genrelookup::init();
}

} // namespace st::app
