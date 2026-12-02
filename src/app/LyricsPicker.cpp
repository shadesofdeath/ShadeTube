#include "app/LyricsPicker.h"

#include "app/AppContext.h"
#include "app/Components.h"
#include "app/PageWidgets.h"
#include "app/InternetRadio.h"
#include "app/LyricsService.h"
#include "app/LyricsSync.h"
#include "app/Source.h"
#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "lyrics/Lyrics.h"
#include "lyrics/WordSources.h"
#include "musicbrainz/Parse.h"
#include "ui/Layout.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#ifdef _WIN32
#include <shobjidl.h>
#include <wrl/client.h>
#else
#include "ui/FileDialog.h"
#endif

#include <algorithm>
#include <future>
#include <memory>

namespace st::app {

using gfx::accent;
using gfx::colors;
#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif
using Kind = lyrics::Choice::Kind;
namespace type = gfx::type;

namespace {

constexpr float kListH = 336;

// "+12 sn fark" / "−3 sn fark" / "Süre aynı" against the song's length; "" when either is unknown.
std::wstring durationHint(int hitSec, int songSec) {
    if (hitSec <= 0 || songSec <= 0) return {};
    const int d = hitSec - songSec;
    if (std::abs(d) <= 1) return tr(L"Süre aynı");
    return i18n::format(tr(L"{} sn fark"), {(d > 0 ? L"+" : L"−") + std::to_wstring(std::abs(d))});
}

// .lrc / .txt picker (IFileOpenDialog) owned by the main window. Modal: call it posted (outside a widget event).
std::wstring pickLyricsFile() {
#ifndef _WIN32
    ui::filedialog::Options o;
    o.title = tr(L"Söz dosyası seç");
    o.filters = {{tr(L"Şarkı sözleri (.lrc, .txt)"), {L"*.lrc", L"*.txt"}}, {tr(L"Tüm dosyalar"), {L"*"}}};
    const auto files = ui::filedialog::open(ctx().window, o);
    return files.empty() ? std::wstring() : files[0].wstring();
#else
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    const std::wstring files = tr(L"Şarkı sözleri (.lrc, .txt)"), all = tr(L"Tüm dosyalar");
    const COMDLG_FILTERSPEC types[] = {{files.c_str(), L"*.lrc;*.txt"}, {all.c_str(), L"*.*"}};
    dlg->SetFileTypes(2, types);
    const std::wstring title = tr(L"Söz dosyası seç");
    dlg->SetTitle(title.c_str());
    if (dlg->Show(ctx().window ? ctx().window->hwnd() : nullptr) != S_OK) return {};
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path) return {};
    std::wstring file = path;
    CoTaskMemFree(path);
    return file;
#endif
}

// The file picker, then the copy into the profile (worker), then the choice.
void loadLyricsFile(const std::string& trackId) {
    Dispatcher::post([trackId] {
        const std::wstring path = pickLyricsFile();
        if (path.empty()) return;
        auto keep = std::make_shared<Lifetime>();
        async(Priority::High, keep->ref(), [trackId, path] { return lyrics::Offsets::get().importFile(trackId, path); },
              [keep, trackId](Result<std::string> r) {
                  if (!r || r->empty()) {
                      toast(tr(L"Bu dosyada kullanılabilir söz bulunamadı."), true);
                      return;
                  }
                  lyrics::Choice c;
                  c.kind = Kind::File;
                  c.file = *r;
                  setLyricsChoice(trackId, c);
                  toast(tr(L"Sözler dosyadan yüklendi"));
              });
    });
}

// One result (an LRCLIB record or a word-level source's lyrics): "title — artist", the source · album · length · the
// difference to the song, the kind, a preview of the text.
class HitRow : public ui::Widget {
public:
    HitRow(const lyrics::SearchHit& h, int songSec, bool current) : hit_(h), current_(current) {
        focusable = true;
        title_ = gfx::Text(toWide(h.title) + (h.artist.empty() ? L"" : L" — " + toWide(h.artist)), type::body);
        std::wstring meta = h.lyrics.source.empty() ? std::wstring() : lyricsSourceName(h.lyrics.source);
        if (!h.album.empty()) meta += (meta.empty() ? L"" : L" · ") + toWide(h.album);
        if (h.durationSec > 0) meta += (meta.empty() ? L"" : L" · ") + ui::formatDuration(int64_t{h.durationSec} * 1000);
        if (const std::wstring hint = durationHint(h.durationSec, songSec); !hint.empty()) meta += L" · " + hint;
        meta_ = gfx::Text(meta, type::caption);
        far_ = songSec > 0 && h.durationSec > 0 && std::abs(h.durationSec - songSec) > 5;
        const std::wstring kindLabel = h.instrumental              ? tr(L"Enstrümantal")
                                       : h.lyrics.wordSynced()   ? tr(L"Kelime kelime")
                                       : h.synced                ? tr(L"Senkronize")
                                                                 : tr(L"Düz metin");
        gfx::TextOptions centered;
        centered.align = gfx::TextAlign::Center;
        badge_ = gfx::Text(toUpperTr(current ? std::wstring(tr(L"Şu an")) + L" · " + kindLabel : kindLabel), type::monoBadge,
                           centered);
        preview_ = gfx::Text(h.instrumental ? std::wstring() : toWide(lyrics::previewText(h.lyrics)), type::caption);
        setTooltip(toWide(lyrics::previewText(h.lyrics, 4)));
    }
    std::function<void()> onPick;

    bool activatable() const override { return true; }
    bool onActivate() override {
        if (!onPick) return false;
        const auto pick = onPick;   // closes the dialog
        pick();
        return true;
    }
    float preferredHeight(float) override { return preview_.empty() ? 56.f : 74.f; }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (rect().contains(e.pos) && onPick) {
            const auto pick = onPick;
            pick();
        }
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    LPCWSTR cursor() const override { return IDC_HAND; }
    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        if (current_) {
            c.fillRect(r, accent().tint12);
            c.fillRect({r.x, r.y, 2, r.h}, accent().base);
        } else {
            c.fillRect(r, col.overlayHover.mulAlpha(hover_));
        }
        const float bw = std::ceil(badge_.measure().w) + 14;
        const float x = r.x + 12, w = std::max(40.f, r.w - 24 - bw - 12);
        c.text(title_, {x, r.y + 9, w, 20}, current_ ? accent().base : col.fgPrimary, gfx::VAlign::Center);
        // The kind as a small outlined tag on the right (the accent for synced lyrics).
        const Rect tag{r.right() - 12 - bw, r.y + 10, bw, 18};
        const Color tagColor = hit_.synced ? accent().base : col.fgTertiary;
        c.strokeRounded(tag, gfx::radii().badge, tagColor.withAlpha(0.6f));
        c.text(badge_, tag, tagColor, gfx::VAlign::Center);
        c.text(meta_, {x, r.y + 30, r.w - 24, 16}, far_ ? col.warning : col.fgSecondary, gfx::VAlign::Center);
        if (!preview_.empty()) c.text(preview_, {x, r.y + 49, r.w - 24, 16}, col.fgTertiary, gfx::VAlign::Center);
    }

private:
    lyrics::SearchHit hit_;
    bool current_;
    bool far_ = false;
    gfx::Text title_, meta_, badge_, preview_;
    ui::Anim hover_;
};

// The dialog's content: the query field, the results (or what happened), the other choices.
class PickerBody : public ui::Widget {
public:
    PickerBody(const catalog::Track& t, int64_t shownId, ui::Dialog* dialog) : track_(t), shownId_(shownId), dialog_(dialog) {
        choice_ = lyricsChoice(t.id);
        query_ = add<ui::TextBox>(ui::TextBox::Look::Field, tr(L"Şarkı ya da sanatçı ara"));
        std::string q = mb::detail::searchableTitle(t.name);
        if (!t.artists.empty() && !t.artists[0].name.empty()) q = t.artists[0].name + " " + q;
        query_->setText(toWide(q));
        initialQuery_ = query_->text();
        query_->onSubmit = [this](const std::wstring& text) { search(text); };
        scroll_ = add<ui::ScrollView>();
        list_ = scroll_->setContent<ui::Column>(2.f);
        status_ = add<ui::Label>(std::wstring(), type::secondary, ui::Tone::Tertiary);
        status_->setWrap(true);
        // The other choices.
        const bool spotify = t.id.rfind("spotify:track:", 0) == 0 && source::activeApi();
        if (spotify) {
            spotify_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Spotify'ın sözleri"));
            spotify_->setTooltip(tr(L"Spotify'ın bu şarkı için verdiği sözleri kullan"));
            spotify_->setActive(choice_.kind == Kind::Spotify);
            spotify_->onClick = [this] { pick(lyrics::Choice{Kind::Spotify}, tr(L"Sözler: Spotify")); };
        }
        file_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Dosyadan yükle…"));
        file_->setTooltip(tr(L"Bilgisayarındaki bir .lrc ya da .txt dosyasını kullan"));
        file_->setActive(choice_.kind == Kind::File);
        file_->onClick = [this] {
            const std::string id = track_.id;
            dialog_->close();
            loadLyricsFile(id);
        };
        none_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Söz yok"));
        none_->setTooltip(tr(L"Bu şarkıda söz gösterme"));
        none_->setActive(choice_.kind == Kind::None);
        none_->onClick = [this] { pick(lyrics::Choice{Kind::None}, tr(L"Bu şarkıda söz gösterilmeyecek")); };
        // Time them by hand (app/LyricsSync): the plain or badly timed lyrics, tapped along with the song.
        if (lyricsSyncAvailable(t)) {
            sync_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Senkronla…"), "clock");
            sync_->setTooltip(tr(L"Sözleri şarkıyla birlikte kendin zamanla (söz senkronlayıcı)"));
            sync_->onClick = [this] {
                const catalog::Track t = track_;
                dialog_->close();
                Dispatcher::post([t] { showLyricsSync(t); });   // after the picker has gone
            };
        }
        search(query_->text());
    }
    ~PickerBody() override { life_.renew(); }

    ui::TextBox* field() const { return query_; }
    float preferredHeight(float) override { return 40 + 12 + kListH + 16 + 36; }
    void layout() override {
        const Rect r = rect();
        query_->setRect({0, 0, r.w, 40});
        const Rect list{0, 52, r.w, kListH};
        scroll_->setRect(list);
        status_->setRect({4, list.y + 8, r.w - 8, 40});
        float x = 0;
        const float y = list.bottom() + 16;
        for (auto* b : {spotify_, file_, none_, sync_}) {
            if (!b) continue;
            const float w = std::ceil(b->naturalWidth());
            b->setRect({x, y, w, 36});
            x += w + 8;
        }
    }
    void paint(Canvas& c) override {
        // The list's frame, like the other pickers' lists.
        c.strokeRounded(scroll_->rect(), gfx::radii().field, colors().hairDefault);
        paintChildren(c);
    }

private:
    using Hits = std::optional<std::vector<lyrics::SearchHit>>;   // nullopt = the source(s) couldn't be reached

    // LRCLIB's search and the word-level sources switched on (Ayarlar › Şarkı sözleri, in their order, asked at once)
    // run side by side; each part shows when it arrives: the word-level results above LRCLIB's.
    void search(const std::wstring& text) {
        life_.renew();
        lrclib_.reset();
        words_.reset();
        lrclibDone_ = wordsDone_ = false;
        showResults();
        const int songSec = track_.durationMs / 1000;
        async(Priority::High, life_.ref(),
              [q = toUtf8(text), songSec] {
                  auto hits = lyrics::search(q);
                  if (hits) lyrics::rankHits(*hits, songSec);
                  return hits;
              },
              [this](Result<Hits> r) {
                  lrclibDone_ = true;
                  if (r) lrclib_ = std::move(*r);
                  showResults();
              });
        std::vector<std::string> sources;
        for (const auto& id : lyrics::enabledSources(Settings::get().lyricsSources))
            if (lyrics::isWordSource(id)) sources.push_back(id);
        if (sources.empty()) {
            wordsDone_ = true;
            words_ = std::vector<lyrics::SearchHit>{};
            return;
        }
        // The text as first filled in: the track's own title / artist / length (the better match); else the words typed.
        const std::string typed = text == initialQuery_ ? std::string() : toUtf8(text);
        async(Priority::High, life_.ref(),
              [q = lyricsQueryFor(track_), typed, sources]() -> Hits {
                  std::vector<std::future<Hits>> jobs;
                  for (const auto& id : sources)
                      jobs.push_back(std::async(std::launch::async, [&q, &typed, id] { return lyrics::searchWordSource(id, q, typed); }));
                  std::vector<lyrics::SearchHit> out;
                  bool reached = false;
                  for (auto& j : jobs) {
                      Hits h = j.get();
                      if (!h) continue;
                      reached = true;
                      for (auto& x : *h) out.push_back(std::move(x));
                  }
                  if (!reached) return std::nullopt;
                  return out;
              },
              [this](Result<Hits> r) {
                  wordsDone_ = true;
                  if (r) words_ = std::move(*r);
                  showResults();
              });
    }

    // The list as far as the answers go: placeholders while nothing has come, the rows (and a placeholder for the
    // part still asked), or the compact error / no-result state once both are in.
    void showResults() {
        list_->clearChildren();
        status_->setVisible(false);
        const int songSec = track_.durationMs / 1000;
        const auto rowsOf = [](const Hits& h) { return h ? h->size() : size_t{0}; };
        const size_t rows = rowsOf(words_) + rowsOf(lrclib_);
        if (rows == 0 && !(lrclibDone_ && wordsDone_)) {
            list_->add<SkeletonLines>(5, 52.f);
        } else if (rows == 0) {
            if (!lrclib_ && !words_) {
                auto* p = list_->add<MessagePanel>("offline", tr(L"Söz kaynaklarına ulaşılamadı. Bağlantını kontrol et."),
                                                   std::wstring(), tr(L"Tekrar dene"), [this, ref = life_.ref()] {
                                                       Dispatcher::post([this, ref] {   // after the click
                                                           if (!ref.expired()) search(query_->text());
                                                       });
                                                   });
                p->setTone(MessagePanel::Tone::Offline).setCompact(true);
            } else {
                noResultsState(list_, tr(L"Sonuç bulunamadı. Aramayı değiştirip tekrar dene."));
            }
        } else {
            bool sourceMarked = false;   // the picked source's first result is the one shown
            if (words_)
                for (const auto& h : *words_) {
                    const bool current = choice_.kind == Kind::Source && !sourceMarked && h.lyrics.source == choice_.source;
                    sourceMarked = sourceMarked || current;
                    auto* row = list_->add<HitRow>(h, songSec, current);
                    row->onPick = [this, h] { pickSource(h); };
                }
            if (!wordsDone_ || !lrclibDone_) list_->add<SkeletonLines>(1, 52.f);
            const int64_t current = choice_.kind == Kind::Lrclib ? choice_.lrclibId : choice_.kind == Kind::Auto ? shownId_ : 0;
            if (lrclib_)
                for (const auto& h : *lrclib_) {
                    auto* row = list_->add<HitRow>(h, songSec, h.id == current);
                    row->onPick = [this, h] { pickRecord(h); };
                }
        }
        scroll_->contentChanged();
        requestLayout();
        invalidate();
    }

    void pick(const lyrics::Choice& c, const std::wstring& note) {
        const std::string id = track_.id;
        dialog_->close();
        setLyricsChoice(id, c);
        toast(note);
    }

    // The record's lyrics go into the cache first (no second request), then the choice.
    void pickRecord(const lyrics::SearchHit& h) {
        const std::string id = track_.id;
        dialog_->close();
        auto keep = std::make_shared<Lifetime>();
        async(Priority::High, keep->ref(),
              [h] {
                  lyrics::rememberRecord(h);
                  return Unit{};
              },
              [keep, id, recordId = h.id](Result<Unit>) {
                  lyrics::Choice c;
                  c.kind = Kind::Lrclib;
                  c.lrclibId = recordId;
                  setLyricsChoice(id, c);
                  toast(tr(L"Sözler güncellendi"));
              });
    }

    // A word-level source's lyrics: cached as picked (no second request), then the choice.
    void pickSource(const lyrics::SearchHit& h) {
        const std::string id = track_.id;
        const std::string key = lyricsQueryFor(track_).cacheKey;
        dialog_->close();
        auto keep = std::make_shared<Lifetime>();
        async(Priority::High, keep->ref(),
              [h, key] {
                  lyrics::rememberSourcePick(key, h);
                  return Unit{};
              },
              [keep, id, source = h.lyrics.source](Result<Unit>) {
                  lyrics::Choice c;
                  c.kind = Kind::Source;
                  c.source = source;
                  setLyricsChoice(id, c);
                  toast(tr(L"Sözler güncellendi"));
              });
    }

    catalog::Track track_;
    std::wstring initialQuery_;
    Hits lrclib_, words_;
    bool lrclibDone_ = false, wordsDone_ = false;
    int64_t shownId_;
    ui::Dialog* dialog_;
    lyrics::Choice choice_;
    ui::TextBox* query_;
    ui::ScrollView* scroll_;
    ui::Column* list_;
    ui::Label* status_;
    ui::Button* spotify_ = nullptr;
    ui::Button* file_ = nullptr;
    ui::Button* none_ = nullptr;
    ui::Button* sync_ = nullptr;
    Lifetime life_;
};

} // namespace

void showLyricsPicker(const catalog::Track& t, int64_t shownLrclibId) {
    if (radio::isStationId(t.id) || catalog::isPodcastId(t.id) || t.id.empty() || !ctx().window) return;
    auto* d = ui::Dialog::open(ctx().window, tr(L"Yanlış sözler mi?"),
                               i18n::format(tr(L"\"{}\" için söz kaynaklarında bulunan sözler. Seçtiğin sözler bu "
                                               L"şarkı için hatırlanır; zamanlama ayarı sıfırlanır."),
                                            {toWide(t.name)}),
                               640);
    if (!d) return;
    auto* body = d->body()->add<PickerBody>(t, shownLrclibId, d);
    if (lyricsChoice(t.id).kind != Kind::Auto) {
        const std::string id = t.id;
        d->addLeadingButton(tr(L"Otomatik seçime dön"), ui::ButtonKind::Ghost, [id] {
            setLyricsChoice(id, lyrics::Choice{});
            toast(tr(L"Sözler yeniden otomatik seçiliyor"));
        });
    }
    d->addButton(tr(L"Kapat"), ui::ButtonKind::Ghost, {});
    body->field()->focus();
}

} // namespace st::app
