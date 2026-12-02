#include "app/PodcastChapterList.h"

#include "app/PodcastExtras.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/Controls.h"
#include "ui/Layout.h"

#include <cmath>

namespace st::app {

using namespace gfx;
using ui::Canvas;

namespace {

constexpr float kRowH = 44;

class ChapterRow : public ui::Widget {
public:
    ChapterRow(int index, const podcast::Chapter& ch) : index_(index) {
        focusable = true;
        time_ = gfx::Text(ui::formatDuration(ch.startMs), type::monoMeta);
        title_ = gfx::Text(ch.title.empty() ? i18n::format(tr(L"Kısım {}"), index + 1) : toWide(ch.title), type::bodyRegular);
        if (!ch.title.empty()) setTooltip(toWide(ch.title));
    }
    void setActive(bool on) {
        if (on == active_) return;
        active_ = on;
        invalidate();
    }
    float preferredHeight(float) override { return kRowH; }
    bool activatable() const override { return true; }
    bool onActivate() override {
        podcast::seekToChapter(index_);
        return true;
    }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (rect().contains(e.pos)) podcast::seekToChapter(index_);
    }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    LPCWSTR cursor() const override { return IDC_HAND; }
    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        if (hover_.value() > 0.001f) c.fillRounded(r, radii().surface, col.overlayHover.mulAlpha(hover_.value()));
        if (active_) c.fillRect({r.x, r.y + 10, 2, r.h - 20}, accent().base);
        const Color fg = active_ ? accent().base : col.fgPrimary;
        c.text(time_, {r.x + 14, r.y, 64, r.h}, active_ ? accent().base : col.fgTertiary, VAlign::Center);
        c.text(title_, {r.x + 80, r.y, std::max(0.f, r.w - 92), r.h}, fg, VAlign::Center);
        c.hline(r.x + 14, r.right() - 12, r.bottom() - 0.5f, col.hairSubtle);
    }

private:
    int index_;
    bool active_ = false;
    gfx::Text time_, title_;
    ui::Anim hover_;
};

} // namespace

ChapterListPanel::ChapterListPanel() {
    scroll_ = add<ui::ScrollView>();
    list_ = scroll_->setContent<ui::Column>(0.f, 0.f, 4.f, 24.f);
}

void ChapterListPanel::layout() { scroll_->setRect({0, 0, rect().w, rect().h}); }   // children: local coordinates

void ChapterListPanel::sync() {
    if (builtRevision_ == podcast::extrasRevision()) return;
    builtRevision_ = podcast::extrasRevision();
    list_->clearChildren();
    const auto& chapters = podcast::currentChapters();
    for (size_t i = 0; i < chapters.size(); ++i) list_->add<ChapterRow>(static_cast<int>(i), chapters[i]);
    active_ = -2;
    scroll_->scrollTo(0, false);
    scroll_->contentChanged();
    tick();
    requestLayout();
    invalidate();
}

void ChapterListPanel::tick() {
    const int now = podcast::currentChapterIndex();
    if (now == active_) return;
    const bool first = active_ == -2;
    active_ = now;
    int i = 0;
    ChapterRow* shown = nullptr;
    for (auto& child : list_->children()) {
        auto* row = static_cast<ChapterRow*>(child.get());
        row->setActive(i == now);
        if (i == now) shown = row;
        ++i;
    }
    // Keep the chapter playing in view (unless the user is scrolling the list).
    if (shown && !scroll_->scrolling()) {
        const Rect v = scroll_->viewport();
        const Rect rr = shown->rect();
        if (rr.y < v.y || rr.bottom() > v.bottom()) scroll_->scrollTo(std::max(0.f, rr.y - kRowH), !first);
    }
}

} // namespace st::app
