#include "app/MatchPicker.h"

#include "app/AppContext.h"
#include "app/Components.h"
#include "app/InternetRadio.h"
#include "app/Links.h"
#include "app/MaxTracks.h"
#include "app/PageWidgets.h"
#include "app/Together.h"
#include "audio/AudioEngine.h"
#include "catalog/TrackKind.h"
#include "core/Async.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "player/Player.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"
#include "youtube/MatchService.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

namespace st::app {

using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {

constexpr float kRowH = 72;
constexpr float kListH = 336;   // as the lyrics picker's: four rows and a half (the half says it scrolls), fits 768 px
constexpr size_t kSuggestions = 6;

// "03:42 · SKOR 87" (+ " · ELLE SEÇİLDİ" for a pinned pick) under a candidate.
std::wstring candidateMeta(const youtube::Match& m) {
    const std::wstring duration = ui::formatDuration(m.durationSec * 1000LL);
    const std::wstring score = std::to_wstring(static_cast<int>(std::round(m.score)));
    return i18n::format(m.manual ? tr(L"{} · SKOR {} · ELLE SEÇİLDİ") : tr(L"{} · SKOR {}"), {duration, score});
}

// A candidate row: 96x54 thumbnail, title, channel, duration · score.
class CandidateRow : public ui::Widget {
public:
    CandidateRow(const youtube::Match& m, bool current)
        : match_(m), current_(current), title_(toWide(m.title), type::body), channel_(toWide(m.channel), type::caption),
          meta_(candidateMeta(m), type::monoMeta) {
        focusable = true;
    }
    std::function<void()> onPick;
    // Maksimum: whether this video has YouTube Premium's audio, asked when the row is listed (MatchService::premiumOfVideo).
    enum class Max { Unknown, Checking, Has, None };
    void setMax(Max m) {
        max_ = m;
        invalidate();
    }
    Max max() const { return max_; }
    // Keyboard (Tab stop inside the dialog): Enter / Space choose this candidate.
    bool activatable() const override { return true; }
    bool onActivate() override {
        if (!onPick) return false;
        const auto pick = onPick;   // closes the dialog
        pick();
        return true;
    }
    float preferredHeight(float) override { return kRowH; }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (rect().contains(e.pos) && onPick) onPick();
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::fast); }
    void onMouseLeave() override { hover_.to(0, ui::motion::fast); }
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
        const Rect th{r.x + 10, r.cy() - 27, 96, 54};
        if (auto* bmp = gfx::ImageCache::get().request(match_.thumbnailUrl, static_cast<int>(96 * c.scale())))
            c.image(bmp, th, gfx::radii().art);
        else
            c.fillRounded(th, gfx::radii().art, col.bgOverlay);
        const float x = th.right() + 14;
        // Maksimum: the lists' MAX pill after the title for a video with Premium's audio.
        const float pillW = max_ == Max::Has ? badge::width(badge::maxLabel()) + 8 : 0.f;
        const float titleW = r.right() - x - 10 - pillW;
        c.text(title_, {x, r.y + 12, titleW, 20}, current_ ? accent().base : col.fgPrimary, gfx::VAlign::Center);
        if (max_ == Max::Has)
            badge::draw(c, x + std::min(titleW, std::ceil(title_.measure().w)) + 8, r.y + 22, badge::maxLabel(), badge::Tone::Accent);
        c.text(channel_, {x, r.y + 32, r.right() - x - 10, 16}, col.fgSecondary, gfx::VAlign::Center);
        c.text(meta_, {x, r.y + 50, r.right() - x - 10, 14}, col.fgTertiary, gfx::VAlign::Center);
    }

private:
    youtube::Match match_;
    bool current_;
    Max max_ = Max::Unknown;
    gfx::Text title_, channel_, meta_;
    ui::Anim hover_;
};

// The field (filled with the song's artist and title: submitting it unchanged gives the matcher's own candidates) over
// the list in its frame.
class PickerBody : public ui::Widget {
public:
    PickerBody(const catalog::Track& t, ui::Dialog* dialog) : track_(t), dialog_(dialog) {
        query_ = add<ui::TextBox>(ui::TextBox::Look::Field, tr(L"Şarkı, sanatçı ya da YouTube bağlantısı ara"));
        std::string q = t.name;
        if (!t.artists.empty() && !t.artists[0].name.empty()) q = t.artists[0].name + " " + q;
        query_->setText(toWide(q));
        initialQuery_ = query_->text();
        query_->onSubmit = [this](const std::wstring& text) { search(text); };
        scroll_ = add<ui::ScrollView>();
        list_ = scroll_->setContent<ui::Column>(2.f);
        search(initialQuery_);
    }
    ~PickerBody() override { life_.renew(); }

    ui::TextBox* field() const { return query_; }
    float preferredHeight(float) override { return 40 + 12 + kListH; }
    void layout() override {
        const Rect r = rect();
        query_->setRect({0, 0, r.w, 40});
        scroll_->setRect({0, 52, r.w, kListH});
    }
    void paint(Canvas& c) override {
        c.strokeRounded(scroll_->rect(), gfx::radii().field, colors().hairDefault);   // like the other pickers' lists
        paintChildren(c);
    }

private:
    enum class Mode { Suggestions, Search, Video };

    void search(const std::wstring& typed) {
        life_.renew();
        list_->clearChildren();
        list_->add<SkeletonLines>(static_cast<int>(kSuggestions), kRowH);
        relist();
        auto* matcher = ctx().matcher;
        if (!matcher) return;
        const std::wstring text = trim(typed);
        const links::Link link = links::parse(text);
        const Mode mode = text.empty() || text == trim(initialQuery_) ? Mode::Suggestions
                          : link.kind == links::Kind::YouTubeVideo     ? Mode::Video
                                                                       : Mode::Search;
        async(Priority::High, life_.ref(),
              [matcher, track = track_, mode, q = toUtf8(text), id = link.id]() -> std::vector<youtube::Match> {
                  if (mode == Mode::Suggestions) return matcher->candidates(track);
                  if (mode == Mode::Search) return matcher->searchCandidates(track, q);
                  try {
                      return {matcher->videoCandidate(track, id)};
                  } catch (const YoutubeExplode::Exceptions::VideoUnavailableException&) {
                      return {};   // removed / private: "no result", not a connection problem
                  }
              },
              [this, mode](Result<std::vector<youtube::Match>> r) { show(std::move(r), mode); });
    }

    void show(Result<std::vector<youtube::Match>> r, Mode mode) {
        list_->clearChildren();
        if (!r) {
            errorState(list_, toWide(r.errorMessage()), [this, ref = life_.ref()] {
                Dispatcher::post([this, ref] {   // after the click
                    if (!ref.expired()) search(query_->text());
                });
            })->setCompact(true);
        } else if (r->empty()) {
            noResultsState(list_, mode == Mode::Suggestions ? tr(L"Aday bulunamadı.")
                                                            : tr(L"Sonuç bulunamadı. Aramayı değiştirip tekrar dene."));
        } else {
            auto* matcher = ctx().matcher;
            const auto cur = matcher->cachedMatch(track_.id);
            size_t n = 0;
            for (const auto& m : *r) {
                if (mode == Mode::Suggestions && n >= kSuggestions) break;
                auto* row = list_->add<CandidateRow>(m, cur && cur->videoId == m.videoId);
                // Maksimum: the first rows' manifests asked with the session (only while this dialog is open), so the
                // one with YouTube Premium's audio shows the MAX pill before it is picked.
                if (matcher->premiumActive() && n < kSuggestions) {
                    row->setMax(CandidateRow::Max::Checking);
                    async(Priority::Normal, life_.ref(),
                          [matcher, id = m.videoId, webm = audio::AudioEngine::supportsWebm()] {
                              return matcher->premiumOfVideo(id, webm);
                          },
                          [row](Result<std::optional<bool>> has) {
                              row->setMax(has && has->has_value() ? (**has ? CandidateRow::Max::Has : CandidateRow::Max::None)
                                                                  : CandidateRow::Max::Unknown);
                          });
                }
                ++n;
                row->onPick = [this, m, row] { pick(m, row->max()); };
            }
        }
        relist();
    }

    void relist() {
        scroll_->contentChanged();
        requestLayout();
        invalidate();
    }

    void pick(const youtube::Match& m, CandidateRow::Max max) {
        // What the dialog learnt about the picked video sets the lists' MAX mark right away.
        if (max == CandidateRow::Max::Has) {
            maxtracks::note(track_.id, m.videoId);
        } else if (max == CandidateRow::Max::None && maxtracks::has(track_.id)) {
            maxtracks::noteNone(track_.id, std::chrono::duration_cast<std::chrono::seconds>(
                                               std::chrono::system_clock::now().time_since_epoch()).count());
        }
        applyMatchPick(track_, m);
        dialog_->close();
    }

    static std::wstring trim(const std::wstring& s) {
        const auto b = s.find_first_not_of(L" \t\r\n");
        if (b == std::wstring::npos) return {};
        return s.substr(b, s.find_last_not_of(L" \t\r\n") - b + 1);
    }

    catalog::Track track_;
    ui::Dialog* dialog_;
    std::wstring initialQuery_;
    ui::TextBox* query_;
    ui::ScrollView* scroll_;
    ui::Column* list_;
    Lifetime life_;
};

} // namespace

void applyMatchPick(const catalog::Track& track, const youtube::Match& m) {
    const auto* playing = ctx().player ? ctx().player->current() : nullptr;
    // A downloaded song plays its file, which came from the old video: it is downloaded again from this one and streams
    // it meanwhile. Queued before useMatch() loads the song again (a queued one plays no file); the download starts at
    // the next housekeeping tick, after the pin.
    if (!together::guest()) ctx().downloads.redownload(track.id);
    if (playing && playing->id == track.id) {
        ctx().player->useMatch(m);
    } else {
        ctx().matcher->pin(track.id, m);
        if (ctx().player) ctx().player->matchChanged(track.id);   // the next song may be prepared already
    }
    ytmSyncMatchChanged(track);   // a synced like / playlist row moves to the new video
    toast(i18n::format(tr(L"Kaynak güncellendi: {}"), {toWide(m.channel)}));
}

void showMatchPicker(const catalog::Track& track) {
    // A radio station streams from the station, a podcast episode from its feed: nothing matched on YouTube.
    if (radio::isStationId(track.id) || catalog::isPodcastId(track.id)) return;
    auto* d = ui::Dialog::open(ctx().window, tr(L"Yanlış eşleşme mi?"),
                               i18n::format(tr(L"\"{}\" için YouTube'da bulunan adaylar. Seçtiğin video bu şarkı için "
                                               L"kalıcı olarak kullanılır."),
                                            {toWide(track.name)}),
                               640);
    if (!d) return;
    auto* body = d->body()->add<PickerBody>(track, d);
    d->addButton(tr(L"Kapat"), ui::ButtonKind::Ghost, {});
    body->field()->focus();
}

} // namespace st::app
