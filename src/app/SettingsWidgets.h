#pragma once
// Building blocks of the Ayarlar page, shared with the feature files that contribute their own rows
// (see the build*() hooks below; SettingsPage owns the category cards and the order, app/SettingsCards.h).
// Every text here is shown as given: callers pass it translated (tr(L"Ses kalitesi")).
#include "app/AppContext.h"
#include "app/PageWidgets.h"
#include "app/Pages.h"
#include "app/SystemOpen.h"
#include "core/Settings.h"
#include "gfx/Theme.h"
#include "ui/Controls.h"
#include "ui/Layout.h"

#ifdef _WIN32
#include <shellapi.h>
#endif

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

namespace st::app {

inline void openPath(const std::wstring& path) { sysopen::path(path); }

// A row the Ayarlar search can find: its visible texts (title, description...), as shown in the UI language. The
// filter (app/SettingsCards.h) walks a card's widgets: rows with this interface are matched and hidden one by one,
// plain ui::Labels are sub-headings, other widgets follow the row above them. A custom row with its own texts should
// implement it; SettingRow / settingsToggle rows already do.
class SettingsSearchable {
public:
    virtual ~SettingsSearchable() = default;
    virtual std::wstring searchText() const = 0;
};

class Segmented;

// label + description on the left, a control on the right, hairline below. Every control ends on the row's right edge,
// vertically centered (a toggle 22 DIP, anything else 40): a segmented control is laid out at its own width so it
// lines up with the toggles and buttons above and below it.
class SettingRow : public ui::Widget, public SettingsSearchable {
public:
    SettingRow(std::wstring title, std::wstring desc) : title_(std::move(title), gfx::type::body), desc_(std::move(desc), gfx::type::secondary) {
        hitTestVisible = false;
        gfx::TextOptions wrap;
        wrap.wrap = true;
        desc_.setOptions(wrap);
    }
    // `w` is the width the Turkish label was designed for; a control with a natural width (buttons, segmented
    // controls) grows past it when a translation is longer.
    template <class T, class... A>
    T* control(float w, A&&... args) {
        controlW_ = w;
        auto* c = add<T>(std::forward<A>(args)...);
        control_ = c;
        if constexpr (requires { c->naturalWidth(); }) natural_ = [c] { return static_cast<float>(c->naturalWidth()); };
        hug_ = std::is_base_of_v<Segmented, T>;
        return c;
    }
    float controlWidth() const { return natural_ ? std::max(controlW_, std::ceil(natural_())) : controlW_; }
    // A description that changes (a test result): the row grows or shrinks with it.
    void setDescription(std::wstring desc) {
        desc_.setText(std::move(desc));
        requestLayout();
        invalidate();
    }
    float preferredHeight(float w) override {
        if (stacked(w)) return 22 + 20 + desc_.measure(w).h + 12 + controlH() + 18;
        return std::max(64.f, 22 + 20 + desc_.measure(w - controlWidth() - 48).h + 18);
    }
    void layout() override {
        if (!control_) return;
        const Rect r = rect();
        const float h = controlH();
        // A segmented control paints at its natural width centered in its rect: give it exactly that width, so its
        // right end is the row's (the text column keeps the designed width either way).
        const float cw = std::min(r.w, hug_ && natural_ ? std::ceil(natural_()) : controlWidth());
        if (stacked(r.w)) {   // under the text, from its left edge
            control_->setRect({0, r.h - 18 - h, cw, h});
            return;
        }
        control_->setRect({r.w - cw, r.h * 0.5f - h * 0.5f, cw, h});
    }
    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = gfx::colors();
        const float tw = stacked(r.w) ? r.w : r.w - controlWidth() - 48;
        c.text(title_, {r.x, r.y + 18, tw, 20}, col.fgPrimary);
        c.text(desc_, {r.x, r.y + 40, tw, stacked(r.w) ? std::ceil(desc_.measure(tw).h) + 2 : 60.f}, col.fgSecondary);
        c.hline(r.x, r.right(), r.bottom() - 1, col.hairSubtle);
        paintChildren(c);
    }
    std::wstring searchText() const override { return title_.text() + L"\n" + desc_.text(); }

private:
    float controlH() const { return dynamic_cast<ui::Toggle*>(control_) ? 22.f : 40.f; }
    // A phone (gfx::metrics::compact()): a control that would leave the text under 60 % of the row goes under it
    // (a toggle stays beside it, like Android's own settings).
    bool stacked(float w) const {
        return gfx::metrics::compact() && control_ && !dynamic_cast<ui::Toggle*>(control_) &&
               w - controlWidth() - 48 < w * 0.6f;
    }
    gfx::Text title_, desc_;
    float controlW_ = 0;
    ui::Widget* control_ = nullptr;
    std::function<float()> natural_;
    bool hug_ = false;   // a Segmented: laid out at its natural width
};

// The selection is a pill that slides to the picked segment (motion::normal; the labels it passes over change color
// with it), a segment under the pointer gets a hover fill.
class Segmented : public ui::Widget {
public:
    Segmented(std::vector<std::wstring> items, int selected) : selected_(selected) {
        focusable = true;
        for (auto& s : items) texts_.emplace_back(std::move(s), gfx::type::caption.withWeight(600));
    }
    std::function<void(int)> onChange;
    // Keyboard (Tab stop): Left/Right step through the segments, Home/End jump to the ends, Enter / Space pick the
    // next one (wrapping). Each change applies immediately, like a click.
    bool activatable() const override { return true; }
    bool onKeyDown(const ui::KeyEvent& e) override {
        if (e.ctrl || e.alt) return false;
        const int n = static_cast<int>(texts_.size());
        switch (e.vk) {
        case VK_LEFT: select(std::max(0, selected_ - 1)); return true;
        case VK_RIGHT: select(std::min(n - 1, selected_ + 1)); return true;
        case VK_HOME: select(0); return true;
        case VK_END: select(n - 1); return true;
        default: return false;
        }
    }
    bool onActivate() override {
        if (!texts_.empty()) select((selected_ + 1) % static_cast<int>(texts_.size()));
        return true;
    }
    Rect focusRect() const override { return rect().center(naturalWidth(), 32); }
    ui::FocusShape focusShape() const override { return ui::FocusShape::Pill; }
    void select(int i) {
        if (i == selected_ || i < 0 || i >= static_cast<int>(texts_.size())) return;
        selected_ = i;
        if (onChange) onChange(i);
        invalidate();
    }
    float naturalWidth() const {
        float w = 4;
        for (auto& t : texts_) w += std::ceil(t.measure().w) + 24;
        return w;
    }
    // Chosen on release over the pressed segment, like a button: a touch that turns into a scroll (the window
    // withdraws the press) changes nothing.
    bool onMouseDown(const ui::MouseEvent& e) override {
        pressedSeg_ = segmentAt(e.pos.x);
        return pressedSeg_ >= 0;
    }
    void onMouseUp(const ui::MouseEvent& e) override {
        const int i = segmentAt(e.pos.x);
        const bool hit = i >= 0 && i == pressedSeg_ && e.pos.y >= rect().y && e.pos.y <= rect().bottom();
        pressedSeg_ = -1;
        if (!hit || i == selected_) return;
        selected_ = i;
        if (onChange) onChange(i);
        invalidate();
    }
    void onMouseMove(const ui::MouseEvent& e) override {
        const int i = segmentAt(e.pos.x);
        if (i != hoverFade_.index()) {
            hoverFade_.set(i);
            invalidate();
        }
    }
    void onMouseLeave() override {
        hoverFade_.set(-1);
        invalidate();
    }
    LPCWSTR cursor() const override { return IDC_HAND; }
    void paint(Canvas& c) override {
        const Rect r = rect().center(naturalWidth(), 32);
        const auto& col = gfx::colors();
        c.strokePill(r, col.hairDefault);
        // The selection pill, in the control's own coordinates (a relayout moves it along without sliding).
        float x = 2;
        for (int i = 0; i < selected_ && i < static_cast<int>(texts_.size()); ++i) x += std::ceil(texts_[i].measure().w) + 24;
        const float selW = selected_ < static_cast<int>(texts_.size()) ? std::ceil(texts_[selected_].measure().w) + 24 : 0;
        if (!slideInit_ || ui::motion::reduced()) {
            slideInit_ = true;
            slideX_.snap(x);
            slideW_.snap(selW);
        } else if (slideX_.target() != x || slideW_.target() != selW) {
            slideX_.to(x, ui::motion::microMs(ui::motion::normal));
            slideW_.to(selW, ui::motion::microMs(ui::motion::normal));
        }
        const float px = r.x + slideX_.value(), pw = slideW_.value();
        x = r.x + 2;
        for (int i = 0; i < static_cast<int>(texts_.size()); ++i) {
            const float w = std::ceil(texts_[i].measure().w) + 24;
            if (const float hv = i == selected_ ? 0.f : hoverFade_.of(i); hv > 0.001f)
                c.fillPill({x, r.y + 2, w, r.h - 4}, col.overlayHover.mulAlpha(hv));
            x += w;
        }
        if (pw > 0) c.fillPill({px, r.y + 2, pw, r.h - 4}, col.fgPrimary);
        x = r.x + 2;
        for (int i = 0; i < static_cast<int>(texts_.size()); ++i) {
            const float w = std::ceil(texts_[i].measure().w) + 24;
            const Rect item{x, r.y + 2, w, r.h - 4};
            // How much of this label the pill covers: its color goes from fg.secondary to fg.inverse with it.
            const float cover = w > 0 ? std::clamp((std::min(px + pw, x + w) - std::max(px, x)) / w, 0.f, 1.f) : 0.f;
            const Color fg = Color::lerp(Color::lerp(col.fgSecondary, col.fgPrimary, hoverFade_.of(i)), col.fgInverse, cover);
            c.text(texts_[i], item.inset(12, 0), fg, gfx::VAlign::Center);
            x += w;
        }
    }

private:
    int pressedSeg_ = -1;
    int segmentAt(float px) const {
        const Rect r = rect().center(naturalWidth(), 32);
        float x = r.x + 2;
        for (int i = 0; i < static_cast<int>(texts_.size()); ++i) {
            const float w = std::ceil(texts_[i].measure().w) + 24;
            if (px >= x && px < x + w) return i;
            x += w;
        }
        return -1;
    }

    mutable std::vector<gfx::Text> texts_;   // measure() caches layouts
    int selected_;
    ui::Anim slideX_, slideW_;               // the selection pill's x (from the control's left) and width
    bool slideInit_ = false;
    ui::HoverFade hoverFade_;
};

// Sub-heading inside a category card ("Last.fm"): a group of rows. The search shows it with any of its rows.
inline ui::Label* settingsSubheading(ui::Column* c, std::wstring text) {
    c->add<Spacer>(20.f);
    auto* l = c->add<ui::Label>(std::move(text), gfx::type::secondary.withWeight(600), ui::Tone::Secondary);
    c->add<Spacer>(4.f);
    return l;
}

// Title + description + a Toggle. `apply` runs on change, then Settings is marked dirty (saved by App).
inline ui::Toggle* settingsToggle(ui::Column* c, const std::wstring& title, const std::wstring& desc, bool value,
                                  std::function<void(bool)> apply) {
    auto* row = c->add<SettingRow>(title, desc);
    auto* t = row->control<ui::Toggle>(40.f);
    t->setOn(value, false);
    t->onChange = [apply = std::move(apply)](bool v) {
        apply(v);
        Settings::get().markDirty();
    };
    return t;
}

// ---- Feature rows (each defined in its feature's file) ------------------------------------------------
// `rebuild` re-runs the whole page build (posted, safe to call from a click handler that deletes the row).
void buildEndlessPlaybackRows(ui::Column* c, const std::function<void()>& rebuild);   // OYNATMA   (app/PlaybackSettings.cpp)
void buildSmartShuffleRows(ui::Column* c, const std::function<void()>& rebuild);      // OYNATMA   (app/SmartShuffle.cpp)
void buildAltSourceRows(ui::Column* c, const std::function<void()>& rebuild);         // OYNATMA   (app/AltSourceSettings.cpp)
void buildLyricsSourceRows(ui::Column* c, const std::function<void()>& rebuild);      // OYNATMA   (app/LyricsSourceSettings.cpp)
void buildBlacklistSection(ui::Column* c, const std::function<void()>& rebuild);      // KARA LİSTE (app/PlaybackSettings.cpp)
void buildContentFilterRows(ui::Column* c, const std::function<void()>& rebuild);     // İÇERİK FİLTRELERİ (app/ContentFilterUi.cpp)
void buildLocalFilesSection(ui::Column* c, const std::function<void()>& rebuild);     // YEREL MÜZİK (app/LocalFilesPage.cpp)
void buildAboutSection(ui::Column* c, const std::function<void()>& rebuild);          // HAKKINDA  (app/AboutSettings.cpp)
void buildAudioRows(ui::Column* c, const std::function<void()>& rebuild);             // SES       (app/AudioSettings.cpp)
void buildStartupRows(ui::Column* c, const std::function<void()>& rebuild);           // PENCERE   (app/SystemSettings.cpp)
void buildShortcutRows(ui::Column* c, const std::function<void()>& rebuild);          // KLAVYE    (app/SystemSettings.cpp)
void buildDownloadSyncRows(ui::Column* c, const std::function<void()>& rebuild);      // İNDİRME   (app/DownloadSync.cpp)
void buildRemoteSection(ui::Column* c, const std::function<void()>& rebuild);         // TELEFONDAN KUMANDA (app/RemoteControl.cpp)
void buildJamRows(ui::Column* c, const std::function<void()>& rebuild);               // BİRLİKTE DİNLE (app/TogetherPanel.cpp)
void buildDisplayRows(ui::Column* c, const std::function<void()>& rebuild);           // Görünüm   (app/Display.cpp)
void buildPreviewRows(ui::Column* c, const std::function<void()>& rebuild);           // OYNATMA   (app/Preview.cpp)
void buildThemeStudioRows(ui::Column* c, const std::function<void()>& rebuild);       // Görünüm   (app/ThemeStudioUi.cpp)
void buildVideoRows(ui::Column* c, const std::function<void()>& rebuild);             // OYNATMA   (app/VideoMode.cpp)
void buildSongNotificationRow(ui::Column* c, const std::function<void()>& rebuild);   // PENCERE   (app/SongNotifier.cpp)
void buildProxyRows(ui::Column* c, const std::function<void()>& rebuild);             // Bağlantılar (app/ProxySettings.cpp)
void buildPrivateSessionRows(ui::Column* c, const std::function<void()>& rebuild);    // BAĞLANTILAR (app/PrivateSessionUi.cpp)
void buildYtmHistoryRows(ui::Column* c, const std::function<void()>& rebuild);       // BAĞLANTILAR (app/YtmHistoryUi.cpp)
void buildYtmSyncRows(ui::Column* c, const std::function<void()>& rebuild);          // BAĞLANTILAR (app/YtmSyncUi.cpp)
void buildAudioFocusRows(ui::Column* c, const std::function<void()>& rebuild);        // OYNATMA   (app/AudioFocusUi.cpp)
void buildSnoozeSection(ui::Column* c, const std::function<void()>& rebuild);         // KARA LİSTE (app/PlaybackSettings.cpp)
void buildArtistEventsRows(ui::Column* c, const std::function<void()>& rebuild);      // BAĞLANTILAR (app/ArtistEventsUi.cpp)

} // namespace st::app
