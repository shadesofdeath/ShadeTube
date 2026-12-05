// Ayarlar › OYNATMA › "Söz kaynakları": the online lyrics sources (lyrics/WordSources) in the order they are asked,
// each with a switch, saved as Settings::lyricsSources ("betterlyrics,apple,lrclib,-netease..."). The rows are slots:
// moving a source swaps what two neighbouring slots show and the keyboard focus goes with the source (Tab to the
// arrows, Enter; or Alt+Up / Alt+Down anywhere in a row). A change applies to the next track's lyrics.
#include "app/LyricsService.h"
#include "app/SettingsWidgets.h"
#include "core/I18n.h"
#include "lyrics/WordSources.h"

#include <memory>

namespace st::app {

namespace {

class SourceRow;

struct SourceList {
    std::vector<lyrics::SourceSetting> order = lyrics::parseSourceOrder(Settings::get().lyricsSources);
    std::vector<SourceRow*> rows;   // owned by the card's column, which outlives every call below

    void save() {
        Settings::get().lyricsSources = lyrics::formatSourceOrder(order);
        Settings::get().markDirty();
    }
    void move(size_t from, size_t to);
    void rebindAll();
};

class SourceRow : public ui::Widget, public SettingsSearchable {
public:
    SourceRow(std::shared_ptr<SourceList> list, size_t slot)
        : list_(std::move(list)), slot_(slot), num_({}, gfx::type::monoMeta), name_({}, gfx::type::body),
          tag_({}, gfx::type::monoBadge), desc_({}, gfx::type::secondary) {
        hitTestVisible = false;
        gfx::TextOptions wrap;
        wrap.wrap = true;
        desc_.setOptions(wrap);
        up_ = add<ui::Button>(ui::ButtonKind::Icon, std::wstring(), "chevron-up");
        down_ = add<ui::Button>(ui::ButtonKind::Icon, std::wstring(), "chevron-down");
        up_->setIconSize(16);
        down_->setIconSize(16);
        up_->setTooltip(tr(L"Yukarı taşı (Alt+Yukarı)"));
        down_->setTooltip(tr(L"Aşağı taşı (Alt+Aşağı)"));
        up_->onClick = [this] { if (slot_ > 0) list_->move(slot_, slot_ - 1); };
        down_->onClick = [this] { if (slot_ + 1 < list_->order.size()) list_->move(slot_, slot_ + 1); };
        toggle_ = add<ui::Toggle>();
        toggle_->onChange = [this](bool on) {
            list_->order[slot_].on = on;
            list_->save();
            invalidate();
        };
        bind(false);
    }

    // Shows the source now at this slot.
    void bind(bool animate) {
        const auto& s = list_->order[slot_];
        num_.setText(std::to_wstring(slot_ + 1));
        name_.setText(lyricsSourceName(s.id));
        tag_.setText(lyrics::isWordSource(s.id) ? tr(L"KELİME KELİME") : tr(L"SATIR SATIR"));
        desc_.setText(lyricsSourceNote(s.id));
        toggle_->setOn(s.on, animate);
        up_->setEnabled(slot_ > 0);
        down_->setEnabled(slot_ + 1 < list_->order.size());
        invalidate();
    }

    ui::Button* up() const { return up_; }
    ui::Button* down() const { return down_; }

    float preferredHeight(float w) override { return std::max(64.f, 22 + 20 + desc_.measure(textWidth(w)).h + 18); }

    void layout() override {
        const Rect r = rect();
        const float cy = gfx::metrics::compact() ? 28.f : r.h * 0.5f;   // a phone: on the name's line
        toggle_->setRect({r.w - 40, cy - 11, 40, 22});
        down_->setRect({r.w - 40 - 16 - 32, cy - 16, 32, 32});
        up_->setRect({r.w - 40 - 16 - 32 - 4 - 32, cy - 16, 32, 32});
    }

    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = gfx::colors();
        const bool on = list_->order[slot_].on;
        const float tw = textWidth(r.w);
        c.text(num_, {r.x, r.y + 19, kNumW, 20}, col.fgTertiary);
        // The name's line: beside the controls on a phone (the description then has the whole width below).
        const float lineW = gfx::metrics::compact() ? std::max(0.f, r.w - kControlsW - 16 - kNumW) : tw;
        const float fullName = std::ceil(name_.measure().w);
        // The kind of timing it brings: a hairline tag after the name (left out when the name wouldn't fit beside it).
        const float tagW = std::ceil(tag_.measure().w) + 12;
        const bool showTag = gfx::metrics::compact() ? fullName + 10 + tagW <= lineW : true;
        const float nameW = std::min(fullName, std::max(0.f, gfx::metrics::compact() ? lineW - (showTag ? tagW + 10 : 0) : tw - 110));
        c.text(name_, {r.x + kNumW, r.y + 18, nameW, 20}, on ? col.fgPrimary : col.fgSecondary);
        if (showTag) {
            const Rect tag{r.x + kNumW + nameW + 10, r.y + 19, tagW, 17};
            c.strokeRounded(tag, gfx::radii().badge, col.hairDefault);
            c.text(tag_, tag.inset(6, 0), on ? col.fgSecondary : col.fgTertiary, gfx::VAlign::Center);
        }
        c.text(desc_, {r.x + kNumW, r.y + 40, tw, 60}, on ? col.fgSecondary : col.fgTertiary);
        c.hline(r.x, r.right(), r.bottom() - 1, col.hairSubtle);
        paintChildren(c);
    }

    bool onKeyDown(const ui::KeyEvent& e) override {
        if (!e.alt || e.ctrl || e.shift) return false;
        if (e.vk == VK_UP && slot_ > 0) return list_->move(slot_, slot_ - 1), true;
        if (e.vk == VK_DOWN && slot_ + 1 < list_->order.size()) return list_->move(slot_, slot_ + 1), true;
        return false;
    }

    std::wstring searchText() const override {
        return name_.text() + L"\n" + desc_.text() + L"\n" + tr(L"Söz kaynakları");
    }

    // Which of this row's controls has the keyboard focus: 0 none, 1 up, 2 down, 3 the switch.
    int focusedPart() const {
        if (up_->focused()) return 1;
        if (down_->focused()) return 2;
        if (toggle_->focused()) return 3;
        return 0;
    }
    void focusPart(int part, bool movedUp) {
        ui::Widget* w = part == 3 ? static_cast<ui::Widget*>(toggle_) : movedUp ? up_ : down_;
        if (part == 1 || part == 2) {
            // At an end the arrow just used is off: the other one.
            if (!w->enabled()) w = w == up_ ? down_ : up_;
        }
        if (part) w->focus();
    }

private:
    static constexpr float kNumW = 28;
    static constexpr float kControlsW = 40 + 16 + 32 + 4 + 32;
    float textWidth(float w) const { return std::max(0.f, w - (gfx::metrics::compact() ? 0 : kControlsW + 48) - kNumW); }

    std::shared_ptr<SourceList> list_;
    size_t slot_;
    gfx::Text num_, name_, tag_, desc_;
    ui::Button* up_ = nullptr;
    ui::Button* down_ = nullptr;
    ui::Toggle* toggle_ = nullptr;
};

void SourceList::move(size_t from, size_t to) {
    if (from >= order.size() || to >= order.size() || from == to) return;
    const int part = rows[from]->focusedPart();
    std::swap(order[from], order[to]);
    save();
    rows[from]->bind(false);
    rows[to]->bind(false);
    rows[to]->focusPart(part ? part : 0, to < from);
    if (part) rows[to]->scrollIntoView();
}

void SourceList::rebindAll() {
    for (auto* r : rows) r->bind(true);
}

} // namespace

void buildLyricsSourceRows(ui::Column* c, const std::function<void()>& rebuild) {
    (void)rebuild;
    auto list = std::make_shared<SourceList>();
    settingsSubheading(c, tr(L"Söz kaynakları"));
    auto* intro = c->add<SettingRow>(
        tr(L"Sorulma sırası"),
        tr(L"Kaynaklar yukarıdan aşağıya sorulur: kelime kelime söz bulan ilk kaynak kazanır, bulunamazsa satır satır "
           L"senkron söz bulan ilk kaynak. Değişiklik bir sonraki şarkıda geçerli olur."));
    auto* reset = intro->control<ui::Button>(140.f, ui::ButtonKind::Secondary, tr(L"Varsayılana dön"));
    reset->onClick = [list] {
        Settings::get().lyricsSources.clear();
        Settings::get().markDirty();
        list->order = lyrics::parseSourceOrder({});
        list->rebindAll();
    };
    for (size_t i = 0; i < list->order.size(); ++i) list->rows.push_back(c->add<SourceRow>(list, i));
}

} // namespace st::app
