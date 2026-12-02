// Radio builder: the builder dialog ("Radyo oluştur"), the Radyo page's "Senin istasyonların" section and the command
// palette's entries (see Stations.h).
//
// The dialog: a name (empty = the seeds' names), the picks (up to kMaxSeeds removable chips), a search of the active
// catalog (artists and songs) over a pane of genre and mood chips, the "Tanıdık ↔ Keşif" slider and the era (decade
// chips: one click picks a decade, a second one widens it to a range, a third starts over; "Tümü" clears it).
#include "app/Stations.h"

#include "app/AppContext.h"
#include "app/Components.h"
#include "app/InternetRadio.h"
#include "app/PageWidgets.h"
#include "app/SmartMix.h"
#include "app/Source.h"
#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "player/Player.h"
#include "ui/Anim.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Micro.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cwctype>

namespace st::app::stations {

using gfx::accent;
using gfx::colors;
using ui::Button;
using ui::ButtonKind;
namespace type = gfx::type;

namespace {

constexpr float kChipH = 32, kSmallChipH = 28, kGap = 8;
constexpr float kPaneH = 150;
constexpr float kTileMinW = 220, kTileH = 172;
constexpr size_t kMaxName = 60;
constexpr int kDecades[] = {1960, 1970, 1980, 1990, 2000, 2010, 2020};

const char* kindIcon(SeedKind k) {
    switch (k) {
    case SeedKind::Artist: return "artist";
    case SeedKind::Track: return "music-note";
    case SeedKind::Tag: return "equalizer";
    case SeedKind::Mood: return "sparkle";
    }
    return "artist";
}

std::wstring decadeLabel(int d) {
    switch (d) {
    case 1960: return tr(L"60'lar");
    case 1970: return tr(L"70'ler");
    case 1980: return tr(L"80'ler");
    case 1990: return tr(L"90'lar");
    case 2000: return tr(L"2000'ler");
    case 2010: return tr(L"2010'lar");
    case 2020: return tr(L"2020'ler");
    }
    return std::to_wstring(d);
}

// The image closest to 300 px wide (artist pictures and covers come in several sizes).
std::string pickImage(const std::vector<catalog::Image>& images) {
    std::string best;
    int bestDiff = INT_MAX;
    for (const auto& i : images) {
        if (i.url.empty()) continue;
        const int d = i.width > 0 ? std::abs(i.width - 300) : 1000;
        if (d < bestDiff) {
            bestDiff = d;
            best = i.url;
        }
    }
    return best;
}

bool sameSeed(const Seed& a, const Seed& b) {
    if (a.kind != b.kind) return false;
    if (!a.id.empty() && !b.id.empty()) return a.id == b.id;
    return smartmix::foldName(a.name) == smartmix::foldName(b.name) && smartmix::foldName(a.artist) == smartmix::foldName(b.artist);
}

std::wstring trimmed(std::wstring s) {
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::iswspace(s[i])) ++i;
    s.erase(0, i);
    if (s.size() > kMaxName) s.resize(kMaxName);
    return s;
}

void limitToast() {
    toast(i18n::format(tr(L"En fazla {} istasyon kaydedilebilir. Yenisi için birini sil."), {std::to_wstring(kMaxStations)}), true);
}

bool isPlaying(const std::string& id) {
    const auto* p = ctx().player;
    return p && p->current() && p->context().uri == "station:" + id;
}

// ---- widgets ----------------------------------------------------------------------------------------------------------

// One pick of the station: its kind's icon, its name, a cross. A click, Enter, Delete or Backspace removes it.
class SeedChip : public ui::Widget {
public:
    explicit SeedChip(const Seed& s)
        : label_(s.kind == SeedKind::Track && !s.artist.empty() ? seedLabel(s) + L" · " + toWide(s.artist) : seedLabel(s),
                 type::caption.withWeight(600)),
          icon_(kindIcon(s.kind)) {
        focusable = true;
        setTooltip(tr(L"Kaldır"));
    }
    std::function<void()> onRemove;
    float naturalWidth() { return std::ceil(label_.measure().w) + 12 + 14 + 6 + 8 + 12 + 12; }
    LPCWSTR cursor() const override { return IDC_HAND; }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (rect().contains(e.pos)) remove();
    }
    bool activatable() const override { return true; }
    bool onActivate() override {
        remove();
        return true;
    }
    bool onKeyDown(const ui::KeyEvent& e) override {
        if (e.vk != VK_DELETE && e.vk != VK_BACK) return false;
        remove();
        return true;
    }
    ui::FocusShape focusShape() const override { return ui::FocusShape::Pill; }
    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const float h = std::max(hover_.value(), keyboardFocused() ? 1.f : 0.f);
        c.fillPill(r, col.overlayHover.mulAlpha(h));
        c.strokePill(r, Color::lerp(col.hairControl, col.fgSecondary.withAlpha(0.5f), h * 0.6f));
        c.icon(icon_, {r.x + 12, r.cy() - 7, 14, 14}, col.fgSecondary);
        const float closeX = r.right() - 12 - 12;
        const float tx = r.x + 12 + 14 + 6;
        c.text(label_, {tx, r.y, std::max(0.f, closeX - 8 - tx), r.h}, col.fgPrimary, gfx::VAlign::Center);
        c.icon("close", {closeX, r.cy() - 6, 12, 12}, Color::lerp(col.fgTertiary, col.fgPrimary, h));
    }

private:
    void remove() {
        if (auto fn = onRemove) fn();
    }
    gfx::Text label_;
    std::string icon_;
    ui::Anim hover_;
};

// A wrapping row of chips (buttons or picks): one Tab stop for the row (the chip last moved to); Left / Right (and
// Up / Down) step through it, Home / End jump to the ends (like the Radyo page's genre chips).
class Flow : public ui::Widget {
public:
    explicit Flow(float itemH, float maxItemW = 0) : itemH_(itemH), maxItemW_(maxItemW) { hitTestVisible = false; }
    float preferredHeight(float width) override { return place(width, false); }
    void layout() override {
        place(rect().w, true);
        syncFocusable();
    }
    // The chip at i takes the row's Tab stop (and the focus, `focus`).
    void current(int i, bool focus) {
        current_ = i;
        syncFocusable();
        if (focus && current_ >= 0 && current_ < static_cast<int>(children().size()))
            if (auto* w = window()) w->focusByKeyboard(children()[static_cast<size_t>(current_)].get());
    }
    bool hasFocus() const {
        for (const auto& c : children())
            if (c->focused()) return true;
        return false;
    }
    int focusedIndex() const {
        for (size_t i = 0; i < children().size(); ++i)
            if (children()[i]->focused()) return static_cast<int>(i);
        return -1;
    }
    bool onKeyDown(const ui::KeyEvent& e) override {
        if (e.ctrl || e.alt || children().empty()) return false;
        const int n = static_cast<int>(children().size());
        int at = focusedIndex();
        if (at < 0) at = current_;
        int next;
        switch (e.vk) {
        case VK_LEFT:
        case VK_UP: next = std::max(0, at - 1); break;
        case VK_RIGHT:
        case VK_DOWN: next = std::min(n - 1, at + 1); break;
        case VK_HOME: next = 0; break;
        case VK_END: next = n - 1; break;
        default: return false;
        }
        current(next, true);
        return true;
    }

private:
    static float widthOf(ui::Widget* w) {
        if (auto* b = dynamic_cast<Button*>(w)) return b->naturalWidth();
        if (auto* s = dynamic_cast<SeedChip*>(w)) return s->naturalWidth();
        return 80;
    }
    void syncFocusable() {
        const int n = static_cast<int>(children().size());
        current_ = std::clamp(current_, 0, std::max(0, n - 1));
        for (int i = 0; i < n; ++i) children()[static_cast<size_t>(i)]->focusable = i == current_;
    }
    float place(float width, bool apply) {
        float x = 0, y = 0;
        const float cap = maxItemW_ > 0 ? std::min(maxItemW_, width) : width;
        for (const auto& child : children()) {
            const float w = std::min(widthOf(child.get()), cap);
            if (x > 0 && x + w > width) {
                x = 0;
                y += itemH_ + kGap;
            }
            if (apply) child->setRect({x, y, w, itemH_});
            x += w + kGap;
        }
        return children().empty() ? 0.f : y + itemH_;
    }
    float itemH_, maxItemW_;
    int current_ = 0;
};

// A search hit: artwork, the name, what it is; a "+" (or a check once picked) at the end. Enter / a click picks it.
class ResultRow : public ui::Widget {
public:
    ResultRow(Seed seed, std::vector<catalog::Image> images, bool round, std::wstring sub, bool added)
        : seed_(std::move(seed)), images_(std::move(images)), round_(round), title_(toWide(seed_.name), type::body),
          sub_(std::move(sub), type::caption), added_(added) {
        focusable = true;
    }
    std::function<void()> onPick;
    const Seed& seed() const { return seed_; }
    void setAdded(bool on) {
        if (added_ == on) return;
        added_ = on;
        invalidate();
    }
    float preferredHeight(float) override { return 52; }
    LPCWSTR cursor() const override { return IDC_HAND; }
    std::wstring tooltip() const override { return added_ ? std::wstring(tr(L"Kaldır")) : std::wstring(tr(L"Ekle")); }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    bool onMouseDown(const ui::MouseEvent& e) override { return e.button == ui::MouseButton::Left; }
    void onMouseUp(const ui::MouseEvent& e) override {
        if (rect().contains(e.pos)) pick();
    }
    bool activatable() const override { return true; }
    bool onActivate() override {
        pick();
        return true;
    }
    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const float h = std::max(hover_.value(), keyboardFocused() ? 1.f : 0.f);
        c.fillRounded(r, gfx::radii().field, col.overlayHover.mulAlpha(h));
        const Rect art{r.x + 8, r.cy() - 18, 36, 36};
        drawArtwork(c, images_, art, round_ ? 18.f : gfx::radii().art, round_ ? Placeholder::Artist : Placeholder::Album, round_);
        const float x = art.right() + 12, w = std::max(40.f, r.right() - 40 - x);
        c.text(title_, {x, r.y + 7, w, 20}, added_ ? accent().base : col.fgPrimary, gfx::VAlign::Center);
        c.text(sub_, {x, r.y + 27, w, 18}, col.fgSecondary, gfx::VAlign::Center);
        const Rect mark{r.right() - 12 - 16, r.cy() - 8, 16, 16};
        c.icon(added_ ? "check" : "plus", mark, added_ ? accent().base : Color::lerp(col.fgTertiary, col.fgPrimary, h));
    }

private:
    void pick() {
        if (auto fn = onPick) fn();
    }
    Seed seed_;
    std::vector<catalog::Image> images_;
    bool round_;
    gfx::Text title_, sub_;
    bool added_;
    ui::Anim hover_;
};

// ---- the builder ------------------------------------------------------------------------------------------------------

class BuilderBody : public ui::Widget {
public:
    BuilderBody(Station st, ui::Dialog* dialog) : st_(std::move(st)), dialog_(dialog) {
        auto caption = [this](std::wstring text) { return add<ui::Label>(toUpperTr(text), type::monoLabel, ui::Tone::Tertiary); };
        nameCap_ = caption(tr(L"Ad"));
        name_ = add<ui::TextBox>(ui::TextBox::Look::Field, defaultName(st_));
        name_->setText(st_.name);
        seedsCap_ = caption({});
        seeds_ = add<Flow>(kChipH, 200.f);
        seedsHint_ = add<ui::Label>(i18n::format(tr(L"Aşağıdan en çok {} sanatçı, şarkı, tür ya da ruh hali seç."),
                                                 {std::to_wstring(kMaxSeeds)}),
                                    type::secondary, ui::Tone::Tertiary);
        seedsHint_->setVAlign(gfx::VAlign::Center);
        search_ = add<ui::TextBox>(ui::TextBox::Look::Field, tr(L"Sanatçı ya da şarkı ara"));
        search_->onChange = [this](const std::wstring& s) { schedule(s); };
        search_->onSubmit = [this](const std::wstring& s) {
            pending_.clear();
            runSearch(s);
        };
        search_->onEscape = [this] {
            if (!search_->text().empty()) search_->setText({}, true);
            else dialog_->close();
        };
        // Down from the field: into the results.
        search_->onKey = [this](const ui::KeyEvent& e) {
            if (e.vk != VK_DOWN || !results_->visible()) return false;
            for (const auto& c : resultList_->children())
                if (dynamic_cast<ResultRow*>(c.get())) {
                    if (auto* w = window()) w->focusByKeyboard(c.get());
                    return true;
                }
            return false;
        };
        // The pane: genres and moods while nothing is searched, the hits otherwise.
        suggest_ = add<ui::ScrollView>();
        auto* sc = suggest_->setContent<ui::Column>(10.f, 12.f, 12.f, 12.f);
        sc->add<ui::Label>(toUpperTr(tr(L"Türler")), type::monoLabel, ui::Tone::Tertiary);
        genres_ = sc->add<Flow>(kSmallChipH);
        for (const auto& g : genres()) {
            auto* chip = genres_->add<Button>(ButtonKind::Chip, seedLabel(Seed{SeedKind::Tag, {}, g}));
            chip->onClick = [this, g] { toggle(Seed{SeedKind::Tag, {}, g}); };
        }
        sc->add<ui::Label>(toUpperTr(tr(L"Ruh hali")), type::monoLabel, ui::Tone::Tertiary);
        moods_ = sc->add<Flow>(kSmallChipH);
        for (const auto& m : moods()) {
            const std::string tag = m.tag;
            auto* chip = moods_->add<Button>(ButtonKind::Chip, m.label);
            chip->onClick = [this, tag] { toggle(Seed{SeedKind::Mood, {}, tag}); };
        }
        results_ = add<ui::ScrollView>();
        resultList_ = results_->setContent<ui::Column>(2.f, 4.f, 4.f, 4.f);
        results_->setVisible(false);
        // The knob.
        knobCap_ = caption(tr(L"Tanıdık ↔ Keşif"));
        knobValue_ = add<ui::Label>(std::wstring(), type::caption, ui::Tone::Secondary);
        knobValue_->setAlign(gfx::TextAlign::Trailing);
        familiar_ = add<ui::Label>(tr(L"Tanıdık"), type::caption, ui::Tone::Secondary);
        knob_ = add<ui::Slider>(ui::Slider::Look::Plain);
        knob_->setValue(st_.discovery);
        knob_->setTooltip(tr(L"Kitaplığından ve geçmişinden şarkılarla yeni şarkıların oranı"));
        knob_->onScrub = [this](float v) { setKnob(v); };
        knob_->onCommit = [this](float v) { setKnob(v); };
        discovery_ = add<ui::Label>(tr(L"Keşif"), type::caption, ui::Tone::Secondary);
        // The era.
        eraCap_ = caption(tr(L"Dönem"));
        eraValue_ = add<ui::Label>(std::wstring(), type::caption, ui::Tone::Secondary);
        eraValue_->setAlign(gfx::TextAlign::Trailing);
        era_ = add<Flow>(kSmallChipH);
        auto* any = era_->add<Button>(ButtonKind::Chip, tr(L"Tümü"));
        any->onClick = [this] { pickDecade(0); };
        for (const int d : kDecades) {
            auto* chip = era_->add<Button>(ButtonKind::Chip, decadeLabel(d));
            chip->onClick = [this, d] { pickDecade(d); };
        }
        rebuildSeeds();
        setKnob(st_.discovery);
        syncEra();
    }
    ~BuilderBody() override { life_.renew(); }

    void focusFirst() { (st_.seeds.empty() ? search_ : name_)->focus(); }

    // "Kaydet" / "Kaydet ve çal".
    void commit(bool play) {
        if (st_.seeds.empty()) {
            toast(tr(L"Önce en az bir sanatçı, şarkı, tür ya da ruh hali ekle."), true);
            search_->focus();
            return;
        }
        Station s = st_;
        s.name = trimmed(name_->text());
        if (s.name == defaultName(s)) s.name.clear();   // follows its picks
        const std::string id = save(std::move(s));
        if (id.empty()) {
            limitToast();
            return;
        }
        const Station* saved = find(id);
        const std::wstring name = saved ? displayName(*saved) : std::wstring();
        dialog_->close();   // `this` goes with it
        if (play) Dispatcher::post([id] { start(id); });
        else toast(i18n::format(tr(L"“{}” kaydedildi"), {name}));
    }

    float preferredHeight(float width) override { return place(width, false); }
    void layout() override { place(rect().w, true); }
    void paint(Canvas& c) override {
        // The pane's frame, like the other pickers' lists (children are in this widget's space, paint in the parent's).
        const ui::Widget* pane = results_->visible() ? static_cast<ui::Widget*>(results_) : suggest_;
        const Rect pr = pane->rect();
        c.strokeRounded({rect().x + pr.x, rect().y + pr.y, pr.w, pr.h}, gfx::radii().field, colors().hairDefault);
        paintChildren(c);
        // Search debounce: 350 ms after the last keystroke.
        if (!pending_.empty() && ui::frame::realNow() >= pendingAt_) {
            const std::wstring q = pending_;
            pending_.clear();
            runSearch(q);
        } else if (!pending_.empty()) {
            if (auto* w = window()) w->invalidateAfter(pendingAt_ - ui::frame::realNow() + 1);
        }
    }

private:
    float place(float w, bool apply) {
        float y = 0;
        auto put = [&](ui::Widget* wd, Rect r) {
            if (apply) wd->setRect(r);
        };
        put(nameCap_, {0, y, w, 16});
        y += 22;
        put(name_, {0, y, w, 40});
        y += 40 + 16;
        put(seedsCap_, {0, y, w, 16});
        y += 22;
        // The picks: as many rows as they take (a pick is at most a third of the row: two rows hold five).
        const float seedsH = std::max(kChipH, seeds_->preferredHeight(w));
        put(seeds_, {0, y, w, seedsH});
        put(seedsHint_, {0, y, w, kChipH});
        y += seedsH + 12;
        put(search_, {0, y, w, 40});
        y += 40 + 8;
        put(suggest_, {0, y, w, kPaneH});
        put(results_, {0, y, w, kPaneH});
        y += kPaneH + 18;
        put(knobCap_, {0, y, w * 0.6f, 16});
        put(knobValue_, {w * 0.4f, y, w * 0.6f, 16});
        y += 20;
        const float lw = std::ceil(familiar_->naturalWidth()), rw = std::ceil(discovery_->naturalWidth());
        put(familiar_, {0, y, lw, 24});
        put(knob_, {lw + 16, y, std::max(40.f, w - lw - rw - 32), 24});
        put(discovery_, {w - rw, y, rw, 24});
        y += 24 + 18;
        put(eraCap_, {0, y, w * 0.6f, 16});
        put(eraValue_, {w * 0.4f, y, w * 0.6f, 16});
        y += 22;
        const float eh = era_->preferredHeight(w);
        put(era_, {0, y, w, eh});
        y += eh;
        return y;
    }

    // ---- picks ----
    bool has(const Seed& s) const {
        return std::any_of(st_.seeds.begin(), st_.seeds.end(), [&](const Seed& x) { return sameSeed(x, s); });
    }
    void toggle(const Seed& s) {
        const auto it = std::find_if(st_.seeds.begin(), st_.seeds.end(), [&](const Seed& x) { return sameSeed(x, s); });
        if (it != st_.seeds.end()) {
            st_.seeds.erase(it);
        } else if (static_cast<int>(st_.seeds.size()) >= kMaxSeeds) {
            toast(i18n::format(tr(L"En çok {} seçim eklenebilir. Yenisi için birini kaldır."), {std::to_wstring(kMaxSeeds)}), true);
            return;
        } else {
            st_.seeds.push_back(s);
        }
        rebuildSeeds();
    }
    void removeAt(size_t i, bool keyboard) {
        // After the click / key: the chip that asked is deleted by the rebuild.
        Dispatcher::post([this, ref = life_.ref(), i, keyboard] {
            if (ref.expired() || i >= st_.seeds.size()) return;
            st_.seeds.erase(st_.seeds.begin() + static_cast<std::ptrdiff_t>(i));
            rebuildSeeds();
            if (!keyboard) return;
            if (st_.seeds.empty()) search_->focus();
            else seeds_->current(static_cast<int>(std::min(i, st_.seeds.size() - 1)), true);
        });
    }
    void rebuildSeeds() {
        seeds_->clearChildren();
        for (size_t i = 0; i < st_.seeds.size(); ++i) {
            auto* chip = seeds_->add<SeedChip>(st_.seeds[i]);
            // Keyboard removal keeps the focus in the row; a click doesn't move it.
            chip->onRemove = [this, i, chip] { removeAt(i, chip->focused()); };
        }
        seedsHint_->setVisible(st_.seeds.empty());
        seedsCap_->setText(toUpperTr(tr(L"Seçtiklerin")) + L" · " + std::to_wstring(st_.seeds.size()) + L"/" +
                           std::to_wstring(kMaxSeeds));
        name_->setPlaceholder(defaultName(st_));
        // The chips that mirror the picks.
        for (size_t i = 0; i < genres_->children().size() && i < genres().size(); ++i)
            static_cast<Button*>(genres_->children()[i].get())->setActive(has(Seed{SeedKind::Tag, {}, genres()[i]}));
        for (size_t i = 0; i < moods_->children().size() && i < moods().size(); ++i)
            static_cast<Button*>(moods_->children()[i].get())->setActive(has(Seed{SeedKind::Mood, {}, moods()[i].tag}));
        for (const auto& c : resultList_->children())
            if (auto* row = dynamic_cast<ResultRow*>(c.get())) row->setAdded(has(row->seed()));
        requestLayout();
        invalidate();
    }
    // ---- knob and era ----
    void setKnob(float v) {
        st_.discovery = std::clamp(v, 0.f, 1.f);
        knobValue_->setText(i18n::format(tr(L"%{} keşif"), {std::to_wstring(static_cast<int>(std::lround(st_.discovery * 100)))}));
    }
    void pickDecade(int d) {
        auto& from = st_.eraFrom;
        auto& to = st_.eraTo;
        if (d == 0) {
            from = to = 0;
        } else if (!st_.hasEra()) {
            from = d;
            to = d + 9;
        } else if (from == d && to == d + 9) {
            from = to = 0;   // the picked decade again: off
        } else if (from > 0 && to > 0 && to - from == 9) {
            from = std::min(from, d);   // a second decade: the range between them
            to = std::max(to, d + 9);
        } else {
            from = d;   // a range already: start over
            to = d + 9;
        }
        syncEra();
    }
    void syncEra() {
        const auto& kids = era_->children();
        if (!kids.empty()) static_cast<Button*>(kids[0].get())->setActive(!st_.hasEra());
        for (size_t i = 1; i < kids.size() && i - 1 < std::size(kDecades); ++i) {
            const int d = kDecades[i - 1];
            const bool in = st_.hasEra() && (st_.eraFrom <= 0 || d >= st_.eraFrom) && (st_.eraTo <= 0 || d + 9 <= st_.eraTo);
            static_cast<Button*>(kids[i].get())->setActive(in);
        }
        eraValue_->setText(st_.hasEra() ? eraText(st_) : std::wstring(tr(L"Tüm dönemler")));
    }

    // ---- search ----
    void schedule(const std::wstring& q) {
        if (trimmed(q).empty()) {
            pending_.clear();
            life_.renew();
            showResults(false);
            return;
        }
        pending_ = q;
        pendingAt_ = ui::frame::realNow() + 350;
        invalidate();
    }
    void showResults(bool on) {
        results_->setVisible(on);
        suggest_->setVisible(!on);
        invalidate();
    }
    void runSearch(const std::wstring& text) {
        const std::wstring q = trimmed(text);
        life_.renew();
        if (q.empty()) {
            showResults(false);
            return;
        }
        showResults(true);
        resultList_->clearChildren();
        resultList_->add<SkeletonLines>(3, 52.f);
        results_->contentChanged();
        spotify::Api* api = source::activeApi();
        async(Priority::High, life_.ref(), [api, q = toUtf8(q)] { return source::quickSearch(api, q, 8); },
              [this](Result<catalog::SearchResults> r) {
                  resultList_->clearChildren();
                  if (!r) {
                      auto* p = resultList_->add<MessagePanel>("offline", tr(L"Arama yapılamadı. Bağlantını kontrol et."),
                                                               std::wstring(), tr(L"Tekrar dene"), [this, ref = life_.ref()] {
                                                                   Dispatcher::post([this, ref] {
                                                                       if (!ref.expired()) runSearch(search_->text());
                                                                   });
                                                               });
                      p->setTone(MessagePanel::Tone::Offline).setCompact(true);
                  } else {
                      addHits(*r);
                  }
                  results_->contentChanged();
                  requestLayout();
                  invalidate();
              });
    }
    void addHits(const catalog::SearchResults& r) {
        int n = 0;
        for (const auto& a : r.artists) {
            if (n >= 4) break;
            if (a.name.empty()) continue;
            Seed s{SeedKind::Artist, a.id, a.name};
            if (isMbid(a.id)) s.mbid = a.id;
            s.image = pickImage(a.images);
            addRow(std::move(s), a.images, true, tr(L"Sanatçı"));
            ++n;
        }
        n = 0;
        for (const auto& t : r.tracks) {
            if (n >= 6) break;
            if (t.name.empty() || t.artists.empty() || !t.playable) continue;
            Seed s = seedOf(t);
            std::wstring artists;
            for (const auto& a : t.artists) artists += (artists.empty() ? L"" : L", ") + toWide(a.name);
            addRow(std::move(s), t.album.images, false, std::wstring(tr(L"Şarkı")) + L" · " + artists);
            ++n;
        }
        if (resultList_->children().empty()) noResultsState(resultList_, tr(L"Sonuç bulunamadı. Aramayı değiştirip tekrar dene."));
    }
    void addRow(Seed s, const std::vector<catalog::Image>& images, bool round, std::wstring sub) {
        const bool added = has(s);
        auto* row = resultList_->add<ResultRow>(s, images, round, std::move(sub), added);
        row->onPick = [this, s] { toggle(s); };
    }

    Station st_;
    ui::Dialog* dialog_;
    ui::Label *nameCap_, *seedsCap_, *seedsHint_, *knobCap_, *knobValue_, *familiar_, *discovery_, *eraCap_, *eraValue_;
    ui::TextBox *name_, *search_;
    Flow *seeds_, *genres_, *moods_, *era_;
    ui::ScrollView *suggest_, *results_;
    ui::Column* resultList_;
    ui::Slider* knob_;
    std::wstring pending_;
    double pendingAt_ = 0;
    Lifetime life_;
};

// ---- the Radyo page's tiles -------------------------------------------------------------------------------------------

// A saved station: the picks' pictures (a mosaic of up to four), the name, the picks, the knob and era. A click plays
// it; the pencil (hover) / the menu edits or deletes it.
class StationCard : public ui::Widget {
public:
    explicit StationCard(const Station& s)
        : id_(s.id), name_(displayName(s), type::body.withSize(15).withWeight(800)), sub_(summary(s), type::caption),
          tone_(tileColor(s.id)) {
        focusable = true;
        gfx::TextOptions wrap;
        wrap.wrap = true;
        wrap.maxLines = 2;
        name_.setOptions(wrap);
        for (const auto& seed : s.seeds)
            if (!seed.image.empty() && arts_.size() < 4) arts_.push_back({{seed.image, 0, 0}});
        std::wstring kinds;
        int counts[4] = {};
        for (const auto& seed : s.seeds) ++counts[static_cast<int>(seed.kind)];
        auto part = [&](std::wstring text) { kinds += (kinds.empty() ? L"" : L" · ") + std::move(text); };
        if (counts[0] > 0) part(i18n::plural(L"{} sanatçı", counts[0]));
        if (counts[1] > 0) part(i18n::plural(L"{} şarkı", counts[1]));
        if (counts[2] > 0) part(i18n::plural(L"{} tür", counts[2]));
        if (counts[3] > 0) part(i18n::plural(L"{} ruh hali", counts[3]));
        picks_ = gfx::Text(kinds, type::caption);
    }
    LPCWSTR cursor() const override { return IDC_HAND; }
    std::wstring tooltip() const override { return editHot_ ? std::wstring(tr(L"Düzenle")) : std::wstring(); }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override {
        hover_.to(0, ui::motion::microMs(ui::motion::fast));
        editHot_ = false;
    }
    void onMouseMove(const ui::MouseEvent& e) override {
        const bool hot = editRect().contains(e.pos);
        if (hot != editHot_) {
            editHot_ = hot;
            invalidate();
        }
    }
    bool onMouseDown(const ui::MouseEvent& e) override {
        if (e.button == ui::MouseButton::Right) {
            openMenu(e.windowPos);
            return false;
        }
        if (e.button != ui::MouseButton::Left) return false;
        if (!editRect().contains(e.pos)) press_.to(1, ui::motion::microMs(80));
        return true;
    }
    void onMouseUp(const ui::MouseEvent& e) override {
        press_.to(0, ui::motion::microMs(160));
        if (!rect().contains(e.pos)) return;
        const std::string id = id_;
        if (editRect().contains(e.pos)) Dispatcher::post([id] { openBuilder(id); });
        else Dispatcher::post([id] { start(id); });   // start() reorders the list (this card is rebuilt)
    }
    bool activatable() const override { return true; }
    bool onActivate() override {
        press_.snap(ui::motion::micro() ? 1.f : 0.f);
        press_.to(0, ui::motion::microMs(160));
        const std::string id = id_;
        Dispatcher::post([id] { start(id); });
        return true;
    }
    bool onKeyDown(const ui::KeyEvent& e) override {
        if (e.vk != VK_APPS && !(e.vk == VK_F10 && e.shift)) return false;
        const Rect r = toWindow(rect());
        openMenu({r.x + 16, r.y + 72});
        return true;
    }

    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const auto& acc = accent();
        const float pointer = hover_.value(), p = press_.value();
        const float h = std::max(pointer, keyboardFocused() ? 1.f : 0.f);
        const bool current = isPlaying(id_);
        c.pushTransform(D2D1::Matrix3x2F::Translation(0, ui::card::lift(pointer, p)));
        c.pushScale(ui::card::pressScale(p), {r.cx(), r.cy()});
        ui::card::paintBack(c, r, h);
        const Color fill = tileFill(tone_);
        c.fillRounded(r, gfx::radii().surface, Color::lerp(fill, Color::lerp(fill, col.fgPrimary, 0.06f), h));
        if (current) c.strokeRounded(r.inset(0.5f), gfx::radii().surface, acc.base, 1.f);
        else ui::card::paintEdge(c, r, h);
        paintArt(c, {r.x + 16, r.y + 16, 56, 56});
        // The pencil (hover / focus) and the playing bars.
        const Rect edit = editRect();
        if (h > 0.01f) {
            c.fillCircle({edit.cx(), edit.cy()}, 16, col.overlayHover.mulAlpha(editHot_ ? 1.f : 0.f));
            c.icon("edit", {edit.cx() - 8, edit.cy() - 8, 16, 16}, (editHot_ ? col.fgPrimary : col.fgSecondary).mulAlpha(h));
        }
        if (current) drawPlayingBars(c, this, {edit.x - 20, edit.cy() - 8, 16, 16}, acc.base);
        const float tw = r.w - 32;
        const float subY = r.bottom() - 16 - 16;
        c.text(sub_, {r.x + 16, subY, tw, 16}, col.fgSecondary, gfx::VAlign::Center);
        const float pickY = subY - 18;
        c.text(picks_, {r.x + 16, pickY, tw, 16}, col.fgTertiary, gfx::VAlign::Center);
        const float nh = name_.measure(tw).h;
        c.text(name_, {r.x + 16, pickY - 4 - nh, tw, nh}, current ? acc.base : col.fgPrimary);
        c.popTransform();
        c.popTransform();
    }

private:
    Rect editRect() const { return {rect().right() - 12 - 32, rect().y + 12, 32, 32}; }
    // One picture fills the square; more make a 2 x 2 mosaic (repeated when there are two or three); none: the radio
    // glyph on the tile's tone.
    void paintArt(Canvas& c, const Rect& art) {
        const float radius = gfx::radii().art;
        if (arts_.empty()) {
            c.fillRounded(art, radius, colors().fgPrimary.withAlpha(0.08f));
            c.icon("radio", {art.cx() - 12, art.cy() - 12, 24, 24}, colors().fgSecondary);
            return;
        }
        if (arts_.size() == 1) {
            drawArtwork(c, arts_[0], art, radius, Placeholder::Artist);
            return;
        }
        c.pushRoundedClip(art, radius);
        const float half = art.w / 2;
        for (int q = 0; q < 4; ++q) {
            const size_t i = arts_.size() == 2 ? static_cast<size_t>((q == 0 || q == 3) ? 0 : 1) : static_cast<size_t>(q) % arts_.size();
            const Rect cell{art.x + (q % 2) * half, art.y + (q / 2) * half, half, half};
            drawArtwork(c, arts_[i], cell, 0, Placeholder::Artist);
        }
        c.popLayer();
    }
    void openMenu(gfx::Point windowPos) {
        const std::string id = id_;
        std::vector<ui::MenuItem> items;
        items.push_back({tr(L"Çal"), "play", L"", [id] { start(id); }});
        items.push_back({tr(L"Düzenle"), "edit", L"", [id] { openBuilder(id); }});
        items.push_back(ui::MenuItem::sep());
        ui::MenuItem del{tr(L"Sil"), "trash", L"", [id] { confirmRemove(id); }};
        del.destructive = true;
        items.push_back(std::move(del));
        ui::Menu::open(ctx().window, windowPos, std::move(items));
    }

    std::string id_;
    gfx::Text name_, sub_, picks_;
    std::vector<std::vector<catalog::Image>> arts_;
    Color tone_;
    ui::Anim hover_, press_;
    bool editHot_ = false;
};

} // namespace

void confirmRemove(const std::string& id) {
    const Station* s = find(id);
    if (!s || !ctx().window) return;
    ui::Dialog::confirm(ctx().window, i18n::format(tr(L"“{}” silinsin mi?"), {displayName(*s)}),
                        tr(L"Kayıtlı istasyon silinir; çalmakta olan sıra olduğu gibi kalır."), tr(L"Sil"),
                        [id] { remove(id); }, true);
}

void openBuilder(const std::string& editId, std::optional<Seed> firstSeed) {
    if (!ctx().window) return;
    const Station* existing = editId.empty() ? nullptr : find(editId);
    if (!existing && static_cast<int>(all().size()) >= kMaxStations) {
        limitToast();
        return;
    }
    Station st;
    if (existing) st = *existing;
    if (firstSeed && !existing) st.seeds.push_back(*firstSeed);
    auto* d = ui::Dialog::open(ctx().window, existing ? tr(L"İstasyonu düzenle") : tr(L"Radyo oluştur"),
                               tr(L"Seçtiklerinden ve benzerlerinden sonu gelmeyen bir istasyon. Yeni şarkılar "
                                  L"ListenBrainz'den gelir."),
                               680);
    if (!d) return;
    auto* body = d->body()->add<BuilderBody>(st, d);
    if (existing) {
        const std::string id = existing->id;
        auto* del = d->addLeadingButton(tr(L"Sil"), ButtonKind::Ghost, [id] { Dispatcher::post([id] { confirmRemove(id); }); });
        del->setDestructive(true);
    }
    d->addButton(tr(L"Vazgeç"), ButtonKind::Ghost, {});
    d->addButton(tr(L"Kaydet"), ButtonKind::Secondary, [body] { body->commit(false); }, false);
    d->addButton(tr(L"Kaydet ve çal"), ButtonKind::Primary, [body] { body->commit(true); }, false);
    body->focusFirst();
}

bool canSeed(const catalog::Track& t) {
    return !t.id.empty() && !t.name.empty() && !t.artists.empty() && !t.artists.front().name.empty() &&
           !radio::isStationId(t.id) && !catalog::isPodcastId(t.id);
}

Seed seedOf(const catalog::Track& t) {
    Seed s{SeedKind::Track, t.id, t.name, t.artists.empty() ? std::string() : t.artists.front().name};
    if (!t.artists.empty() && isMbid(t.artists.front().id)) s.mbid = t.artists.front().id;
    s.image = pickImage(t.album.images);
    return s;
}

std::vector<PaletteCommand> paletteCommands() {
    std::vector<PaletteCommand> out;
    out.push_back({"cmd:build-radio", tr(L"Radyo oluştur"), tr(L"Radyo"), "radio", [] { openBuilder(); }});
    for (const auto& s : all())
        out.push_back({"cmd:station:" + s.id, i18n::format(tr(L"İstasyonu çal: {}"), {displayName(s)}), summary(s), "radio",
                       [id = s.id] { start(id); }});
    return out;
}

void buildSection(ui::Column* sec) {
    sec->clearChildren();
    const auto& list = all();
    auto* bar = sec->add<SectionHeader>(tr(L"Senin istasyonların"), list.empty() ? std::wstring() : std::to_wstring(list.size()));
    if (!list.empty()) bar->addLink(tr(L"Radyo oluştur"), "plus", [] { openBuilder(); });   // empty: the panel's button
    if (list.empty()) {
        emptyState(sec, "radio", tr(L"Kendi radyonu oluştur"),
                   tr(L"Sevdiğin sanatçılar, şarkılar, türler ya da bir ruh hali: hepsi sonu gelmeyen tek bir istasyonda."),
                   tr(L"Radyo oluştur"), [] { openBuilder(); }, "plus")
            ->setCompact(true);
        return;
    }
    auto* grid = sec->add<ui::Grid>(kTileMinW, 12.f, [](float) { return kTileH; });
    for (const auto& s : list) grid->add<StationCard>(s);
}

} // namespace st::app::stations
