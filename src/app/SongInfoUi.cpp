// "Şarkı hakkında": the dialog (see SongInfoUi.h).
#include "app/SongInfoUi.h"

#include "app/AppContext.h"
#include "app/Components.h"
#include "app/InternetRadio.h"
#include "app/LyricSearch.h"
#include "app/PageWidgets.h"
#include "app/Router.h"
#include "app/SongInfo.h"
#include "app/Source.h"
#include "app/SystemOpen.h"
#include "catalog/TrackKind.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "musicbrainz/Parse.h"
#include "ui/Layout.h"
#include "ui/Popups.h"

#ifdef _WIN32
#include <shellapi.h>
#else
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <memory>

namespace st::app {

using lyrics::Relation;
using lyrics::RelatedSong;
using lyrics::SongFacts;
using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {

void openUrl(const std::string& url) {
    if (url.rfind("https://", 0) == 0) sysopen::url(url);
}

// One related song: its cover (when the source has one), the title over "artist · year", and a note while it is
// looked up / when the catalog doesn't have it. Enter / a click looks it up in the active catalog and plays it (the
// dialog closes); a song the catalog doesn't have opens a search for it on the next click.
class RelatedRow : public ui::Widget {
public:
    RelatedRow(const RelatedSong& s, std::function<void()> close) : song_(s), close_(std::move(close)) {
        focusable = true;
        title_ = gfx::Text(toWide(s.title), type::body);
        std::wstring sub = toWide(s.artist.empty() ? s.mainArtist : s.artist);
        if (s.year > 0) sub += L" · " + std::to_wstring(s.year);
        artist_ = gfx::Text(sub, type::secondary);
        if (!s.imageUrl.empty()) images_.push_back({s.imageUrl, 0, 0});
        setTooltip(tr(L"Çal"));
    }

    bool activatable() const override { return true; }
    bool onActivate() override {
        if (state_ == State::Looking) return true;
        if (state_ == State::Missing) {   // the catalog doesn't have it: a normal search for it
            const std::wstring q = toWide(song_.mainArtist + " " + mb::detail::searchableTitle(song_.title));
            const auto close = close_;
            if (close) close();
            ctx().router->navigate({RouteKind::Search, toUtf8(q)});
            return true;
        }
        setState(State::Looking);
        async(Priority::High, life_.ref(),
              [api = source::activeApi(), title = song_.title, artist = song_.mainArtist] {
                  return lyricsearch::findInCatalog(api, title, artist);
              },
              [this](Result<std::optional<catalog::Track>> r) {
                  if (!r || !*r) {
                      setState(State::Missing);
                      return;
                  }
                  const catalog::Track t = **r;
                  const auto close = close_;
                  if (close) close();
                  ctx().player->playContext({t}, 0, {"songinfo", tr(L"Şarkı hakkında")});
              });
        return true;
    }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (e.button == ui::MouseButton::Left && rect().contains(e.pos)) onActivate();
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    LPCWSTR cursor() const override { return state_ == State::Looking ? IDC_APPSTARTING : IDC_HAND; }
    float preferredHeight(float) override { return 56.f; }

    void paint(Canvas& c) override {
        const auto& col = colors();
        const Rect r = rect();
        const float h = hover_.value();
        if (h > 0.001f) c.fillRounded(r, gfx::radii().surface, col.overlayHover.mulAlpha(h));
        const float art = 40;
        const Rect cover{r.x + 8, r.y + (r.h - art) * 0.5f, art, art};
        drawArtwork(c, images_, cover, gfx::radii().art);
        if (h > 0.01f && state_ != State::Missing) {   // the play glyph over the cover
            c.fillRounded(cover, gfx::radii().art, Color{0, 0, 0, 0.45f * h});
            c.icon(state_ == State::Looking ? "spinner" : "play", cover.center(16, 16), Color{1, 1, 1, h});
        }
        const float noteW = note_.empty() ? 0.f : std::min(220.f, note_.measure().w + 4);
        const float x = cover.right() + 12, w = std::max(40.f, r.right() - x - 12 - (noteW > 0 ? noteW + 12 : 0));
        c.text(title_, {x, r.y + 9, w, 20}, col.fgPrimary, gfx::VAlign::Center);
        c.text(artist_, {x, r.y + 29, w, 18}, col.fgSecondary, gfx::VAlign::Center);
        if (noteW > 0) c.text(note_, {r.right() - 12 - noteW, r.y, noteW, r.h}, col.fgTertiary, gfx::VAlign::Center);
    }

private:
    enum class State { Idle, Looking, Missing };
    void setState(State s) {
        state_ = s;
        const wchar_t* note = s == State::Looking   ? tr(L"Katalogda aranıyor…")
                              : s == State::Missing ? tr(L"Bu katalogda yok · aramak için seç")
                                                    : L"";
        note_ = *note ? gfx::Text(toUpperTr(note), type::monoBadge) : gfx::Text();
        setTooltip(s == State::Missing ? tr(L"Katalogda bu şarkıyı ara") : tr(L"Çal"));
        invalidate();
    }

    RelatedSong song_;
    std::function<void()> close_;
    std::vector<catalog::Image> images_;
    gfx::Text title_, artist_, note_;
    State state_ = State::Idle;
    ui::Anim hover_;
    Lifetime life_;
};

// The dialog's content: placeholders until the answer is there, then the description, the related songs by relation
// and where it all comes from.
class SongInfoView : public ui::Widget {
public:
    SongInfoView() {
        scroll_ = add<ui::ScrollView>();
        scroll_->barAlways = true;   // a long answer: the bar shows there is more
        col_ = scroll_->setContent<ui::Column>(2.f, 0.f, 0.f, 4.f);
        col_->add<SkeletonLines>(4, 48.f);
    }
    std::function<void()> close;

    // nullopt: nobody could be asked (offline).
    void setFacts(const std::optional<SongFacts>& f) {
        col_->clearChildren();
        if (!f || f->empty()) {
            MessagePanel* p = !f ? &col_->add<MessagePanel>("offline", tr(L"Şarkı bilgisi yüklenemedi. Bağlantını kontrol et."),
                                                            std::wstring())->setTone(MessagePanel::Tone::Offline)
                                 : emptyState(col_, "music-note", tr(L"Bu şarkı hakkında bilgi yok."),
                                              tr(L"Genius ve MusicBrainz bu şarkı için bir açıklama ya da ilgili şarkı listelemiyor."));
            p->setCompact(true);
            done();
            return;
        }
        bool first = true;
        if (!f->description.empty()) {
            size_t start = 0;
            while (start < f->description.size()) {
                size_t end = f->description.find('\n', start);
                if (end == std::string::npos) end = f->description.size();
                if (end > start) {
                    auto* p = col_->add<ui::Label>(toWide(f->description.substr(start, end - start)), type::bodyRegular,
                                                   ui::Tone::Secondary);
                    p->setWrap(true);
                    if (!first) col_->setSpacingBefore(p, 8);
                    first = false;
                }
                start = end + 1;
            }
        }
        for (const auto& g : f->relations) {
            auto* head = col_->add<ui::Label>(toUpperTr(songRelationLabel(g.relation)) + L" · " + std::to_wstring(g.songs.size()),
                                              type::monoLabel, ui::Tone::Tertiary);
            head->setRect({0, 0, 0, 24});
            if (!first) col_->setSpacingBefore(head, 16);
            first = false;
            for (const auto& s : g.songs) col_->add<RelatedRow>(s, [this] {
                const auto fn = close;
                if (fn) fn();
            });
        }
        if (f->relations.empty() && !f->description.empty()) {
            auto* none = col_->add<ui::Label>(tr(L"İlgili şarkı (örnekleme, cover, remiks) bilinmiyor."), type::caption,
                                              ui::Tone::Tertiary);
            none->setWrap(true);
            col_->setSpacingBefore(none, 12);
        }
        std::wstring sources;
        for (const std::string_view s : {std::string_view("genius"), std::string_view("musicbrainz")})
            if (f->source.find(s) != std::string::npos)
                sources += (sources.empty() ? L"" : L" · ") + std::wstring(s == "genius" ? L"Genius" : L"MusicBrainz");
        if (!sources.empty()) {
            auto* note = col_->add<ui::Label>(toUpperTr(i18n::format(tr(L"Bilgiler: {}"), {sources})), type::monoLabel,
                                              ui::Tone::Tertiary);
            col_->setSpacingBefore(note, 16);
        }
        done();
    }

    float preferredHeight(float w) override { return std::clamp(col_->preferredHeight(w - 4), 48.f, 460.f); }
    void layout() override { scroll_->setRect({0, 0, rect().w, rect().h}); }

private:
    void done() {
        scroll_->contentChanged();
        requestLayout();
        invalidate();
    }
    ui::ScrollView* scroll_;
    ui::Column* col_;
};

} // namespace

bool songInfoAvailable(const catalog::Track& t) {
    return !t.name.empty() && !t.artists.empty() && !t.artists[0].name.empty() && !radio::isStationId(t.id) &&
           !catalog::isPodcastId(t.id);
}

std::wstring songRelationLabel(Relation r) {
    switch (r) {
    case Relation::Samples: return tr(L"Örneklediği şarkılar");
    case Relation::SampledIn: return tr(L"Örneklendiği şarkılar");
    case Relation::Interpolates: return tr(L"Alıntıladığı şarkılar");
    case Relation::InterpolatedBy: return tr(L"Alıntılandığı şarkılar");
    case Relation::CoverOf: return tr(L"Cover'ı olduğu şarkı");
    case Relation::CoveredBy: return tr(L"Cover'ları");
    case Relation::RemixOf: return tr(L"Remiksi olduğu şarkı");
    case Relation::RemixedBy: return tr(L"Remiksleri");
    case Relation::LiveVersionOf: return tr(L"Canlı sürümü olduğu şarkı");
    case Relation::PerformedLiveAs: return tr(L"Canlı sürümleri");
    }
    return {};
}

void showSongInfo(const catalog::Track& t) {
    if (!songInfoAvailable(t) || !ctx().window) return;
    std::wstring sub = toWide(t.name);
    if (const std::string artists = t.artistLine(); !artists.empty()) sub += L" · " + toWide(artists);
    auto* d = ui::Dialog::open(ctx().window, tr(L"Şarkı hakkında"), sub, 600);
    if (!d) return;
    auto* view = d->body()->add<SongInfoView>();
    view->close = [d] { d->close(); };
    // "Genius'ta aç" once the answer names the song's Genius page.
    ui::Button* genius = d->addLeadingButton(tr(L"Genius'ta aç"), ui::ButtonKind::Ghost, {}, false);
    genius->setVisible(false);
    d->addButton(tr(L"Kapat"), ui::ButtonKind::Ghost, {});
    auto guard = std::make_shared<Lifetime>();
    d->onClosed = [guard] { guard->renew(); };
    async(Priority::High, guard->ref(), [req = songinfo::requestFor(t)] { return songinfo::fetch(req); },
          [d, view, genius](Result<std::optional<SongFacts>> r) {
              const std::optional<SongFacts> facts = r ? *r : std::optional<SongFacts>{};
              view->setFacts(facts);
              if (facts && facts->url.rfind("https://genius.com/", 0) == 0) {
                  genius->onClick = [url = facts->url] { openUrl(url); };
                  genius->setVisible(true);
              }
              d->requestLayout();
              d->invalidate();
          });
}

std::optional<ui::MenuItem> songInfoMenuItem(const catalog::Track& t) {
    if (!songInfoAvailable(t)) return std::nullopt;
    return ui::MenuItem{tr(L"Şarkı hakkında"), "music-note", L"", [t] { showSongInfo(t); }};
}

} // namespace st::app
