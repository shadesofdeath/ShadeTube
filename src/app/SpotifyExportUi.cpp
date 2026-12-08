// "Spotify kitaplığını içe aktar…": the picker, the summary, the matching behind a progress dialog and the library
// writes (see app/SpotifyExport.h).
#include "app/SpotifyExport.h"

#include "app/AppContext.h"
#include "app/CatalogMatch.h"
#include "app/Router.h"
#include "app/Source.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "musicbrainz/MusicBrainz.h"
#include "ui/Popups.h"
#include "ui/Window.h"
#include "ytmusic/YtMusic.h"

#include <YoutubeExplode/Exceptions.hpp>

#ifdef _WIN32
#include <knownfolders.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#else
#include "app/WinCompat_linux.h"
#include "ui/FileDialog.h"
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <memory>

namespace st::app::spotify_export {

namespace fs = std::filesystem;
using CT = YoutubeExplode::CancellationToken;
using OperationCanceled = YoutubeExplode::Exceptions::OperationCanceledException;
#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif

namespace {

constexpr const char* kTag = "spotify-export";
// Albums and artists looked up per import. MusicBrainz allows one request a second: fewer there.
constexpr size_t kMaxLookupsYtm = 1000, kMaxLookupsMb = 150;

Lifetime g_life;   // work of this module dies with the app

struct Job;
std::weak_ptr<Job> g_job;   // the import running now (one at a time)

catmatch::Catalog activeCatalog() {
    return source::active() == source::Catalog::YouTubeMusic ? catmatch::Catalog::YouTubeMusic : catmatch::Catalog::MusicBrainz;
}

// The export's files: my_spotify_data.zip, or its .json files (multi-select). Modal: call it posted.
std::vector<fs::path> pickFiles() {
    const std::wstring title = tr(L"Spotify verilerini seç"), kind = tr(L"Spotify verileri (ZIP, JSON)");
    std::vector<fs::path> files;
#ifndef _WIN32
    ui::filedialog::Options o;
    o.title = title;
    o.acceptLabel = tr(L"İçe aktar");
    o.filters = {{kind, {L"*.zip", L"*.json"}}, {tr(L"Tüm dosyalar"), {L"*"}}};
    files = ui::filedialog::open(ctx().window, o, true);
#else
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return files;
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const std::wstring all = tr(L"Tüm dosyalar");
    const COMDLG_FILTERSPEC types[] = {{kind.c_str(), L"*.zip;*.json"}, {all.c_str(), L"*.*"}};
    dlg->SetFileTypes(2, types);
    dlg->SetTitle(title.c_str());
    dlg->SetOkButtonLabel(tr(L"İçe aktar"));
    ComPtr<IShellItem> downloads;   // first time: start in İndirilenler (later Windows remembers the last folder)
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&downloads))))
        dlg->SetDefaultFolder(downloads.Get());
    if (dlg->Show(ctx().window ? ctx().window->hwnd() : nullptr) != S_OK) return files;
    ComPtr<IShellItemArray> items;
    DWORD n = 0;
    if (FAILED(dlg->GetResults(&items)) || FAILED(items->GetCount(&n))) return files;
    for (DWORD i = 0; i < n; ++i) {
        ComPtr<IShellItem> item;
        PWSTR path = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
            files.emplace_back(path);
            CoTaskMemFree(path);
        }
    }
#endif
    return files;
}

// A running import, shared by the worker and the progress dialog.
struct Job {
    YoutubeExplode::CancellationTokenSource cts;
    std::wstring catalog;
    std::atomic<int> phase{0};   // 0 songs, 1 albums, 2 artists
    std::atomic<int> total{0}, done{0};
    std::atomic<bool> finished{false};
    catmatch::Counters counters;
    ui::Dialog* dialog = nullptr;   // UI thread; null once it closed
    bool cancelled = false;         // UI thread: "Vazgeç" / Escape
};

// What the worker found, for the UI thread to write into the library.
struct Outcome {
    std::vector<catalog::Track> songs;   // parallel to distinctSongs()
    std::vector<char> found;
    std::vector<size_t> liked;
    std::vector<std::vector<size_t>> playlists;
    std::vector<catalog::Album> albums;
    std::vector<catalog::Artist> artists;
    int albumsMissed = 0, artistsMissed = 0;
    bool interrupted = false;
};

// The progress dialog's content: the step, done / all and a 2 px progress line (as the playlist imports show it).
class ProgressView : public ui::Widget {
public:
    explicit ProgressView(std::shared_ptr<Job> job)
        : job_(std::move(job)), text_({}, gfx::type::body), count_({}, gfx::type::monoMeta), detail_({}, gfx::type::caption) {
        hitTestVisible = false;
    }
    // Gone with its dialog: after a close, or when the app quits with the import still running.
    ~ProgressView() override {
        job_->dialog = nullptr;
        if (!job_->finished) {
            job_->cancelled = true;
            job_->cts.cancel();
        }
    }
    float preferredHeight(float) override { return 58; }
    void paint(gfx::Canvas& c) override {
        const gfx::Rect r = rect();
        const auto& col = gfx::colors();
        const auto& j = *job_;
        const int phase = j.phase;
        const int total = std::max(1, j.total.load());
        const int done = std::min(phase == 0 ? j.counters.done.load() : j.done.load(), total);
        text_.setText(phase == 0   ? i18n::format(tr(L"Şarkılar {} kataloğunda eşleştiriliyor…"), {j.catalog})
                      : phase == 1 ? tr(L"Albümler aranıyor…")
                                   : tr(L"Sanatçılar aranıyor…"));
        count_.setText(std::to_wstring(done) + L" / " + std::to_wstring(total));
        detail_.setText(phase == 0 ? i18n::plural(L"{} şarkı eşleşti", j.counters.found.load()) : std::wstring{});
        const float f = std::min(1.f, static_cast<float>(done) / static_cast<float>(total));
        const float cw = std::ceil(count_.measure().w);
        c.text(text_, {r.x, r.y, std::max(0.f, r.w - cw - 16), 22}, col.fgPrimary, gfx::VAlign::Center);
        c.text(count_, {r.right() - cw, r.y, cw, 22}, col.fgTertiary, gfx::VAlign::Center);
        c.text(detail_, {r.x, r.y + 24, r.w, 18}, col.fgSecondary, gfx::VAlign::Center);
        const gfx::Rect track{r.x, r.bottom() - 4, r.w, 2};
        c.fillRect(track, col.hairSubtle);
        c.fillRect({track.x, track.y, std::round(track.w * f), track.h}, gfx::accent().base);
        if (!j.finished)
            if (auto* w = window()) w->invalidateAfter(150);
    }

private:
    std::shared_ptr<Job> job_;
    gfx::Text text_, count_, detail_;
};

// The catalog's album for one of the export's (title + artist, scored as the playlist imports score them).
std::optional<catalog::Album> findAlbum(const Album& a, catmatch::Catalog catalog, const CT& ct) {
    const std::string query = a.title + " " + a.artist;
    const auto albums = catalog == catmatch::Catalog::YouTubeMusic ? ytm::searchKind(query, ytm::SearchKind::Albums, ct).albums
                                                                    : mb::searchAlbums(query, 10, ct);
    const catalog::Album* best = nullptr;
    double top = catmatch::kAccept - 1;
    for (const auto& c : albums) {
        const double s = catmatch::albumScore(a.title, a.artist, c);
        if (!c.id.empty() && s > top) {
            top = s;
            best = &c;
        }
    }
    return best ? std::optional<catalog::Album>(*best) : std::nullopt;
}

// The catalog's artist of that name: the first result whose name has the same words.
std::optional<catalog::Artist> findArtist(const Artist& a, catmatch::Catalog catalog, const CT& ct) {
    const auto artists = catalog == catmatch::Catalog::YouTubeMusic ? ytm::searchKind(a.name, ytm::SearchKind::Artists, ct).artists
                                                                      : mb::searchArtists(a.name, 5, ct);
    const auto want = catmatch::words(a.name);
    for (const auto& c : artists)
        if (!c.id.empty() && catmatch::words(c.name) == want) return c;
    return std::nullopt;
}

// Worker thread: songs, then albums and artists (each lookup that fails is left out; the rest goes on).
Outcome match(const Library& lib, catmatch::Catalog catalog, Job& job) {
    const CT ct = job.cts.token();
    Outcome out;
    const auto songs = distinctSongs(lib, out.liked, out.playlists);
    job.total = static_cast<int>(songs.size());
    auto results = catmatch::matchAll(songs, catalog, job.counters, ct, &out.interrupted);
    for (auto& r : results) {
        out.found.push_back(r.found ? 1 : 0);
        out.songs.push_back(std::move(r.track));
    }
    const size_t cap = catalog == catmatch::Catalog::YouTubeMusic ? kMaxLookupsYtm : kMaxLookupsMb;
    auto lookups = [&](auto& items, auto find, auto& into, int& missed, int phase) {
        job.phase = phase;
        job.done = 0;
        const size_t n = std::min(items.size(), cap);
        job.total = static_cast<int>(n);
        missed = static_cast<int>(items.size() - n);
        for (size_t i = 0; i < n; ++i) {
            if (ct.isCancellationRequested()) throw OperationCanceled();
            try {
                if (auto hit = find(items[i], catalog, ct)) into.push_back(std::move(*hit));
                else ++missed;
            } catch (const OperationCanceled&) {
                throw;
            } catch (const std::exception& e) {
                if (ct.isCancellationRequested()) throw OperationCanceled();
                ++missed;
                ST_LOG_WARN(kTag, "lookup failed: {}", e.what());
            }
            ++job.done;
        }
    };
    lookups(lib.albums, findAlbum, out.albums, out.albumsMissed, 1);
    lookups(lib.artists, findArtist, out.artists, out.artistsMissed, 2);
    return out;
}

struct Written {
    int liked = 0, playlistsNew = 0, playlistsUpdated = 0, playlistSongs = 0, albums = 0, artists = 0;
};

// UI thread: the matched songs into the library.
Written write(const Library& lib, const Outcome& o) {
    Written w;
    auto& library = ctx().library;
    std::vector<catalog::Track> liked;
    for (size_t i : o.liked) liked.push_back(o.songs[i]);
    w.liked = library.likeAll(liked);
    for (size_t p = 0; p < lib.playlists.size(); ++p) {
        const auto& src = lib.playlists[p];
        const std::wstring name = src.name.empty() ? tr(L"Adsız çalma listesi") : toWide(src.name);
        std::string id;
        for (const auto& existing : library.playlists())
            if (toWide(existing.name) == name) id = existing.id;
        std::vector<catalog::Track> tracks;
        for (size_t i : o.playlists[p]) tracks.push_back(o.songs[i]);
        const bool fresh = id.empty();
        if (fresh) {
            id = library.createPlaylist(name);
            if (!src.description.empty()) library.setPlaylistDescription(id, toWide(src.description));
            ++w.playlistsNew;
        }
        const int added = library.addToPlaylist(id, tracks);
        if (added > 0 && !fresh) ++w.playlistsUpdated;
        w.playlistSongs += added;
    }
    w.albums = library.saveAlbums(o.albums);
    w.artists = library.followArtists(o.artists);
    library.notify();
    return w;
}

void showResult(const Written& w, const Outcome& o) {
    const int notFound = static_cast<int>(std::count(o.found.begin(), o.found.end(), 0));
    std::wstring body;
    auto line = [&body](const std::wstring& s) {
        if (!body.empty()) body += L"\n";
        body += s;
    };
    line(i18n::plural(L"{} beğenilen şarkı eklendi", w.liked));
    line(i18n::plural(L"{} çalma listesi oluşturuldu", w.playlistsNew) + L" · " + i18n::plural(L"{} şarkı listelere eklendi", w.playlistSongs));
    line(i18n::plural(L"{} albüm kitaplığa eklendi", w.albums) + L" · " + i18n::plural(L"{} sanatçı takip ediliyor", w.artists));
    if (notFound > 0)
        line(i18n::plural(L"{} şarkı katalogda bulunamadı; adıyla eklendi, çalınca YouTube'da aranır.", notFound));
    if (o.albumsMissed + o.artistsMissed > 0)
        line(i18n::plural(L"{} albüm ya da sanatçı katalogda bulunamadı.", o.albumsMissed + o.artistsMissed));
    if (o.interrupted) line(tr(L"Katalog bir süre yanıt vermedi; kalan şarkılar adlarıyla eklendi."));
    auto* d = ui::Dialog::open(ctx().window, tr(L"Spotify kitaplığın içe aktarıldı"), body, 520);
    if (!d) return;
    d->addButton(tr(L"Kapat"), ui::ButtonKind::Ghost, {});
    d->addButton(tr(L"Kitaplığa git"), ui::ButtonKind::Primary, [] {
        if (ctx().router) ctx().router->navigate({RouteKind::Library});
    });
}

void run(std::shared_ptr<const Library> lib) {
    if (!g_job.expired()) return;   // one at a time (its dialog is on screen)
    auto job = std::make_shared<Job>();
    g_job = job;
    const catmatch::Catalog catalog = activeCatalog();
    job->catalog = catmatch::catalogName(catalog);
    auto* d = ui::Dialog::open(ctx().window, tr(L"Spotify kitaplığı içe aktarılıyor"), {}, 520);
    if (!d) return;
    job->dialog = d;
    d->body()->add<ProgressView>(job);
    d->addButton(tr(L"Vazgeç"), ui::ButtonKind::Ghost, {});
    d->onClosed = [job] {
        job->dialog = nullptr;
        if (!job->finished) {
            job->cancelled = true;
            job->cts.cancel();
            ST_LOG_INFO(kTag, "import cancelled");
        }
    };
    // Quitting stops the matching (its worker uses the catalogs App tears down next; App waits for the pool).
    static const bool hooked = [] {
        ctx().persistHooks.push_back([] {
            if (const auto j = g_job.lock()) j->cts.cancel();
            g_life.renew();
        });
        return true;
    }();
    (void)hooked;
    async(
        Priority::High, g_life.ref(), [lib, catalog, job] { return match(*lib, catalog, *job); },
        [lib, job](Result<Outcome> r) {
            job->finished = true;
            if (job->dialog) job->dialog->close();
            if (job->cancelled) return;
            if (!r) {
                ST_LOG_WARN(kTag, "import failed: {}", r.errorMessage());
                toast(tr(L"Spotify kitaplığı içe aktarılamadı"), true);
                return;
            }
            const Written w = write(*lib, *r);
            ST_LOG_INFO(kTag, "written: {} liked, {} new playlist(s), {} playlist song(s), {} album(s), {} artist(s)", w.liked,
                        w.playlistsNew, w.playlistSongs, w.albums, w.artists);
            showResult(w, *r);
        });
}

// What the export holds, before anything is matched or written.
void showSummary(std::shared_ptr<const Library> lib) {
    std::wstring body = i18n::plural(L"{} beğenilen şarkı", static_cast<int>(lib->liked.size())) + L"\n" +
                        i18n::plural(L"{} çalma listesi", static_cast<int>(lib->playlists.size())) + L" (" +
                        i18n::plural(L"{} şarkı", lib->playlistSongs()) + L")\n" +
                        i18n::plural(L"{} albüm", static_cast<int>(lib->albums.size())) + L" · " +
                        i18n::plural(L"{} sanatçı", static_cast<int>(lib->artists.size())) + L"\n\n" +
                        i18n::format(tr(L"Şarkılar {} kataloğunda eşleştirilir; bulunamayanlar adlarıyla eklenir. "
                                        L"Kitaplığındakiler ikinci kez eklenmez."),
                                     {catmatch::catalogName(activeCatalog())});
    auto* d = ui::Dialog::open(ctx().window, tr(L"Spotify kitaplığını içe aktar"), body, 520);
    if (!d) return;
    d->addButton(tr(L"Vazgeç"), ui::ButtonKind::Ghost, {});
    d->addButton(tr(L"İçe aktar"), ui::ButtonKind::Primary, [lib] { Dispatcher::post([lib] { run(lib); }); });
}

} // namespace

void openImport() {
    Dispatcher::post([] {
        if (auto files = pickFiles(); !files.empty()) importFiles(std::move(files));
    });
}

void importFiles(std::vector<fs::path> files) {
    async(
        Priority::High, g_life.ref(), [files = std::move(files)] { return std::make_shared<const Library>(read(files)); },
        [](Result<std::shared_ptr<const Library>> r) {
            if (!r || (*r)->empty()) {
                if (!r) ST_LOG_WARN(kTag, "not read: {}", r.errorMessage());
                toast(tr(L"Bu dosyalarda Spotify kitaplığı yok. Spotify'ın \"Hesap verileri\" dosyasını (my_spotify_data.zip) seç."),
                      true);
                return;
            }
            showSummary(*r);
        });
}

} // namespace st::app::spotify_export
