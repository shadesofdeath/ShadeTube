// Sesli kitaplar: free public-domain audiobooks read by LibriVox's volunteers (app/Audiobooks) — the pages, the book
// cover drawn in the app's style, the pieces other screens use (AudiobookUi.h) and the wiring (where each book is).
//
// Its own entry in the sidebar's "Daha fazla" group, after Podcastler: like Radyo and Podcastler, a listening domain of
// its own with its own search, browse, library and detail pages (PageTabs are views of one collection, not services).
//
// Routes (Route{RouteKind::Audiobooks, id}): "" = the page (search, continue listening, the library, the most popular
// and the newest books in the browse language, genres); "search:<text>" = it with that search; "popular" / "recent" =
// all of those, paged; "genre:<LibriVox genre>" = a genre's books, paged; "library" = the books added; "book:<id>" = a
// book (cover, title, author, readers, length, description, its sections).
//
// Playback: a book's sections are the episodes of its feed (app/Podcasts): the podcast pipeline streams them (or plays
// the download), resumes each, keeps the podcast speed and stays out of the music statistics. A book plays in reading
// order from where its listener is (the section heard last; the next one after a finished section), shuffle or not.
#include "app/AudiobookUi.h"

#include "app/Audiobooks.h"
#include "app/BrowseWidgets.h"
#include "app/CollapsingHeader.h"
#include "app/PageWidgets.h"
#include "app/Pages.h"
#include "app/PodcastUi.h"
#include "app/SystemOpen.h"
#include "app/Updater.h"
#include "player/Player.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Micro.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#ifndef _WIN32
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <memory>
#include <optional>
#include <unordered_map>

namespace st::app {

using gfx::accent;
using gfx::colors;
using podcast::Episode;
using ui::Button;
using ui::ButtonKind;
using CancelSource = YoutubeExplode::CancellationTokenSource;
namespace ab = audiobook;
namespace fs = std::filesystem;
namespace type = gfx::type;

namespace {

bool isCurrent(const std::string& id) {
    const auto* t = ctx().player ? ctx().player->current() : nullptr;
    return t && t->id == id;
}

bool isPlayingNow(const std::string& id) { return isCurrent(id) && ctx().player->isPlaying(); }

// "18:52", "1:02:03"
std::wstring clockText(int64_t ms) {
    const int64_t s = std::max<int64_t>(0, ms / 1000);
    if (s >= 3600) return std::format(L"{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60);
    return std::format(L"{}:{:02}", s / 60, s % 60);
}

// LibriVox's "Various" (collections) in the UI language.
std::wstring authorText(const std::string& author) {
    if (author.empty()) return {};
    if (author == "Various") return tr(L"Çeşitli yazarlar");
    return toWide(author);
}

std::wstring languageLabel(const std::string& lang) {
    return lang == ab::kAnyLanguage ? std::wstring(tr(L"Tüm diller")) : ab::nativeLanguageName(lang);
}

// The browse language: the one picked, else the UI language's (English where LibriVox has few books in it).
std::string browseLanguage() {
    const std::string& picked = ab::store().language();
    return picked.empty() ? ab::defaultLanguage(i18n::code()) : picked;
}

// ===================================================================================================
// Books this session knows (UI thread): a book with its sections as podcast episodes.

struct Known {
    std::shared_ptr<const ab::Book> book;
    std::vector<Episode> sections;
};

std::unordered_map<std::string, Known>& knownBooks() {
    static std::unordered_map<std::string, Known> m;
    return m;
}

const Known& rememberBook(ab::Book b) {
    auto book = std::make_shared<const ab::Book>(std::move(b));
    Known k{book, ab::episodes(*book)};
    podcast::store().remember(k.sections);   // menus, the queue and a restored session find the sections
    auto& slot = knownBooks()[book->id];
    slot = std::move(k);
    return slot;
}

// `fromDisk`: a book opened before is read from the cache (no network).
const Known* knownBook(const std::string& id, bool fromDisk) {
    if (auto it = knownBooks().find(id); it != knownBooks().end()) return &it->second;
    if (!fromDisk) return nullptr;
    auto b = ab::Client::shared().cachedBook(id);
    return b ? &rememberBook(std::move(*b)) : nullptr;
}

// Runs `fn` with the book: at once when known, else once it has loaded (the copy on disk, else LibriVox).
void withBook(const std::string& id, std::function<void(const Known&)> fn) {
    if (const Known* k = knownBook(id, true)) return fn(*k);
    static Lifetime life;
    toast(tr(L"Kitap yükleniyor…"));
    async(Priority::High, life.ref(), [id] { return ab::Client::shared().book(id, false); },
          [fn = std::move(fn)](Result<ab::Book> r) {
              if (!r) {
                  ST_LOG_WARN("audiobooks", "book failed: {}", r.errorMessage());
                  toast(tr(L"Kitap yüklenemedi. Bağlantını kontrol edip tekrar dene."), true);
                  return;
              }
              fn(rememberBook(std::move(*r)));
          });
}

// ===================================================================================================
// Playback

player::PlayContext contextOf(const ab::Book& b) { return {"audiobook:" + b.id, toWide(b.title)}; }

// The book from section `index` on, in reading order; that section at its resume position.
void playSections(const Known& k, size_t index) {
    auto* p = ctx().player;
    if (!p || k.sections.empty()) return;
    index = std::min(index, k.sections.size() - 1);
    auto& ps = podcast::store();
    ps.rememberQueue(k.sections, index);
    auto tracks = podcast::toTracks(k.sections);
    // Shuffle doesn't reorder a book: the given order with the section's resume position (outside a listen-together
    // session, whose filter takes plays through playContext).
    if (p->shuffle() && !p->commandFilter)
        p->playContextAt(std::move(tracks), static_cast<int>(index), contextOf(*k.book), ps.resumePosition(k.sections[index].id()), true);
    else p->playContext(std::move(tracks), static_cast<int>(index), contextOf(*k.book));
}

// From where the listener is (a finished book: from the start).
void playBook(const Known& k) {
    const auto r = ab::resumePoint(k.sections, podcast::store());
    playSections(k, r.finished ? 0 : r.index);
}

bool playingBook(const std::string& bookId) {
    const auto* t = ctx().player ? ctx().player->current() : nullptr;
    return t && audiobookOf(t->id) == bookId;
}

// ===================================================================================================
// The cover: the book's image once it has loaded, else one drawn in the app's style — the tile palette by the book's
// id (tileColor / tileFill: dark tones in the dark themes, paper tints in the light ones), the book glyph, an accent
// rule, the title in display type and the author under it. Shown while the image loads and for books without one.

class BookCover {
public:
    explicit BookCover(const ab::Summary& s) : seed_(s.id), titleS_(toWide(s.title)), authorS_(authorText(s.author)) {
        if (const std::string img = s.image(); !img.empty()) images_.push_back({img, 0, 0});
    }
    const std::vector<catalog::Image>& images() const { return images_; }

    void draw(Canvas& c, const Rect& r, float radius, Priority prio) {
        const int px = static_cast<int>(std::ceil(std::max(r.w, r.h) * c.scale()));
        if (const auto* img = catalog::pickImage(images_, px))
            if (auto* bmp = gfx::ImageCache::get().request(img->url, px, prio)) {
                c.image(bmp, r, radius);
                return;
            }
        const auto& col = colors();
        c.fillRounded(r, radius, tileFill(tileColor(seed_)));
        if (r.w < 32) return;
        if (std::fabs(r.w - laidW_) > 0.5f) layoutTexts(r.w);
        const float pad = std::round(r.w * 0.09f);
        const float glyph = std::round(std::clamp(r.w * 0.12f, 12.f, 32.f));
        c.icon("book", {r.x + pad, r.y + pad, glyph, glyph}, col.fgSecondary);
        const float tw = std::max(0.f, r.w - 2 * pad);
        const float th = std::ceil(title_.measure(tw).h), ah = author_.empty() ? 0.f : std::ceil(author_.measure(tw).h);
        const float gap = ah > 0 ? std::round(r.w * 0.035f) : 0.f;
        const float ty = r.bottom() - pad - ah - gap - th;
        const float rule = std::max(1.f, std::round(r.w * 0.012f));
        c.fillRect({r.x + pad, std::round(ty - r.w * 0.05f - rule), std::round(r.w * 0.16f), rule}, accent().base);
        c.text(title_, {r.x + pad, ty, tw, th}, col.fgPrimary);
        if (ah > 0) c.text(author_, {r.x + pad, r.bottom() - pad - ah, tw, ah}, col.fgSecondary);
    }

private:
    void layoutTexts(float w) {
        laidW_ = w;
        gfx::TextOptions wrap;
        wrap.wrap = true;
        wrap.maxLines = w >= 150 ? 4 : 3;
        title_ = gfx::Text(titleS_, type::title.withSize(std::round(std::clamp(w * 0.105f, 10.f, 34.f))).withWeight(800), wrap);
        author_ = gfx::Text(authorS_, type::caption.withSize(std::round(std::clamp(w * 0.062f, 8.f, 15.f))));
    }
    std::string seed_;
    std::wstring titleS_, authorS_;
    gfx::Text title_, author_;
    float laidW_ = -1;
    std::vector<catalog::Image> images_;
};

// ===================================================================================================
// Cards and menus

std::vector<ui::MenuItem> bookMenuItems(const ab::Summary& s) {
    std::vector<ui::MenuItem> items;
    const auto* l = ab::store().listeningTo(s.id);
    const bool started = l && !l->finished;
    items.push_back({started ? tr(L"Devam et") : tr(L"Çal"), "play", L"", [id = s.id] { resumeAudiobook(id); }});
    items.push_back({tr(L"Kitabı aç"), "arrow-up-right", L"", [id = s.id] { openAudiobook(id); }});
    items.push_back(ui::MenuItem::sep());
    const bool inLib = ab::store().inLibrary(s.id);
    items.push_back({inLib ? tr(L"Kitaplığından kaldır") : tr(L"Kitaplığa ekle"), inLib ? "minus" : "plus", L"", [s, inLib] {
                         if (inLib) ab::store().remove(s.id);
                         else ab::store().add(s, nowUnix());
                         toast(inLib ? tr(L"Kitaplığından kaldırıldı") : tr(L"Kitaplığa eklendi"));
                     }});
    if (l)
        items.push_back({tr(L"“Kaldığın yerden”den kaldır"), "close", L"", [id = s.id] { ab::store().forget(id); }});
    return items;
}

// "Bölüm 3 / 37 · 9 sa 40 dk kaldı" / "Bitti"
std::wstring listeningLine(const ab::Listening& l) {
    if (l.finished) return tr(L"Bitti");
    std::wstring s = i18n::format(tr(L"Bölüm {} / {}"), {std::to_wstring(l.index + 1), std::to_wstring(l.count)});
    if (l.leftMs > 0) s += L" · " + i18n::format(tr(L"{} kaldı"), {totalDuration(l.leftMs)});
    return s;
}

MediaCard* addBookCard(ui::Widget* grid, const ab::Summary& s, std::wstring subtitle = {}) {
    auto cover = std::make_shared<BookCover>(s);
    if (subtitle.empty()) subtitle = authorText(s.author);
    auto* card = grid->add<MediaCard>(toWide(s.title), std::move(subtitle), cover->images());
    card->drawArt = [cover](Canvas& c, const Rect& r) { cover->draw(c, r, gfx::radii().art, Priority::Normal); };
    card->onOpen = [id = s.id] { openAudiobook(id); };
    card->onPlay = [id = s.id] { resumeAudiobook(id); };
    card->onContext = [s](gfx::Point p) { ui::Menu::open(ctx().window, p, bookMenuItems(s)); };
    return card;
}

// Chips / buttons wrapping onto more rows, 8 DIP apart (genres).
void layoutWrap(ui::Box* box, float h) {
    box->hitTestVisible = false;
    auto place = [h](ui::Box& b, float width, bool apply) {
        float x = 0, y = 0;
        for (const auto& child : b.children()) {
            if (!child->visible()) continue;
            auto* btn = static_cast<Button*>(child.get());
            const float w = std::min(btn->naturalWidth(), width);
            if (x > 0 && x + w > width) {
                x = 0;
                y += h + 8;
            }
            if (apply) btn->setRect({x, y, w, h});
            x += w + 8;
        }
        return b.children().empty() ? 0.f : y + h;
    };
    box->onPreferredHeight = [box, place](float w) { return place(*box, w, false); };
    box->onLayout = [place](ui::Box& b) { place(b, b.rect().w, true); };
}

// The browse language: every language, then the ones LibriVox has most books in, the rest in a submenu.
std::vector<ui::MenuItem> languageMenu(std::function<void()> changed) {
    std::vector<ui::MenuItem> items;
    const std::string cur = browseLanguage();
    auto pick = [changed](std::string lang) {
        return [changed, lang] {
            ab::store().setLanguage(lang);
            if (changed) changed();
        };
    };
    ui::MenuItem any{tr(L"Tüm diller"), "", L"", pick(std::string(ab::kAnyLanguage))};
    any.checked = cur == ab::kAnyLanguage;
    items.push_back(std::move(any));
    items.push_back(ui::MenuItem::sep());
    const auto all = ab::languages();
    constexpr size_t kTop = 10;
    for (size_t i = 0; i < all.size() && i < kTop; ++i) {
        ui::MenuItem it{toWide(all[i].native), "", L"", pick(std::string(all[i].name))};
        it.checked = cur == all[i].name;
        items.push_back(std::move(it));
    }
    ui::MenuItem more{tr(L"Diğer diller"), "", L"", {}};
    more.filterable = true;
    more.submenu = [pick, cur, all] {
        std::vector<ui::MenuItem> sub;
        for (size_t i = kTop; i < all.size(); ++i) {
            ui::MenuItem it{toWide(all[i].native), "", L"", pick(std::string(all[i].name))};
            it.checked = cur == all[i].name;
            sub.push_back(std::move(it));
        }
        return sub;
    };
    items.push_back(std::move(more));
    return items;
}

// ===================================================================================================
// Sections: virtualized rows painted from the model. A click plays the book from that section (or pauses / resumes the
// one playing), the arrow downloads it, right click / the "more" button / the menu key open its menu; Up / Down /
// Home / End move the keyboard cursor and Enter plays.

constexpr float kRowH = 60;

void drawDownloadedMark(Canvas& c, gfx::Point center, float radius) {
    c.fillCircle(center, radius, accent().base);
    const float s = std::round(radius * 1.3f);
    c.icon("check", {center.x - s * 0.5f, center.y - s * 0.5f, s, s}, accent().onAccent);
}

class SectionList : public ui::Widget {
public:
    SectionList() { focusable = true; }

    void setBook(const Known& k) {
        book_ = k.book;
        sections_ = k.sections;
        rows_.clear();
        for (size_t i = 0; i < sections_.size(); ++i) {
            const auto& s = book_->sections[i];
            std::wstring readers;
            for (const auto& r : s.readers) readers += (readers.empty() ? L"" : L", ") + toWide(r);
            Row row{gfx::Text(std::to_wstring(s.number > 0 ? s.number : static_cast<int>(i) + 1), type::monoMeta),
                    gfx::Text(toWide(s.title), type::body),
                    gfx::Text(readers.empty() ? std::wstring() : i18n::format(tr(L"Seslendiren: {}"), {readers}), type::caption),
                    gfx::Text(s.durationMs > 0 ? clockText(s.durationMs) : std::wstring(L"–"), type::monoDuration)};
            gfx::TextOptions right;
            right.align = gfx::TextAlign::Trailing;
            row.duration.setOptions(right);
            gfx::TextOptions center;
            center.align = gfx::TextAlign::Center;
            row.number.setOptions(center);
            rows_.push_back(std::move(row));
        }
        cursor_ = std::clamp(cursor_, 0, std::max(0, static_cast<int>(sections_.size()) - 1));
        requestLayout();
        invalidate();
    }

    float preferredHeight(float) override { return static_cast<float>(sections_.size()) * kRowH; }
    LPCWSTR cursor() const override { return hoverRow_ >= 0 ? IDC_HAND : IDC_ARROW; }
    std::wstring tooltip() const override {
        if (hoverRow_ < 0 || hoverRow_ >= static_cast<int>(sections_.size())) return {};
        const std::string id = sections_[hoverRow_].id();
        switch (hoverPart_) {
        case Part::Download:
            if (episodeDownloaded(id)) return tr(L"İndirildi");
            if (auto p = episodeDownloadProgress(id)) return i18n::format(tr(L"İndiriliyor… %{}"), {std::to_wstring(static_cast<int>(*p * 100))});
            return tr(L"İndir");
        case Part::More: return tr(L"Diğer seçenekler");
        default: return isPlayingNow(id) ? tr(L"Duraklat") : tr(L"Bu bölümden çal");
        }
    }

    void paint(Canvas& c) override {
        const Rect vis = c.clip();
        const Rect r = rect();
        const int n = static_cast<int>(sections_.size());
        const int first = std::max(0, static_cast<int>((vis.y - r.y) / kRowH));
        const int last = std::min(n - 1, static_cast<int>((vis.bottom() - r.y) / kRowH));
        bool live = false, loading = false;
        for (int i = first; i <= last; ++i) paintRow(c, i, live, loading);
        if (auto* w = window()) {
            if (loading) w->invalidateAfter(250);
            else if (live) w->invalidateAfter(1000);
        }
    }

    void onMouseMove(const ui::MouseEvent& e) override {
        const int row = rowAt(e.pos.y);
        const Part part = row >= 0 ? partAt(row, e.pos) : Part::None;
        if (row != hoverRow_ || part != hoverPart_) {
            hoverRow_ = row;
            hoverFade_.set(row);
            hoverPart_ = part;
            invalidate();
        }
    }
    void onMouseLeave() override {
        hoverRow_ = -1;
        hoverFade_.set(-1);
        hoverPart_ = Part::None;
        invalidate();
    }
    bool onMouseDown(const ui::MouseEvent& e) override {
        const int row = rowAt(e.pos.y);
        if (row < 0) return false;
        cursor_ = row;
        if (e.button == ui::MouseButton::Right) {
            openMenu(row, e.windowPos);
            invalidate();
            return false;
        }
        if (e.button != ui::MouseButton::Left) return false;
        const Episode ep = sections_[row];
        switch (partAt(row, e.pos)) {
        case Part::Download:
            if (episodeDownloaded(ep.id())) confirmDelete(ep);
            else if (episodeDownloadProgress(ep.id())) cancelEpisodeDownload(ep.id());
            else downloadEpisodes({ep});
            break;
        case Part::More: {
            const Rect b = toWindow(moreRect(rowRect(row)));
            openMenu(row, {b.x, b.bottom()});
            break;
        }
        default: play(row); break;
        }
        invalidate();
        return true;
    }

    Rect focusRect() const override {
        if (sections_.empty()) return rect();
        return rowRect(std::clamp(cursor_, 0, static_cast<int>(sections_.size()) - 1));
    }
    bool onKeyDown(const ui::KeyEvent& e) override {
        const int n = static_cast<int>(sections_.size());
        if (n == 0) return false;
        int cur = std::clamp(cursor_, 0, n - 1);
        switch (e.vk) {
        case VK_DOWN: cur = std::min(n - 1, cur + 1); break;
        case VK_UP: cur = std::max(0, cur - 1); break;
        case VK_NEXT: cur = std::min(n - 1, cur + 8); break;
        case VK_PRIOR: cur = std::max(0, cur - 8); break;
        case VK_HOME: cur = 0; break;
        case VK_END: cur = n - 1; break;
        case VK_RETURN: play(cur); return true;
        case VK_APPS:
        case VK_F10: {
            if (e.vk == VK_F10 && !e.shift) return false;
            const Rect rr = toWindow(rowRect(cur));
            openMenu(cur, {rr.x + 48, rr.bottom()});
            return true;
        }
        default: return false;
        }
        cursor_ = cur;
        if (auto* w = window()) w->invalidate();
        return true;
    }
    // The row of a section (scrolling it into view: "Devam et" shows where the book is).
    Rect sectionRect(size_t i) const { return rowRect(static_cast<int>(i)); }

private:
    enum class Part { None, Row, Download, More };
    struct Row {
        gfx::Text number, title, readers, duration;
    };

    Rect rowRect(int i) const { return {rect().x, rect().y + static_cast<float>(i) * kRowH, rect().w, kRowH}; }
    int rowAt(float y) const {
        if (y < rect().y) return -1;
        const int i = static_cast<int>((y - rect().y) / kRowH);
        return i < static_cast<int>(sections_.size()) ? i : -1;
    }
    // A phone has no hover to show a row's download / menu buttons on: they go, and the title gets their room (a long
    // press opens the same menu, downloads included).
    Rect moreRect(const Rect& row) const { return gfx::metrics::compact() ? Rect{} : Rect{row.right() - 12 - 32, row.cy() - 16, 32, 32}; }
    Rect downloadRect(const Rect& row) const {
        return gfx::metrics::compact() ? Rect{} : Rect{row.right() - 12 - 32 - 8 - 32, row.cy() - 16, 32, 32};
    }
    Rect durationRect(const Rect& row) const {
        return gfx::metrics::compact() ? Rect{row.right() - 12 - 56, row.y, 56, row.h}
                                       : Rect{row.right() - 12 - 32 - 8 - 32 - 16 - 72, row.y, 72, row.h};
    }
    Part partAt(int row, gfx::Point p) const {
        const Rect rr = rowRect(row);
        if (downloadRect(rr).contains(p)) return Part::Download;
        if (moreRect(rr).contains(p)) return Part::More;
        return Part::Row;
    }

    void play(int row) {
        if (!book_ || row < 0 || row >= static_cast<int>(sections_.size())) return;
        if (isCurrent(sections_[row].id())) {
            ctx().player->togglePause();
            return;
        }
        if (const Known* k = knownBook(book_->id, false)) playSections(*k, static_cast<size_t>(row));
    }

    void confirmDelete(const Episode& ep) {
        ui::Dialog::confirm(ctx().window, tr(L"Bu bölümün indirilen dosyası silinsin mi?"), toWide(ep.title), tr(L"Sil"),
                            [ep] { deleteEpisodeDownloads({ep}); }, true);
    }

    void openMenu(int row, gfx::Point at) {
        if (row < 0 || row >= static_cast<int>(sections_.size())) return;
        const Episode e = sections_[row];
        const std::string id = e.id();
        std::vector<ui::MenuItem> items;
        const bool playing = isPlayingNow(id);
        items.push_back({playing ? tr(L"Duraklat") : tr(L"Bu bölümden çal"), playing ? "pause" : "play", L"", [this, row] { play(row); }});
        items.push_back(ui::MenuItem::sep());
        if (episodeDownloaded(id)) {
            ui::MenuItem del{tr(L"İndirileni sil"), "trash", L"", [e] { deleteEpisodeDownloads({e}); }};
            del.destructive = true;
            items.push_back(std::move(del));
        } else if (episodeDownloadProgress(id)) {
            items.push_back({tr(L"İndirmeyi iptal et"), "close", L"", [id] { cancelEpisodeDownload(id); }});
        } else {
            items.push_back({tr(L"İndir"), "download", L"", [e] { downloadEpisodes({e}); }});
        }
        const bool played = podcast::store().isPlayed(id);
        items.push_back({played ? tr(L"Oynatılmadı olarak işaretle") : tr(L"Oynatıldı olarak işaretle"), played ? "refresh" : "check", L"",
                         [e, played] { podcast::store().setPlayed(e, !played, nowUnix()); }});
        items.push_back({tr(L"Ses adresini kopyala"), "link", L"", [url = e.url] {
                             copyText(toWide(url));
                             toast(tr(L"Adres kopyalandı"));
                         }});
        ui::Menu::open(ctx().window, at, std::move(items));
    }

    void paintRow(Canvas& c, int i, bool& live, bool& loading) {
        const auto& col = colors();
        const auto& acc = accent();
        const Episode& e = sections_[i];
        const std::string id = e.id();
        const Rect r = rowRect(i);
        const bool current = isCurrent(id);
        const bool playing = current && ctx().player->isPlaying();
        const bool hot = i == hoverRow_;
        const auto* st = podcast::store().state(id);
        const bool played = st && st->played && !current;
        auto& row = rows_[static_cast<size_t>(i)];
        if (current) c.fillRounded(r, gfx::radii().surface, acc.tint06);
        if (const float hv = hoverFade_.of(i); hv > 0.001f) c.fillRounded(r, gfx::radii().surface, col.overlayHover.mulAlpha(hv));

        // Number / the playing bars / play on hover.
        const Rect num{r.x + 12, r.cy() - 10, 32, 20};
        if (playing) drawPlayingBars(c, this, num.center(14, 14), acc.base);
        else if (hot && hoverPart_ == Part::Row) c.icon("play", num.center(14, 14), col.fgPrimary);
        else if (played && gfx::metrics::compact()) c.icon("check", num.center(14, 14), col.fgTertiary);   // a phone: no state column
        else c.text(row.number, num, current ? acc.base : col.fgTertiary, gfx::VAlign::Center);

        const Rect dl = downloadRect(r), more = moreRect(r), dur = durationRect(r);
        // The state left of the length: heard (a check), the time heard (a bar).
        int64_t pos = st ? st->positionMs : 0, length = st && st->durationMs > 0 ? st->durationMs : e.durationMs;
        if (current) {
            pos = ctx().player->positionMs();
            if (const int64_t d = ctx().player->durationMs(); d > 0) length = d;
            live = live || playing;
        }
        // A phone: no column for the state; the heard mark takes the number's place, the bar runs under the texts.
        const bool compact = gfx::metrics::compact();
        const float textX = num.right() + 12;
        const Rect state = compact ? Rect{textX, r.y, std::max(0.f, dur.x - 8 - textX), r.h} : Rect{dur.x - 56, r.y, 48, r.h};
        if (played) {
            if (!compact) c.icon("check", state.center(14, 14), col.fgTertiary);
        } else if (pos > 0 && length > 0) {
            const Rect bar{state.x, compact ? r.bottom() - 7 : r.cy() - 1.5f, state.w, 3};
            c.fillRounded(bar, 1.5f, col.hairStrong);
            c.fillRounded({bar.x, bar.y, bar.w * std::clamp(static_cast<float>(pos) / static_cast<float>(length), 0.f, 1.f), bar.h}, 1.5f,
                          acc.base);
        }
        c.text(row.duration, dur, played ? col.fgTertiary : col.fgSecondary, gfx::VAlign::Center);

        // Title and readers.
        const float x = textX, tw = compact ? state.w : std::max(0.f, state.x - 16 - x);
        const Color titleColor = current ? acc.base : played ? col.fgSecondary : col.fgPrimary;
        if (row.readers.empty()) {
            c.text(row.title, {x, r.y, tw, r.h}, titleColor, gfx::VAlign::Center);
        } else {
            c.text(row.title, {x, r.y + 10, tw, 20}, titleColor, gfx::VAlign::Center);
            c.text(row.readers, {x, r.y + 32, tw, 16}, col.fgTertiary, gfx::VAlign::Center);
        }

        if (dl.w <= 0) {   // a phone (downloadRect)
            c.hline(r.x + 12, r.right() - 12, r.bottom() - 1, col.hairSubtle);
            return;
        }
        // Download: arrow, progress ring (click cancels) or the downloaded mark (click deletes).
        const bool dlHot = hot && hoverPart_ == Part::Download;
        if (dlHot) c.fillCircle({dl.cx(), dl.cy()}, 16, col.overlayHover);
        if (episodeDownloaded(id)) {
            drawDownloadedMark(c, {dl.cx(), dl.cy()}, 9);
        } else if (auto p = episodeDownloadProgress(id)) {
            loading = true;
            c.strokeCircle({dl.cx(), dl.cy()}, 9, col.hairStrong, 2);
            if (*p > 0) c.arc({dl.cx(), dl.cy()}, 9, -90, 360 * std::clamp(*p, 0.f, 1.f), acc.base, 2);
            c.fillRounded(dl.center(6, 6), 1, col.fgSecondary);
        } else if (hot || (keyboardFocused() && i == cursor_)) {
            c.icon("download", dl.center(16, 16), dlHot ? col.fgPrimary : col.fgSecondary);
        }
        const bool moreHot = hot && hoverPart_ == Part::More;
        if (moreHot) c.fillCircle({more.cx(), more.cy()}, 16, col.overlayHover);
        if (hot || (keyboardFocused() && i == cursor_)) c.icon("more", more.center(16, 16), moreHot ? col.fgPrimary : col.fgSecondary);
        c.hline(r.x + 12, r.right() - 12, r.bottom() - 1, col.hairSubtle);
    }

    std::shared_ptr<const ab::Book> book_;
    std::vector<Episode> sections_;
    std::vector<Row> rows_;
    int hoverRow_ = -1;
    ui::HoverFade hoverFade_;
    Part hoverPart_ = Part::None;
    int cursor_ = 0;
};

// ===================================================================================================
// The book's header: the cover, "SESLİ KİTAP · <genre> · <language>", the title, author · sections · length, the
// readers, two lines of the description; play / resume, Kitaplığa ekle, download all, more; where the listener is.

class BookHeader : public HeroHeader {
public:
    BookHeader() {
        play_ = add<ui::PlayButton>(ui::PlayButton::Look::Accent);
        library_ = add<Button>(ButtonKind::Secondary, tr(L"Kitaplığa ekle"), "plus");
        download_ = add<Button>(ButtonKind::IconOutline, L"", "download");
        download_->setTooltip(tr(L"Tümünü indir"));
        more_ = add<Button>(ButtonKind::IconOutline, L"", "more");
        more_->setTooltip(tr(L"Diğer seçenekler"));
        gfx::TextOptions wrap;
        wrap.wrap = true;
        wrap.maxLines = 2;
        desc_ = gfx::Text({}, type::secondary, wrap);
    }

    void setBook(const ab::Book& b) {
        cover_ = std::make_shared<BookCover>(b);
        images_ = cover_->images();
        setTintImages(images_);
        setTitle(toWide(b.title));
        std::wstring label = toUpperTr(tr(L"Sesli kitap"));
        if (!b.genres.empty()) label += L" · " + toUpperData(ab::genreLabel(b.genres.front()));
        if (!b.language.empty()) label += L" · " + toUpperData(ab::nativeLanguageName(b.language));
        label_ = gfx::Text(label, type::monoLabel);
        std::wstring line = authorText(b.author);
        auto add = [&line](const std::wstring& part) {
            if (part.empty()) return;
            line += line.empty() ? part : L" · " + part;
        };
        if (b.totalMs > 0) add(totalDuration(b.totalMs));
        if (!b.year.empty()) add(toWide(b.year));
        line_ = gfx::Text(line, type::body);
        const auto readers = b.readers();
        std::wstring names;
        for (size_t i = 0; i < readers.size() && i < (readers.size() > 3 ? 2 : 3); ++i) names += (names.empty() ? L"" : L", ") + toWide(readers[i]);
        std::wstring readersLine;
        if (readers.size() > 3)
            readersLine = i18n::plural(L"Seslendiren: {} ve {} kişi daha", static_cast<long long>(readers.size() - 2),
                                       {names, i18n::number(static_cast<int64_t>(readers.size() - 2))});
        else if (!readers.empty()) readersLine = i18n::format(tr(L"Seslendiren: {}"), {names});
        readers_ = gfx::Text(readersLine, type::secondary);
        std::wstring d = toWide(b.description.substr(0, 1600));
        for (auto& ch : d)
            if (ch == L'\n') ch = L' ';
        desc_.setText(d);
        requestLayout();
        invalidate();
    }
    void setInLibrary(bool on) {
        library_->setLabel(on ? tr(L"Kitaplığında") : tr(L"Kitaplığa ekle"));
        library_->setIcon(on ? "check" : "plus");
        library_->setActive(on);
        requestLayout();
    }
    // All sections on disk / some downloading / not.
    void setDownloads(bool all, bool running) {
        download_->setIcon(all ? "downloaded" : "download");
        download_->setActive(all);
        download_->setTooltip(all ? tr(L"İndirildi") : running ? tr(L"İndiriliyor…") : tr(L"Tümünü indir"));
    }
    // "BÖLÜM 3 / 37 · 9 SA 40 DK KALDI" and the share heard (< 0: not started).
    void setProgress(std::wstring text, float fraction) {
        progress_ = gfx::Text(std::move(text), type::monoMeta);
        fraction_ = fraction;
        invalidate();
    }

    void drawCover(Canvas& c, const Rect& r, float radius) override {
        if (cover_) cover_->draw(c, r, radius, Priority::High);
        else HeroHeader::drawCover(c, r, radius);
    }

    float preferredHeight(float w) override { return heightFor(w, 56 + 8); }
    void layout() override {
        const Rect r = rect();
        // Texts (header-local): the title beside the cover (a phone: under it), the line, the readers, two lines of the
        // description; then the buttons.
        const float tx = textX(), tw = std::max(0.f, r.w - tx);
        const float th = fitTitle(tw, {72.f, 56.f, 44.f, 36.f, 28.f}, 44.f, type::displayXL);
        descW_ = std::min(tw, 640.f);
        descH_ = desc_.empty() ? 0.f : std::ceil(desc_.measure(descW_).h);
        const float block = th + 10 + 22 + (readers_.empty() ? 0.f : 4 + 18) + (desc_.empty() ? 0.f : 10 + descH_);
        float ty = textTop(std::max(40.f, kCoverSize - block));
        labelY_ = ty - 26;
        contentTop_ = labelY_;
        titleBox_ = {tx - titleSize_ * 0.04f, ty, tw, th};
        ty += th + 10;
        lineY_ = ty;
        ty += 22;
        if (!readers_.empty()) {
            readersY_ = ty + 4;
            ty += 4 + 18;
        }
        descY_ = ty + 10;
        const float y = rowTop(desc_.empty() ? ty : descY_ + descH_);
        play_->setRect({0, y, 56, 56});
        const float lw = library_->naturalWidth();
        library_->setRect({56 + 16, y + 8, lw, 40});
        download_->setRect({56 + 16 + lw + 14, y + 8, 40, 40});
        more_->setRect({56 + 16 + lw + 14 + 40 + 8, y + 8, 40, 40});
        progressX_ = 56 + 16 + lw + 14 + 40 + 8 + 40 + 24;
    }

    Button *library_, *download_, *more_;

protected:
    void paintContent(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const float tx = r.x + textX(), tw = std::max(0.f, r.right() - tx);
        c.text(label_, {tx, r.y + labelY_, tw, 14}, col.fgSecondary);
        c.text(line_, {tx, r.y + lineY_, tw, 22}, col.fgPrimary, gfx::VAlign::Center);
        if (!readers_.empty()) c.text(readers_, {tx, r.y + readersY_, tw, 18}, col.fgSecondary, gfx::VAlign::Center);
        if (!desc_.empty()) c.text(desc_, {tx, r.y + descY_, descW_, descH_}, col.fgSecondary);
        // Where the listener is, after the buttons (when there is room).
        if (fraction_ >= 0 && !progress_.empty()) {
            const float x = r.x + progressX_, w = std::min(320.f, r.right() - x);
            if (w >= 140) {
                const float y = r.y + rowY_;
                c.text(progress_, {x, y + 12, w, 16}, col.fgSecondary, gfx::VAlign::Center);
                const Rect bar{x, y + 36, std::min(w, 200.f), 3};
                c.fillRounded(bar, 1.5f, col.hairStrong);
                c.fillRounded({bar.x, bar.y, bar.w * std::clamp(fraction_, 0.f, 1.f), bar.h}, 1.5f, accent().base);
            }
        }
    }

private:
    std::shared_ptr<BookCover> cover_;
    gfx::Text label_, line_, readers_, desc_, progress_;
    float fraction_ = -1;
    float labelY_ = 0, lineY_ = 0, readersY_ = 0, descY_ = 0, descW_ = 0, descH_ = 0, progressX_ = 0;
};

// ===================================================================================================
// The page

enum class View { Home, Popular, Recent, Genre, Library, Book };

class AudiobooksPage : public ScrollPage {
public:
    explicit AudiobooksPage(const std::string& id) {
        parseRoute(id);
        enableCollapse();   // a book's header collapses into a compact bar (app/CollapsingHeader)
        ab::store().subscribe(subs_.ref(), [this] { scheduleRebuild(); });
        // Downloads, positions: the book's header follows (its rows repaint on their own).
        podcast::store().subscribe(subs_.ref(), [this] {
            Dispatcher::post([this, ref = subs_.ref()] {
                if (!ref.expired()) syncHeader();
            });
        });
        build();
    }
    ~AudiobooksPage() override { cts_->cancel(); }

    bool coverSlot(SharedCover& out) override {
        if (view_ != View::Book) return false;
        if (header_) return headerCoverSlot(out);
        return loadingCoverSlot(out);
    }
    bool focusSearch() override {
        if (!searchBox_) return false;
        searchBox_->focus();
        return true;
    }

    void paint(Canvas& c) override {
        syncHeaderPlay();
        ScrollPage::paint(c);
        // Search debounce: 450 ms after the last keystroke.
        if (!pending_.empty() && ui::frame::realNow() >= pendingAt_) {
            const std::wstring q = pending_;
            pending_.clear();
            startSearch(q);
        } else if (!pending_.empty()) {
            if (auto* w = window()) w->invalidateAfter(pendingAt_ - ui::frame::realNow() + 1);
        }
    }

private:
    // ---- route ------------------------------------------------------------------------------------------------------
    void parseRoute(const std::string& id) {
        auto after = [&](std::string_view prefix) -> std::optional<std::string> {
            if (id.rfind(prefix, 0) != 0) return std::nullopt;
            return id.substr(prefix.size());
        };
        if (auto q = after("search:")) {
            view_ = View::Home;
            query_ = toWide(*q);
        } else if (auto b = after("book:"); b && !b->empty()) {
            view_ = View::Book;
            arg_ = *b;
        } else if (auto g = after("genre:"); g && !g->empty()) {
            view_ = View::Genre;
            arg_ = *g;
        } else if (id == "popular") view_ = View::Popular;
        else if (id == "recent") view_ = View::Recent;
        else if (id == "library") view_ = View::Library;
        else view_ = View::Home;
    }

    void build() {
        cts_->cancel();
        cts_ = std::make_shared<CancelSource>();
        life_.renew();
        searchLife_.renew();   // a search in flight belongs to the old content
        loading_ = false;
        hitsGrid_ = nullptr;
        listCol_ = chipsSlot_ = nullptr;
        header_ = nullptr;
        list_ = nullptr;
        searchBox_ = nullptr;
        body_ = searchSec_ = listeningSec_ = librarySec_ = popularSec_ = recentSec_ = nullptr;
        grid_ = nullptr;
        more_ = nullptr;
        chips_ = nullptr;
        switch (view_) {
        case View::Book: buildBookLoading(); return;
        case View::Popular:
        case View::Recent:
        case View::Genre:
        case View::Library: buildList(); return;
        default: buildHome(); return;
        }
    }

    void scheduleRebuild() {
        if (rebuildPosted_) return;
        rebuildPosted_ = true;
        Dispatcher::post([ref = subs_.ref(), this] {
            if (ref.expired()) return;
            rebuildPosted_ = false;
            if (view_ == View::Home && listeningSec_) buildStoreSections();
            else if (view_ == View::Library) build();
            else if (view_ == View::Book) syncHeader();
            invalidate();
        });
    }

    Button* addLanguageButton(ui::Widget* parent, bool action) {
        const std::wstring label = i18n::format(tr(L"Dil: {}"), {languageLabel(browseLanguage())});
        Button* b = action ? static_cast<PageTitle*>(parent)->addAction(ButtonKind::Ghost, label, "filter")
                           : parent->add<Button>(ButtonKind::Ghost, label, "filter");
        b->setTooltip(tr(L"Kitapların dili"));
        b->onClick = [this, b] {
            const Rect br = b->toWindow(b->rect());
            ui::Menu::open(ctx().window, {br.x, br.bottom() + 4}, languageMenu([this] {
                                 Dispatcher::post([this, ref = subs_.ref()] {
                                     if (!ref.expired()) build();
                                 });
                             }));
        };
        return b;
    }

    // ---- Home -------------------------------------------------------------------------------------------------------
    void buildHome() {
        auto* c = resetContent(24.f);
        auto* top = c->add<PageTitle>(tr(L"Sesli kitaplar"), std::wstring(), L"LIBRIVOX · " + toUpperTr(tr(L"Ücretsiz, kamu malı")));
        searchBox_ = top->addSearch(tr(L"Kitap ya da yazar ara"));
        searchBox_->setText(query_);
        searchBox_->onChange = [this](const std::wstring& s) { scheduleSearch(s); };
        searchBox_->onSubmit = [this](const std::wstring& s) {
            pending_.clear();
            startSearch(s);
        };
        searchBox_->onEscape = [this] { searchBox_->setText({}, true); };
        auto* tools = c->add<ui::Box>();
        addLanguageButton(tools, false);
        auto* lib = tools->add<Button>(ButtonKind::Ghost, tr(L"Kitaplığın"), "library");
        lib->onClick = [] { ctx().router->navigate({RouteKind::Audiobooks, "library"}); };
        layoutTools(tools);
        c->setSpacingBefore(tools, 16);
        body_ = c->add<ui::Column>(gfx::metrics::sectionGap);
        c->setSpacingBefore(body_, gfx::metrics::sectionGap);
        searchSec_ = body_->add<ui::Column>(16.f);
        listeningSec_ = body_->add<ui::Column>(16.f);
        librarySec_ = body_->add<ui::Column>(16.f);
        popularSec_ = body_->add<ui::Column>(16.f);
        recentSec_ = body_->add<ui::Column>(16.f);
        auto* genres = body_->add<ui::Column>(16.f);
        for (auto* s : {searchSec_, listeningSec_, librarySec_}) s->setVisible(false);
        buildStoreSections();
        loadShelf(popularSec_, ab::Order::Popular);
        loadShelf(recentSec_, ab::Order::Recent);
        genres->add<SectionHeader>(tr(L"Türler"), L"LIBRIVOX");
        auto* flow = genres->add<ui::Box>();
        for (auto g : ab::genres()) {
            auto* chip = flow->add<Button>(ButtonKind::Chip, ab::genreLabel(g));
            chip->onClick = [name = std::string(g)] { ctx().router->navigate({RouteKind::Audiobooks, "genre:" + name}); };
        }
        layoutWrap(flow, 32);
        if (!query_.empty()) startSearch(query_);
        contentReady();
    }

    // A toolbar of Ghost buttons under the title (as on Podcastler), its first glyph in line with the title.
    static void layoutTools(ui::Box* row) {
        row->hitTestVisible = false;
        auto place = [](ui::Box& b, float width, bool apply) {
            float x = -12, y = 0;
            for (const auto& child : b.children()) {
                if (!child->visible()) continue;
                auto* btn = static_cast<Button*>(child.get());
                const float w = btn->naturalWidth();
                if (x > -12 && x + w > width + 12) {
                    x = -12;
                    y += gfx::metrics::pillH + 4;
                }
                if (apply) btn->setRect({x, y, w, gfx::metrics::pillH});
                x += w + 8;
            }
            return y + gfx::metrics::pillH;
        };
        row->onPreferredHeight = [row, place](float w) { return place(*row, w, false); };
        row->onLayout = [place](ui::Box& b) { place(b, b.rect().w, true); };
    }

    // "Kaldığın yerden" (books started, not finished) and "Kitaplığın" (the newest added).
    void buildStoreSections() {
        listeningSec_->clearChildren();
        std::vector<ab::Listening> going;
        for (const auto& l : ab::store().listening())
            if (!l.finished && going.size() < 12) going.push_back(l);
        listeningSec_->setVisible(!going.empty() && query_.empty());
        if (!going.empty()) {
            listeningSec_->add<SectionHeader>(tr(L"Kaldığın yerden"), toUpperTr(tr(L"Devam et")));
            auto* grid = addCardGrid(listeningSec_, 1);
            for (const auto& l : going) addBookCard(grid, l.book, listeningLine(l));
        }
        librarySec_->clearChildren();
        const auto& lib = ab::store().library();
        librarySec_->setVisible(!lib.empty() && query_.empty());
        if (!lib.empty()) {
            auto* h = librarySec_->add<SectionHeader>(tr(L"Kitaplığın"), i18n::number(static_cast<int64_t>(lib.size())), tr(L"Tümünü gör"));
            h->onLink = [] { ctx().router->navigate({RouteKind::Audiobooks, "library"}); };
            auto* grid = addCardGrid(librarySec_, 1);
            for (const auto& [s, at] : lib) addBookCard(grid, s);
        }
        scroll_->contentChanged();
    }

    void loadShelf(ui::Column* sec, ab::Order order) {
        sec->clearChildren();
        const std::string lang = browseLanguage();
        const bool popular = order == ab::Order::Popular;
        std::wstring meta = toUpperData(languageLabel(lang));
        auto* h = sec->add<SectionHeader>(popular ? tr(L"En çok dinlenenler") : tr(L"Yeni eklenenler"), meta, tr(L"Tümünü gör"));
        h->onLink = [popular] { ctx().router->navigate({RouteKind::Audiobooks, popular ? "popular" : "recent"}); };
        auto* grid = addCardGrid(sec, 2);
        auto* skeleton = sec->add<SkeletonCards>(1, cardMinCell());
        auto cts = cts_;
        async(
            Priority::Normal, life_.ref(), [order, lang, cts] { return ab::Client::shared().browse(order, lang == ab::kAnyLanguage ? std::string() : lang, 24, 1, cts->token()); },
            [this, sec, grid, skeleton, order](Result<std::vector<ab::Summary>> r) {
                sec->removeChild(skeleton);
                if (!r || r->empty()) {
                    errorState(sec, r ? std::wstring(tr(L"Sesli kitaplar yüklenemedi.")) : toWide(r.errorMessage()),
                               [this, sec, order, ref = life_.ref()] {
                                   Dispatcher::post([this, sec, order, ref] {
                                       if (!ref.expired()) loadShelf(sec, order);
                                   });
                               })
                        ->setCompact(true);
                } else {
                    for (const auto& s : *r) addBookCard(grid, s);
                }
                scroll_->contentChanged();
                invalidate();
            });
    }

    void scheduleSearch(const std::wstring& s) {
        query_ = s;
        if (!searchSec_) return;
        if (s.empty()) {
            pending_.clear();
            searchSec_->clearChildren();
            searchSec_->setVisible(false);
            buildStoreSections();
            return;
        }
        pending_ = s;
        pendingAt_ = ui::frame::realNow() + 450;
        invalidate();
    }

    void startSearch(const std::wstring& q) {
        std::string text = toUtf8(q);
        while (!text.empty() && text.back() == ' ') text.pop_back();
        if (text.empty() || !searchSec_) return;
        searchSec_->setVisible(true);
        listeningSec_->setVisible(false);
        librarySec_->setVisible(false);
        searchSec_->clearChildren();
        searchSec_->add<SectionHeader>(i18n::format(tr(L"“{}” için sonuçlar"), {toWide(text)}), L"LIBRIVOX · ARCHIVE.ORG");
        auto* skeleton = searchSec_->add<SkeletonCards>(1, cardMinCell());
        scroll_->contentChanged();
        searchLife_.renew();
        auto cts = cts_;
        async(
            Priority::High, searchLife_.ref(), [text, cts] { return ab::Client::shared().search(text, 60, cts->token()); },
            [this, skeleton](Result<std::vector<ab::Summary>> r) {
                searchSec_->removeChild(skeleton);
                if (!r) {
                    errorState(searchSec_, toWide(r.errorMessage()), [this, ref = life_.ref()] {
                        Dispatcher::post([this, ref] {
                            if (!ref.expired()) startSearch(query_);
                        });
                    })->setCompact(true);
                } else if (r->empty()) {
                    noResultsState(searchSec_, tr(L"Sesli kitap bulunamadı"));
                } else {
                    // The browse language's books first; a chip per language filters them.
                    hits_ = ab::preferLanguage(std::move(*r), browseLanguage());
                    addLanguageChips(searchSec_, hits_);
                    hitsGrid_ = addCardGrid(searchSec_, 0);
                    fillHits();
                }
                scroll_->contentChanged();
                invalidate();
            });
    }

    // "Tümü" + a chip per language of the results (the browse language first) when there are several.
    void addLanguageChips(ui::Column* parent, const std::vector<ab::Summary>& list) {
        chipLangs_.clear();
        chipLang_.clear();
        chips_ = nullptr;
        const auto counts = ab::languageCounts(list, browseLanguage());
        if (counts.size() < 2) return;
        std::vector<std::wstring> labels{tr(L"Tümü")};
        for (const auto& [lang, n] : counts) {
            labels.push_back(ab::nativeLanguageName(lang) + L" " + i18n::number(n));
            chipLangs_.push_back(lang);
        }
        chips_ = parent->add<ChipTabs>(std::move(labels), 0);
        chips_->onSelect = [this](int i) {
            chipLang_ = i <= 0 ? std::string() : chipLangs_[static_cast<size_t>(i - 1)];
            Dispatcher::post([this, ref = life_.ref()] {
                if (ref.expired()) return;
                if (view_ == View::Home) fillHits();
                else fillGrid();
            });
        };
    }

    void fillHits() {
        if (!hitsGrid_) return;
        hitsGrid_->clearChildren();
        for (const auto& s : ab::onlyLanguage(hits_, chipLang_)) addBookCard(hitsGrid_, s);
        scroll_->contentChanged();
        invalidate();
    }

    // ---- Lists: popular / recent (archive.org, paged), a genre (LibriVox, paged), the library ---------------------
    void buildList() {
        auto* c = resetContent(24.f);
        std::wstring title, kicker = toUpperTr(tr(L"Sesli kitaplar"));
        switch (view_) {
        case View::Popular: title = tr(L"En çok dinlenenler"); break;
        case View::Recent: title = tr(L"Yeni eklenenler"); break;
        case View::Genre:
            title = ab::genreLabel(arg_);
            kicker += L" · " + toUpperTr(tr(L"Tür"));
            break;
        default: title = tr(L"Kitaplığın"); break;
        }
        auto* top = c->add<PageTitle>(title, std::wstring(), kicker);
        auto* back = top->addAction(ButtonKind::Ghost, tr(L"Sesli kitaplar"), "arrow-back");
        back->onClick = [] { ctx().router->navigate({RouteKind::Audiobooks}); };
        if (view_ == View::Popular || view_ == View::Recent) addLanguageButton(top, true);
        if (view_ == View::Library) {
            const auto& lib = ab::store().library();
            if (lib.empty()) {
                emptyState(c, "book", tr(L"Kitaplığın boş"), tr(L"Bir kitabın sayfasında “Kitaplığa ekle”ye bas; burada toplanır."));
            } else {
                auto* grid = addCardGrid(c, 0);
                for (const auto& [s, at] : lib) addBookCard(grid, s);
            }
            contentReady();
            return;
        }
        listCol_ = c;
        chipsSlot_ = c->add<ui::Column>(0.f);
        grid_ = addCardGrid(c, 0);
        more_ = addLoadMore(c, [this] { loadPage(); });
        all_.clear();
        page_ = 0;
        exhausted_ = false;
        loadPage();
        contentReady();
    }

    void loadPage() {
        if (loading_ || exhausted_ || !grid_) return;
        loading_ = true;
        const int page = page_ + 1;
        setLoadMore(more_, page > 1, page > 1);   // the first page: placeholders instead
        auto* skeleton = page == 1 ? listCol_->add<SkeletonCards>(2, cardMinCell()) : nullptr;
        const View view = view_;
        const std::string arg = arg_, lang = browseLanguage();
        auto cts = cts_;
        async(
            Priority::High, life_.ref(),
            [view, arg, lang, page, cts]() -> std::vector<ab::Summary> {
                auto& client = ab::Client::shared();
                if (view == View::Genre) return client.genre(arg, ab::kPageRows, (page - 1) * ab::kPageRows, cts->token());
                return client.browse(view == View::Popular ? ab::Order::Popular : ab::Order::Recent,
                                     lang == ab::kAnyLanguage ? std::string() : lang, ab::kPageRows, page, cts->token());
            },
            [this, skeleton, page](Result<std::vector<ab::Summary>> r) {
                loading_ = false;
                if (skeleton) listCol_->removeChild(skeleton);
                if (!r) {
                    setLoadMore(more_, false, false);
                    if (page == 1)
                        errorState(listCol_, toWide(r.errorMessage()), [this, ref = life_.ref()] {
                            Dispatcher::post([this, ref] {
                                if (!ref.expired()) build();
                            });
                        });
                    else toast(tr(L"Sesli kitaplar yüklenemedi."), true);
                    scroll_->contentChanged();
                    return;
                }
                page_ = page;
                // archive.org's pages count its items, not the books among them: a short page can still be followed.
                exhausted_ = r->empty();
                for (auto& s : *r)
                    if (std::none_of(all_.begin(), all_.end(), [&](const ab::Summary& o) { return o.id == s.id; })) all_.push_back(std::move(s));
                if (page == 1 && all_.empty()) {
                    emptyState(listCol_, "book", tr(L"Sesli kitap bulunamadı"), {});
                    setLoadMore(more_, false, false);
                    scroll_->contentChanged();
                    return;
                }
                if (view_ == View::Genre) {   // LibriVox's genres mix languages: the browse language first, chips to filter
                    all_ = ab::preferLanguage(std::move(all_), browseLanguage());
                    chipsSlot_->clearChildren();
                    const std::string keep = chipLang_;
                    addLanguageChips(chipsSlot_, all_);
                    if (chips_ && !keep.empty())
                        for (size_t i = 0; i < chipLangs_.size(); ++i)
                            if (chipLangs_[i] == keep) {
                                chipLang_ = keep;
                                chips_->select(static_cast<int>(i) + 1, false);
                            }
                }
                fillGrid();
                setLoadMore(more_, !exhausted_, false);
            });
    }

    void fillGrid() {
        if (!grid_) return;
        grid_->clearChildren();
        for (const auto& s : ab::onlyLanguage(all_, chipLang_)) addBookCard(grid_, s);
        scroll_->contentChanged();
        invalidate();
    }

    // ---- Book -------------------------------------------------------------------------------------------------------
    void buildBookLoading() {
        if (const Known* k = knownBook(arg_, false)) return buildBook(*k);
        showSkeleton(8);
        const std::string id = arg_;
        auto cts = cts_;
        async(
            Priority::High, life_.ref(), [id, cts] { return ab::Client::shared().book(id, false, cts->token()); },
            [this](Result<ab::Book> r) {
                if (!r) {
                    std::wstring msg = toWide(r.errorMessage());
                    if (r.errorMessage().find("no such book") != std::string::npos) msg = tr(L"Bu kitap LibriVox'ta bulunamadı.");
                    showError(friendlyError(msg), [this] { build(); });
                    return;
                }
                buildBook(rememberBook(std::move(*r)));
            });
    }

    void buildBook(const Known& k) {
        book_ = k.book;
        sections_ = k.sections;
        auto* c = resetContent(24.f);
        header_ = c->add<BookHeader>();
        header_->setBook(*book_);
        header_->isPlaying = [id = book_->id] { return playingBook(id) && ctx().player->isPlaying(); };
        header_->play_->onClick = [this] {
            if (playingBook(book_->id)) return ctx().player->togglePause();
            if (const Known* kb = knownBook(book_->id, false)) playBook(*kb);
        };
        header_->library_->onClick = [this] {
            auto& st = ab::store();
            const bool in = st.inLibrary(book_->id);
            if (in) st.remove(book_->id);
            else st.add(*book_, nowUnix());
            toast(in ? tr(L"Kitaplığından kaldırıldı") : tr(L"Kitaplığa eklendi"));
        };
        header_->download_->onClick = [this] {
            if (allDownloaded()) {
                ui::Dialog::confirm(ctx().window, tr(L"İndirilen bölümler silinsin mi?"), toWide(book_->title), tr(L"Sil"),
                                    [list = sections_] { deleteEpisodeDownloads(list); }, true);
                return;
            }
            downloadEpisodes(sections_);
            syncHeader();
        };
        header_->more_->onClick = [this] { openBookMenu(); };
        // The sections under "İçindekiler" (a book's word for them: "bölüm" alone is a podcast's episode elsewhere).
        auto* toc = c->add<SectionHeader>(tr(L"İçindekiler"), i18n::number(static_cast<int64_t>(sections_.size())));
        list_ = c->add<SectionList>();
        c->setSpacingBefore(list_, 8);
        list_->setBook(k);
        if (sections_.empty()) emptyState(c, "book", tr(L"Bu kitabın henüz dinlenebilir bölümü yok."), {})->setCompact(true);
        buildAbout(c);
        attachHeader(header_, toc);
        syncHeader();
        syncHeaderPlay();
        contentReady();
    }

    // "Kitap hakkında": the whole description, the facts, LibriVox's page and the text it was read from.
    void buildAbout(ui::Column* c) {
        auto* sec = c->add<ui::Column>(12.f);
        c->setSpacingBefore(sec, gfx::metrics::sectionGap);
        sec->add<SectionHeader>(tr(L"Kitap hakkında"));
        if (!book_->description.empty()) {
            auto* d = sec->add<ui::Label>(toWide(book_->description), type::bodyL, ui::Tone::Secondary);
            d->setWrap(true);
        }
        std::wstring facts;
        auto add = [&facts](const std::wstring& label, const std::wstring& value) {
            if (value.empty()) return;
            facts += (facts.empty() ? L"" : L"  ·  ") + i18n::format(label, {value});
        };
        std::wstring authors;
        for (const auto& a : book_->authors) authors += (authors.empty() ? L"" : L", ") + authorText(a);
        add(tr(L"Yazar: {}"), authors);
        std::wstring translators;
        for (const auto& t : book_->translators) translators += (translators.empty() ? L"" : L", ") + toWide(t);
        add(tr(L"Çeviren: {}"), translators);
        std::wstring genres;
        for (const auto& g : book_->genres) genres += (genres.empty() ? L"" : L", ") + ab::genreLabel(g);
        add(tr(L"Tür: {}"), genres);
        if (!book_->language.empty()) add(tr(L"Dil: {}"), ab::nativeLanguageName(book_->language));
        if (!facts.empty()) {
            auto* f = sec->add<ui::Label>(facts, type::caption, ui::Tone::Tertiary);
            f->setWrap(true);
        }
        auto* note = sec->add<ui::Label>(tr(L"LibriVox gönüllülerinin seslendirdiği bu kayıt kamu malıdır: ücretsiz dinleyebilir, indirebilir ve paylaşabilirsin."),
                                         type::caption, ui::Tone::Tertiary);
        note->setWrap(true);
        auto* links = sec->add<ui::Box>();
        if (!book_->librivoxUrl.empty()) {
            auto* b = links->add<Button>(ButtonKind::Ghost, tr(L"LibriVox'ta aç"), "external-link");
            b->onClick = [url = book_->librivoxUrl] { sysopen::url(url); };
        }
        if (!book_->textUrl.empty()) {
            auto* b = links->add<Button>(ButtonKind::Ghost, tr(L"Metni aç"), "external-link");
            b->onClick = [url = book_->textUrl] { sysopen::url(url); };
        }
        layoutTools(links);
        if (links->children().empty()) links->setVisible(false);
    }

    void openBookMenu() {
        const Rect b = header_->more_->toWindow(header_->more_->rect());
        std::vector<ui::MenuItem> items;
        items.push_back({tr(L"Baştan başlat"), "prev", L"", [this] {
                             if (const Known* k = knownBook(book_->id, false)) playSections(*k, 0);
                         }});
        if (const auto r = ab::resumePoint(sections_, podcast::store()); r.started && !r.finished)
            items.push_back({tr(L"Kaldığın bölümü göster"), "arrow-forward", L"", [this, index = r.index] {
                                 if (list_) scroll_->scrollTo(std::max(0.f, list_->sectionRect(index).y - rect().y - 120), true);
                             }});
        items.push_back(ui::MenuItem::sep());
        if (!allDownloaded()) items.push_back({tr(L"Tümünü indir"), "download", L"", [this] { downloadEpisodes(sections_); }});
        if (anyDownloaded()) {
            ui::MenuItem del{tr(L"İndirilenleri sil"), "trash", L"", [list = sections_] { deleteEpisodeDownloads(list); }};
            del.destructive = true;
            items.push_back(std::move(del));
        }
        if (ab::store().listeningTo(book_->id))
            items.push_back({tr(L"“Kaldığın yerden”den kaldır"), "close", L"", [id = book_->id] { ab::store().forget(id); }});
        items.push_back(ui::MenuItem::sep());
        if (!book_->librivoxUrl.empty())
            items.push_back({tr(L"LibriVox'ta aç"), "external-link", L"", [url = book_->librivoxUrl] { sysopen::url(url); }});
        items.push_back({tr(L"Bağlantıyı kopyala"), "link", L"", [url = book_->librivoxUrl.empty() ? book_->feedUrl() : book_->librivoxUrl] {
                             copyText(toWide(url));
                             toast(tr(L"Adres kopyalandı"));
                         }});
        items.push_back({tr(L"Yenile"), "refresh", L"", [this] {
                             const std::string id = book_->id;
                             knownBooks().erase(id);
                             static Lifetime life;
                             async(Priority::High, life.ref(), [id] { return ab::Client::shared().book(id, true); },
                                   [this, ref = subs_.ref()](Result<ab::Book> r) {
                                       if (!r) {
                                           toast(tr(L"Kitap yüklenemedi. Bağlantını kontrol edip tekrar dene."), true);
                                           return;
                                       }
                                       rememberBook(std::move(*r));
                                       if (!ref.expired()) build();
                                   });
                         }});
        ui::Menu::open(ctx().window, {b.x, b.bottom() + 4}, std::move(items));
    }

    bool allDownloaded() const {
        return !sections_.empty() && std::all_of(sections_.begin(), sections_.end(), [](const Episode& e) { return episodeDownloaded(e.id()); });
    }
    bool anyDownloaded() const {
        return std::any_of(sections_.begin(), sections_.end(), [](const Episode& e) { return episodeDownloaded(e.id()); });
    }

    void syncHeader() {
        if (!header_ || !book_) return;
        header_->setInLibrary(ab::store().inLibrary(book_->id));
        const bool running =
            std::any_of(sections_.begin(), sections_.end(), [](const Episode& e) { return episodeDownloadProgress(e.id()).has_value(); });
        header_->setDownloads(allDownloaded(), running);
        const auto r = ab::resumePoint(sections_, podcast::store());
        if (!r.started) {
            header_->setProgress({}, -1);
        } else {
            const auto p = ab::progressOf(sections_, podcast::store());
            std::wstring text;
            if (r.finished) text = toUpperTr(tr(L"Bitti"));
            else {
                text = toUpperTr(i18n::format(tr(L"Bölüm {} / {}"), {std::to_wstring(r.index + 1), std::to_wstring(sections_.size())}));
                if (p.leftMs() > 0) text += L" · " + toUpperTr(i18n::format(tr(L"{} kaldı"), {totalDuration(p.leftMs())}));
            }
            header_->setProgress(text, p.totalMs > 0 ? static_cast<float>(static_cast<double>(p.heardMs) / static_cast<double>(p.totalMs)) : 0.f);
        }
    }

    void syncHeaderPlay() {
        if (!header_ || !book_) return;
        header_->play_->setPlaying(playingBook(book_->id) && ctx().player->isPlaying());
    }

    View view_ = View::Home;
    std::string arg_;
    std::wstring query_, pending_;
    double pendingAt_ = 0;
    ui::TextBox* searchBox_ = nullptr;
    ui::Column *body_ = nullptr, *searchSec_ = nullptr, *listeningSec_ = nullptr, *librarySec_ = nullptr, *popularSec_ = nullptr,
               *recentSec_ = nullptr;
    std::vector<ab::Summary> hits_;
    ui::Grid* hitsGrid_ = nullptr;
    ChipTabs* chips_ = nullptr;
    std::vector<std::string> chipLangs_;
    std::string chipLang_;
    // Lists.
    ui::Column *listCol_ = nullptr, *chipsSlot_ = nullptr;
    ui::Grid* grid_ = nullptr;
    Button* more_ = nullptr;
    std::vector<ab::Summary> all_;
    int page_ = 0;
    bool loading_ = false, exhausted_ = false;
    // Book.
    std::shared_ptr<const ab::Book> book_;
    std::vector<Episode> sections_;
    BookHeader* header_ = nullptr;
    SectionList* list_ = nullptr;
    bool rebuildPosted_ = false;
    std::shared_ptr<CancelSource> cts_ = std::make_shared<CancelSource>();
    Lifetime subs_, searchLife_;
};

// ===================================================================================================
// Wiring: where each book is (audiobooks.json), from the section playing.

void syncListening() {
    auto* p = ctx().player;
    const auto* cur = p ? p->current() : nullptr;
    if (!cur || !catalog::isPodcastId(cur->id)) return;
    const std::string bookId = audiobookOf(cur->id);
    if (bookId.empty()) return;
    const Known* k = knownBook(bookId, true);
    if (!k) return;
    size_t index = 0;
    while (index < k->sections.size() && k->sections[index].id() != cur->id) ++index;
    if (index >= k->sections.size()) return;
    const auto status = p->status();
    const bool live = status == player::Status::Playing || status == player::Status::Paused;
    const auto prog = ab::progressOf(k->sections, podcast::store(), live ? cur->id : std::string(), live ? p->positionMs() : 0);
    ab::store().setListening(*k->book, index, k->sections.size(), prog.leftMs(), prog.done == k->sections.size(), nowUnix());
}

} // namespace

// ===================================================================================================
// Pieces other screens use (AudiobookUi.h)

std::string audiobookOf(const std::string& trackId) { return ab::bookOfEpisode(podcast::store(), trackId); }

bool playingAudiobook() {
    const auto* t = ctx().player ? ctx().player->current() : nullptr;
    return t && !audiobookOf(t->id).empty();
}

void openAudiobook(const std::string& bookId) { ctx().router->navigate({RouteKind::Audiobooks, "book:" + bookId}); }

void resumeAudiobook(const std::string& bookId) {
    if (playingBook(bookId)) {
        if (!ctx().player->isPlaying()) ctx().player->togglePause();
        return;
    }
    withBook(bookId, [](const Known& k) { playBook(k); });
}

void playAudiobookSection(const Episode& section) {
    const std::string bookId = ab::bookIdOfFeed(section.feedUrl);
    if (bookId.empty()) return;
    withBook(bookId, [id = section.id()](const Known& k) {
        size_t i = 0;
        while (i < k.sections.size() && k.sections[i].id() != id) ++i;
        playSections(k, i < k.sections.size() ? i : 0);
    });
}

void devPlayAudiobook(const std::string& bookId, int section) {
    ST_LOG_INFO("audiobooks", "dev: book {} from {}", bookId, section < 0 ? std::string("where its listener is") : std::to_string(section));
    if (section < 0) return resumeAudiobook(bookId);
    withBook(bookId, [section](const Known& k) { playSections(k, static_cast<size_t>(section)); });
}

void addAudiobookResults(ui::Column* c, const std::wstring& query, const std::function<void(ui::Widget*)>& nav,
                         std::function<void()> landed) {
    // The answers of this session's searches (the newest 16), and the one in flight.
    struct Answer {
        std::wstring query;
        std::vector<ab::Summary> books;
        std::wstring error;   // non-empty: failed
    };
    static std::deque<Answer> answers;
    static std::wstring inFlight;
    static Lifetime life;
    std::string text = toUtf8(query);
    while (!text.empty() && text.back() == ' ') text.pop_back();

    auto* h = c->add<SectionHeader>(tr(L"Sesli kitaplar"), L"LIBRIVOX", tr(L"Sesli kitaplarda aç"));
    h->onLink = [text] { ctx().router->navigate({RouteKind::Audiobooks, "search:" + text}); };
    const auto it = std::find_if(answers.begin(), answers.end(), [&](const Answer& a) { return a.query == query; });
    if (it == answers.end()) {
        c->add<SkeletonCards>(2, cardMinCell());
        if (inFlight == query || text.empty()) return;
        inFlight = query;
        life.renew();
        async(Priority::High, life.ref(), [text] { return ab::Client::shared().search(text, 60); },
              [query, landed = std::move(landed)](Result<std::vector<ab::Summary>> r) {
                  inFlight.clear();
                  Answer a{query, {}, {}};
                  if (r) a.books = std::move(*r);
                  else a.error = toWide(r.errorMessage());
                  answers.push_front(std::move(a));
                  if (answers.size() > 16) answers.pop_back();
                  if (landed) landed();
              });
        return;
    }
    if (!it->error.empty()) {
        errorState(c, it->error, [query, landed] {
            Dispatcher::post([query, landed] {   // the button goes with the rebuild
                std::erase_if(answers, [&](const Answer& a) { return a.query == query; });
                if (landed) landed();
            });
        })->setCompact(true);
        return;
    }
    if (it->books.empty()) {
        noResultsState(c, tr(L"Sesli kitap bulunamadı"));
        return;
    }
    auto* grid = addCardGrid(c, 0);
    for (const auto& s : ab::preferLanguage(it->books, browseLanguage())) {
        auto* card = addBookCard(grid, s);
        if (nav) nav(card);
    }
}

std::unique_ptr<Page> makeAudiobooksPage(const std::string& id) { return std::make_unique<AudiobooksPage>(id); }

void initAudiobooks() {
    auto& client = ab::Client::shared();
    client.setUserAgent("ShadeTube/" + updater::currentVersion() + " (+https://github.com/shadesofdeath/ShadeTube)");
    client.setCacheDir(paths::cacheDir() / L"audiobooks");
    ab::store().load(paths::appData() / L"audiobooks.json");
    ctx().trackChangedHooks.push_back([](const catalog::Track&) { syncListening(); });
    static int64_t lastSave = 0;
    ctx().housekeepingHooks.push_back([] {
        if (playingAudiobook()) syncListening();
        if (ab::store().dirty() && steadyMs() - lastSave >= 30'000) {
            lastSave = steadyMs();
            ab::store().save();
        }
    });
    ctx().persistHooks.push_back([] {
        syncListening();
        ab::store().saveIfDirty();
    });
}

} // namespace st::app
