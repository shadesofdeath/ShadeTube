// "Ana sayfayı düzenle" on the page, the pins and the support card (see HomeCustomize.h).
#include "app/HomeCustomize.h"

#include "app/Accounts.h"
#include "app/AppContext.h"
#include "app/BrowseWidgets.h"
#include "app/Components.h"
#include "app/DownloadSync.h"
#include "app/Preview.h"
#include "app/Router.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "spotify/SpotifyApi.h"
#include "ui/Window.h"

#ifdef _WIN32
#include <shellapi.h>
#else
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <cmath>

namespace st::app::home {

using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {

constexpr float kRowH = 52;
constexpr float kPad = 20;

std::function<void()> go(Route r) {
    return [r] {
        if (ctx().router) ctx().router->navigate(r);
    };
}

// ---- Editing state ----------------------------------------------------------------------------------------------------

struct EditState {
    bool on = false;
    std::vector<std::pair<std::weak_ptr<const void>, std::function<void()>>> listeners;
};
EditState& editState() {
    static EditState s;
    return s;
}

} // namespace

bool editing() { return editState().on; }

void setEditing(bool on) {
    auto& s = editState();
    if (s.on == on) return;
    s.on = on;
    std::erase_if(s.listeners, [](const auto& l) { return l.first.expired(); });
    auto ls = s.listeners;
    for (auto& [owner, fn] : ls)
        if (!owner.expired() && fn) fn();
}

void subscribeEditing(std::weak_ptr<const void> owner, std::function<void()> fn) {
    std::erase_if(editState().listeners, [](const auto& l) { return l.first.expired(); });
    if (fn) editState().listeners.emplace_back(std::move(owner), std::move(fn));
}

void openEditor() {
    if (ctx().router) ctx().router->navigate({RouteKind::Home});
    // After the navigation: a new Home page is built first (the old one ends editing as it goes).
    Dispatcher::post([] { setEditing(true); });
}

// ---- The editor -------------------------------------------------------------------------------------------------------

class EditorRow;

// The sections as a list: drag a row (or its arrows) to move it, the switch shows / hides it. Changes go straight to
// homelayout (saved); the page re-arranges and the editor follows (sync()).
class Editor : public ui::Widget {
public:
    struct RowInfo {
        std::string id;
        std::wstring title;
        bool hidden = false;
    };

    Editor();
    void sync(const std::vector<RowInfo>& rows);
    float preferredHeight(float w) override;
    void layout() override;
    void paint(Canvas& c) override;

    // EditorRow's mouse (positions in this widget's content space).
    void press(EditorRow* row, gfx::Point pos);
    void dragMove(EditorRow* row, gfx::Point pos);
    void drop(EditorRow* row);
    void moveBy(EditorRow* row, int delta);
    bool paintingDragged() const { return paintingDragged_; }
    const EditorRow* dragged() const { return dragging_ ? drag_ : nullptr; }

private:
    float headH(float w);
    bool stacked(float w) const { return w < 620; }
    float listTop() { return headH(rect().w); }
    int indexOf(const EditorRow* row) const;
    std::vector<std::string> ids() const;
    void placeRows(bool animate);

    gfx::Text title_, desc_;
    ui::Button *reset_, *done_;
    std::vector<EditorRow*> rows_;   // in the order shown
    EditorRow* drag_ = nullptr;
    bool dragging_ = false;
    int dragFrom_ = -1;
    float grabDy_ = 0, pressY_ = 0, dragY_ = 0;
    bool paintingDragged_ = false;
    float lastW_ = -1;
};

class EditorRow : public ui::Widget {
public:
    EditorRow(Editor& ed, std::string id) : id(std::move(id)), ed_(ed), title_(L"", type::body) {
        up_ = add<ui::Button>(ui::ButtonKind::Icon, L"", "chevron-up");
        down_ = add<ui::Button>(ui::ButtonKind::Icon, L"", "chevron-down");
        up_->setIconSize(16);
        down_->setIconSize(16);
        up_->setTooltip(tr(L"Yukarı taşı"));
        down_->setTooltip(tr(L"Aşağı taşı"));
        up_->onClick = [this] { ed_.moveBy(this, -1); };
        down_->onClick = [this] { ed_.moveBy(this, 1); };
        shown_ = add<ui::Toggle>();
        shown_->onChange = [this](bool on) {
            const std::string key = this->id;
            homelayout::update([&](homelayout::Layout& l) { homelayout::setHidden(l, key, !on); });
        };
    }

    const std::string id;
    ui::Anim y;
    bool placed = false;

    void set(const std::wstring& title, bool hidden, bool first, bool last) {
        if (title_.text() != title) title_.setText(title);
        hidden_ = hidden;
        shown_->setOn(!hidden, placed);
        up_->setEnabled(!first);
        down_->setEnabled(!last);
        shown_->setTooltip(hidden ? tr(L"Göster") : tr(L"Gizle"));
        invalidate();
    }

    void layout() override {
        const Rect r = rect();
        shown_->setRect({r.w - 16 - 40, std::round((r.h - 22) * 0.5f), 40, 22});
        down_->setRect({r.w - 16 - 40 - 20 - 28, std::round((r.h - 28) * 0.5f), 28, 28});
        up_->setRect({down_->rect().x - 4 - 28, std::round((r.h - 28) * 0.5f), 28, 28});
    }

    void paint(Canvas& c) override {
        if (ed_.dragged() == this && !ed_.paintingDragged()) return;   // drawn on top by the editor
        const Rect r = rect();
        const auto& col = colors();
        const bool lifted = ed_.dragged() == this;
        if (lifted) {
            c.shadow(r, gfx::radii().surface, 24, 8, col.shadowCard);
            c.fillRounded(r, gfx::radii().surface, col.bgRaised);
            c.strokeRounded(r.inset(0.5f), gfx::radii().surface, col.hairStrong);
        } else if (const float h = hover_; h > 0.001f) {
            c.fillRect(r, col.overlayHover.mulAlpha(h));
        }
        const float hv = lifted ? 1.f : static_cast<float>(hover_);
        c.icon("drag-handle", {r.x + 16, r.cy() - 8, 16, 16}, Color::lerp(col.fgTertiary, col.fgSecondary, hv));
        const float tx = r.x + 48;
        const float maxW = std::max(0.f, up_->rect().x - 16 - 48 - (hidden_ ? 80.f : 0.f));
        c.text(title_, {tx, r.y, maxW, r.h}, hidden_ ? col.fgTertiary : col.fgPrimary, gfx::VAlign::Center);
        if (hidden_) {
            static gfx::Text& label = *new gfx::Text(toUpperTr(tr(L"Gizli")), type::monoBadge);
            badge::draw(c, tx + std::min(maxW, std::ceil(title_.measure(maxW).w)) + 10, r.cy(), label, badge::Tone::Neutral);
        }
        paintChildren(c);
    }

    bool onMouseDown(const ui::MouseEvent& e) override {
        if (e.button != ui::MouseButton::Left) return false;
        ed_.press(this, e.pos);
        return true;
    }
    void onMouseMove(const ui::MouseEvent& e) override {
        if (pressed()) ed_.dragMove(this, e.pos);
    }
    void onMouseUp(const ui::MouseEvent&) override { ed_.drop(this); }
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }
    LPCWSTR cursor() const override { return IDC_SIZEALL; }

private:
    Editor& ed_;
    gfx::Text title_;
    bool hidden_ = false;
    ui::Button *up_, *down_;
    ui::Toggle* shown_;
    ui::Anim hover_;
};

Editor::Editor() : title_(tr(L"Ana sayfayı düzenle"), type::sectionTitle), desc_(L"", type::secondary) {
    gfx::TextOptions wrap;
    wrap.wrap = true;
    desc_.setOptions(wrap);
    desc_.setText(std::wstring(tr(L"Rafları sürükleyerek ya da oklarla sırala, istemediklerini gizle. Bir albümü, çalma "
                                  L"listesini ya da sanatçıyı menüsündeki \"Ana sayfaya sabitle\" ile en üste koyabilirsin.")));
    reset_ = add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Varsayılana dön"), "refresh");
    done_ = add<ui::Button>(ui::ButtonKind::Primary, tr(L"Bitti"), "check");
    reset_->onClick = [] { homelayout::update([](homelayout::Layout& l) { homelayout::reset(l); }); };
    done_->onClick = [] { setEditing(false); };
}

int Editor::indexOf(const EditorRow* row) const {
    const auto it = std::find(rows_.begin(), rows_.end(), row);
    return it == rows_.end() ? -1 : static_cast<int>(it - rows_.begin());
}

std::vector<std::string> Editor::ids() const {
    std::vector<std::string> out;
    for (const auto* r : rows_) out.push_back(r->id);
    return out;
}

void Editor::sync(const std::vector<RowInfo>& rows) {
    std::vector<EditorRow*> next;
    for (const auto& info : rows) {
        EditorRow* row = nullptr;
        for (auto* r : rows_)
            if (r->id == info.id) row = r;
        if (!row) row = add<EditorRow>(*this, info.id);
        next.push_back(row);
    }
    for (auto* r : rows_)
        if (std::find(next.begin(), next.end(), r) == next.end()) removeChild(r);
    rows_ = std::move(next);
    for (size_t i = 0; i < rows_.size(); ++i) rows_[i]->set(rows[i].title, rows[i].hidden, i == 0, i + 1 == rows_.size());
    reset_->setEnabled(homelayout::current().customized());
    placeRows(true);
    requestLayout();
}

float Editor::headH(float w) {
    const float bw = reset_->naturalWidth() + 8 + done_->naturalWidth();
    const float textW = stacked(w) ? w - 2 * kPad : w - 2 * kPad - bw - 24;
    const float h = kPad + 26 + 6 + std::ceil(desc_.measure(std::max(80.f, textW)).h) + kPad;
    return stacked(w) ? h + 40 + 4 : std::max(h, kPad + 40 + kPad);
}

float Editor::preferredHeight(float w) { return headH(w) + static_cast<float>(rows_.size()) * kRowH + 1; }

void Editor::layout() {
    const Rect r = rect();
    const float rw = std::ceil(reset_->naturalWidth()), dw = std::ceil(done_->naturalWidth());
    if (stacked(r.w)) {
        const float y = headH(r.w) - kPad - 40 + 4;
        reset_->setRect({kPad, y, rw, 40});
        done_->setRect({kPad + rw + 8, y, dw, 40});
    } else {
        done_->setRect({r.w - kPad - dw, kPad, dw, 40});
        reset_->setRect({done_->rect().x - 8 - rw, kPad, rw, 40});
    }
    placeRows(r.w == lastW_);   // a new width snaps (the header may have grown); a re-layout lets rows glide on
    lastW_ = r.w;
}

void Editor::placeRows(bool animate) {
    const Rect r = rect();
    const float top = listTop();
    for (size_t i = 0; i < rows_.size(); ++i) {
        auto* row = rows_[i];
        const float target = top + static_cast<float>(i) * kRowH;
        if (!row->placed || !animate) {
            row->y.snap(target);
            row->placed = true;
        } else if (row->y.target() != target) {
            row->y.to(target, ui::motion::microMs(ui::motion::normal), ui::Ease::Decelerate);
        }
        if (row == drag_ && dragging_) continue;
        row->setRect({0, std::round(row->y.value()), r.w, kRowH});
    }
}

void Editor::paint(Canvas& c) {
    const Rect r = rect();
    const auto& col = colors();
    // Rows glide to their slots (moved by a drag or the arrows); the dragged one follows the pointer.
    for (auto* row : rows_) {
        if (row == drag_ && dragging_) {
            const float top = listTop();
            const float y = std::clamp(dragY_ - grabDy_, top - kRowH * 0.5f, top + (static_cast<float>(rows_.size()) - 0.5f) * kRowH);
            row->setRect({0, y, r.w, kRowH});
        } else if (row->y.running() || std::round(row->y.value()) != row->rect().y) {
            row->setRect({0, std::round(row->y.value()), r.w, kRowH});
        }
    }
    const float radius = gfx::radii().surface;
    c.strokeRounded(r.inset(0.5f), radius, col.hairDefault);
    const float textW = stacked(r.w) ? r.w - 2 * kPad : reset_->rect().x - kPad - 24;
    c.text(title_, {r.x + kPad, r.y + kPad, textW, 26}, col.fgPrimary, gfx::VAlign::Center);
    c.text(desc_, {r.x + kPad, r.y + kPad + 32, std::max(80.f, textW), 200}, col.fgSecondary);
    const float top = r.y + listTop();
    c.hline(r.x, r.right(), top, col.hairDefault);
    for (size_t i = 1; i < rows_.size(); ++i) c.hline(r.x + 16, r.right() - 16, top + static_cast<float>(i) * kRowH, col.hairSubtle);
    paintChildren(c);
    if (drag_ && dragging_) {
        c.pushTransform(gfx::Matrix::Translation(r.x, r.y));
        paintingDragged_ = true;
        drag_->paint(c);
        paintingDragged_ = false;
        c.popTransform();
    }
}

void Editor::press(EditorRow* row, gfx::Point pos) {
    drag_ = row;
    dragging_ = false;
    dragFrom_ = indexOf(row);
    pressY_ = dragY_ = pos.y;
    grabDy_ = pos.y - row->rect().y;
}

void Editor::dragMove(EditorRow* row, gfx::Point pos) {
    if (row != drag_ || dragFrom_ < 0) return;
    dragY_ = pos.y;
    if (!dragging_) {
        if (std::abs(pos.y - pressY_) < 5) return;
        dragging_ = true;
    }
    // The slot under the dragged row's middle: the others make room for it.
    const float mid = dragY_ - grabDy_ + kRowH * 0.5f - listTop();
    const int slot = std::clamp(static_cast<int>(std::floor(mid / kRowH)), 0, static_cast<int>(rows_.size()) - 1);
    if (const int at = indexOf(row); at != slot && at >= 0) {
        rows_.erase(rows_.begin() + at);
        rows_.insert(rows_.begin() + slot, row);
        placeRows(true);
    }
    invalidate();
}

void Editor::drop(EditorRow* row) {
    if (row != drag_) return;
    const bool moved = dragging_;
    const int to = indexOf(row);
    const int from = dragFrom_;
    drag_ = nullptr;
    dragging_ = false;
    dragFrom_ = -1;
    row->y.snap(row->rect().y);
    if (!moved || to == from || from < 0) {
        placeRows(true);
        invalidate();
        return;
    }
    // The order before the drag: move() places the id at `to` of it (the rows already show the result).
    std::vector<std::string> before = ids();
    before.erase(before.begin() + to);
    before.insert(before.begin() + from, row->id);
    const std::string id = row->id;
    homelayout::update([&](homelayout::Layout& l) { homelayout::move(l, before, id, to); });
    placeRows(true);
    invalidate();
}

void Editor::moveBy(EditorRow* row, int delta) {
    const int at = indexOf(row);
    const int to = at + delta;
    if (at < 0 || to < 0 || to >= static_cast<int>(rows_.size())) return;
    const std::vector<std::string> shown = ids();
    const std::string id = row->id;
    homelayout::update([&](homelayout::Layout& l) { homelayout::move(l, shown, id, to); });
}

// ---- Sections ---------------------------------------------------------------------------------------------------------

class Sections::Section : public ui::Widget {
public:
    Section(std::string id, std::wstring title, std::string group, bool fixed)
        : id(std::move(id)), title(std::move(title)), group(std::move(group)), fixed(fixed) {
        hitTestVisible = false;
        content = add<ui::Column>(0.f);
    }
    const std::string id;
    std::wstring title;
    const std::string group;
    const bool fixed;
    ui::Column* content;
    bool hidden = false;
    float preferredHeight(float w) override { return content->preferredHeight(w); }
    void layout() override {
        const Rect r = rect();
        content->setRect({0, 0, r.w, r.h});
    }
    bool empty(float w) { return content->children().empty() || content->preferredHeight(w) < 0.5f; }
};

Sections::Sections() {
    hitTestVisible = false;
    editor_ = Widget::add<Editor>();
    editor_->setVisible(false);
    edit_ = Widget::add<ui::Button>(ui::ButtonKind::Secondary, tr(L"Ana sayfayı düzenle"), "edit");
    edit_->onClick = [] { home::setEditing(true); };
}

Sections::Section* Sections::find(const std::string& id) const {
    for (const auto& ch : children())
        if (auto* s = dynamic_cast<Section*>(ch.get()); s && s->id == id) return s;
    return nullptr;
}

ui::Column* Sections::add(const std::string& id, std::wstring title, const std::string& group, bool fixed) {
    std::string key = id;
    for (int n = 2; find(key); ++n) key = id + "#" + std::to_string(n);   // the same title twice (YouTube Music)
    auto* s = Widget::add<Section>(key, std::move(title), group, fixed);
    auto at = std::find_if(groupAt_.begin(), groupAt_.end(), [&](const auto& g) { return !group.empty() && g.first == group; });
    if (at != groupAt_.end()) {
        natural_.insert(natural_.begin() + static_cast<std::ptrdiff_t>(std::min(at->second, natural_.size())), key);
        ++at->second;
    } else {
        natural_.push_back(key);
    }
    requestLayout();
    return s->content;
}

ui::Column* Sections::addAfterFirst(const std::string& id, std::wstring title) {
    afterFirst_ = id;
    return add(id, std::move(title));
}

ui::Column* Sections::reset(const std::string& id) {
    auto* s = find(id);
    if (!s) return nullptr;
    s->content->clearChildren();
    requestLayout();
    return s->content;
}

void Sections::clearGroup(const std::string& group) {
    if (group.empty()) return;
    size_t first = natural_.size();
    for (size_t i = 0; i < natural_.size();) {
        auto* s = find(natural_[i]);
        if (s && s->group == group) {
            first = std::min(first, i);
            removeChild(s);
            natural_.erase(natural_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    std::erase_if(groupAt_, [&](const auto& g) { return g.first == group; });
    groupAt_.emplace_back(group, std::min(first, natural_.size()));
    requestLayout();
}

std::vector<std::string> Sections::naturalOrder() const {
    std::vector<std::string> order = natural_;
    if (afterFirst_.empty()) return order;
    const auto self = std::find(order.begin(), order.end(), afterFirst_);
    if (self == order.end()) return order;
    order.erase(self);
    const float w = rect().w > 0 ? rect().w : 900.f;
    for (size_t i = 0; i < order.size(); ++i) {
        auto* s = find(order[i]);
        if (s && !s->fixed && s->id != homelayout::kPinnedShelf && !s->hidden && !s->empty(w)) {
            order.insert(order.begin() + static_cast<std::ptrdiff_t>(i) + 1, afterFirst_);
            return order;
        }
    }
    order.push_back(afterFirst_);
    return order;
}

void Sections::arrange() {
    const auto& l = homelayout::current();
    for (const auto& ch : children())
        if (auto* s = dynamic_cast<Section*>(ch.get())) s->hidden = !s->fixed && l.isHidden(s->id);
    const std::vector<std::string> order = homelayout::arrange(naturalOrder(), l);
    // Children in that order (the tab order follows); the editor and the button stay in front.
    std::vector<std::unique_ptr<ui::Widget>> moved;
    for (const auto& id : order)
        if (auto* s = find(id)) moved.push_back(release(s));
    for (auto& w : moved) adopt(std::move(w));
    const float w = rect().w > 0 ? rect().w : 900.f;
    std::vector<Editor::RowInfo> rows;
    for (const auto& id : order) {
        auto* s = find(id);
        if (!s) continue;
        s->setVisible(!editing_ && !s->hidden);
        if (s->fixed) continue;
        if (s->hidden || !s->empty(w) || (editing_ && listed_.contains(s->id))) {
            rows.push_back({s->id, s->title, s->hidden});
            if (editing_) listed_.insert(s->id);
        }
    }
    editor_->sync(rows);
    edit_->setVisible(!editing_);
    requestLayout();
}

void Sections::setEditing(bool on) {
    if (editing_ == on) return;
    editing_ = on;
    editor_->setVisible(on);
    listed_.clear();
    arrange();
}

float Sections::place(float w, bool apply) {
    if (editing_) {
        const float h = editor_->preferredHeight(w);
        if (apply) {
            editor_->setRect({0, 0, w, h});
            for (const auto& ch : children())
                if (ch.get() != editor_) ch->setRect({0, 0, w, 0});
        }
        return h;
    }
    float y = 0;
    bool any = false;
    for (const auto& ch : children()) {
        auto* s = dynamic_cast<Section*>(ch.get());
        if (!s) continue;
        const float h = s->visible() ? s->preferredHeight(w) : 0.f;
        if (h < 0.5f) {
            if (apply) s->setRect({0, y, w, 0});
            continue;
        }
        if (any) y += gfx::metrics::sectionGap;
        if (apply) s->setRect({0, y, w, h});
        y += h;
        any = true;
    }
    // "Ana sayfayı düzenle" under the last section.
    if (any) y += gfx::metrics::sectionGap;
    if (apply) edit_->setRect({0, y, std::ceil(edit_->naturalWidth()), 36});
    return y + 36;
}

float Sections::preferredHeight(float w) { return place(w, false); }

void Sections::layout() { place(rect().w, true); }

// ---- Pins -------------------------------------------------------------------------------------------------------------

homelayout::Pin pinOf(std::string kind, std::string id, const std::string& name, const std::vector<catalog::Image>& images,
                      std::wstring subtitle) {
    homelayout::Pin p;
    if (kind == "playlist" && id == spotify::Api::kLikedSongsUri) {
        kind = "liked";
        id.clear();
    }
    p.kind = std::move(kind);
    p.id = std::move(id);
    p.name = name;
    p.subtitle = toUtf8(subtitle);
    if (const auto* img = catalog::pickImage(images, 300)) p.image = img->url;
    return p;
}

ui::MenuItem pinMenuItem(homelayout::Pin pin) {
    const bool pinned = homelayout::current().isPinned(pin.kind, pin.id);
    return {pinned ? tr(L"Ana sayfadan kaldır") : tr(L"Ana sayfaya sabitle"), "pin", L"", [pin, pinned]() mutable {
                pin.at = nowUnix();
                homelayout::update([&](homelayout::Layout& l) {
                    if (pinned) homelayout::unpin(l, pin.kind, pin.id);
                    else homelayout::pin(l, pin);
                });
                toast(pinned ? tr(L"Ana sayfadan kaldırıldı") : tr(L"Ana sayfaya sabitlendi"));
            }};
}

std::function<void(gfx::Point)> cardMenu(std::string kind, std::string id, std::string name, std::vector<catalog::Image> images) {
    return [kind = std::move(kind), id = std::move(id), name = std::move(name), images = std::move(images)](gfx::Point wp) {
        if (kind == "album") {
            showAlbumCardMenu(id, sync::Target{sync::Kind::Album, id, name, images}, wp);
        } else if (kind == "liked" || (kind == "playlist" && id == spotify::Api::kLikedSongsUri)) {
            showPlaylistCardMenu({RouteKind::Liked}, sync::likedTarget(), wp);
        } else if (kind == "playlist") {
            showPlaylistCardMenu({RouteKind::Playlist, id}, sync::Target{sync::Kind::Playlist, id, name, images}, wp);
        } else if (kind == "artist" && ctx().window) {
            ui::Menu::open(ctx().window, wp, {{tr(L"Aç"), "arrow-up-right", L"", go({RouteKind::Artist, id})},
                                              pinMenuItem(pinOf("artist", id, name, images, tr(L"Sanatçı")))});
        }
    };
}

void addPinnedShelf(ui::Column* c, const std::function<std::optional<Item>(const std::string& context)>& resolve) {
    const auto& pins = homelayout::current().pins;
    if (pins.empty()) return;
    ui::Widget* row = addShelf(c, tr(L"Sabitlenenler"), std::to_wstring(pins.size()));
    for (const auto& p : pins) {
        const std::string context = p.kind == "liked" ? std::string("liked") : p.kind + ":" + p.id;
        std::optional<Item> it = resolve ? resolve(context) : std::nullopt;
        Route open;
        Placeholder ph = Placeholder::Playlist;
        bool circle = false, playable = true;
        if (p.kind == "album") {
            open = {RouteKind::Album, p.id};
            ph = Placeholder::Album;
        } else if (p.kind == "artist") {
            open = {RouteKind::Artist, p.id};
            ph = Placeholder::Artist;
            circle = true;
            playable = false;
        } else if (p.kind == "liked") {
            open = {RouteKind::Liked};
        } else if (p.kind == "smart") {
            open = {RouteKind::SmartList, p.id};
        } else {
            open = {RouteKind::Playlist, p.id};
        }
        std::vector<catalog::Image> images;
        std::wstring title = toWide(p.name), subtitle = toWide(p.subtitle);
        if (it) {
            title = it->title;
            subtitle = it->subtitle;
            images = it->images;
        } else if (!p.image.empty()) {
            images.push_back({p.image, 0, 0});
        }
        if (p.kind == "liked" && title.empty()) title = tr(L"Beğenilen Şarkılar");
        auto* card = row->add<MediaCard>(std::move(title), std::move(subtitle), std::move(images),
                                         circle ? MediaCard::Shape::Circle : MediaCard::Shape::Square, ph);
        card->previewTarget = preview::collectionTarget(open, toWide(p.name), {});
        card->onOpen = go(open);
        Route play = open;
        play.id += "#play";
        if (playable) card->onPlay = go(play);
        card->onContext = [p, open, play, playable](gfx::Point wp) {
            if (!ctx().window) return;
            std::vector<ui::MenuItem> items{{tr(L"Aç"), "arrow-up-right", L"", go(open)}};
            if (playable) items.push_back({tr(L"Çal"), "play", L"", go(play)});
            items.push_back(ui::MenuItem::sep());
            items.push_back(pinMenuItem(p));
            ui::Menu::open(ctx().window, wp, std::move(items));
        };
    }
}

// ---- Support ----------------------------------------------------------------------------------------------------------

void openSupportPage() {
    ST_LOG_INFO("support", "opening {}", toUtf8(kSupportUrl));
    if (wchar_t buf[8]; GetEnvironmentVariableW(L"SHADETUBE_NO_BROWSER", buf, 8) > 0) return;   // dev: logged only
    ShellExecuteW(nullptr, L"open", kSupportUrl, nullptr, nullptr, SW_SHOWNORMAL);
}

bool supportCardDue(int64_t hiddenAt, int64_t nowUnix) {
    return hiddenAt <= 0 || nowUnix - hiddenAt >= kSupportSnoozeDays * 86'400 || nowUnix < hiddenAt;
}

namespace {

// A quiet card: the accent cup, two lines, "Bir kahve ısmarla" and a ×. Side by side on a wide page, the button under
// the text on a narrow one.
class SupportCard : public ui::Widget {
public:
    SupportCard()
        : title_(tr(L"ShadeTube'a destek ol"), type::body.withSize(15)),
          text_(tr(L"ShadeTube reklamsız, ücretsiz ve tek bir geliştiricinin emeği. Gelişmeye devam etmesi için bir kahve "
                   L"ısmarlayabilirsin."),
                type::secondary) {
        gfx::TextOptions wrap;
        wrap.wrap = true;
        text_.setOptions(wrap);
        give_ = add<ui::Button>(ui::ButtonKind::Primary, tr(L"Bir kahve ısmarla"), "coffee");
        give_->onClick = [] { openSupportPage(); };
        give_->setTooltip(L"buymeacoffee.com/berkayay");
        close_ = add<ui::Button>(ui::ButtonKind::Icon, L"", "close");
        close_->setIconSize(14);
        close_->setTooltip(tr(L"Kartı gizle"));
        close_->onClick = [this] {
            Settings::get().supportCardHiddenAt = nowUnix();
            Settings::get().markDirty();
            setVisible(false);
            toast(tr(L"Kart gizlendi. Ayarlar › Hakkında'dan istediğin zaman destek olabilirsin."));
        };
    }

    float preferredHeight(float w) override {
        const float textH = std::ceil(title_.measure(textW(w)).h) + 4 + std::ceil(text_.measure(textW(w)).h);
        const float body = std::max(40.f, textH);
        return stacked(w) ? kPad + body + 14 + 40 + kPad : kPad + std::max(body, 40.f) + kPad;
    }

    void layout() override {
        const Rect r = rect();
        const float bw = std::ceil(give_->naturalWidth());
        close_->setRect({r.w - 10 - 28, 10, 28, 28});
        if (stacked(r.w)) {
            give_->setRect({kTextX, r.h - kPad - 40, bw, 40});
        } else {
            give_->setRect({r.w - kPad - 28 - 12 - bw, std::round((r.h - 40) * 0.5f), bw, 40});
        }
    }

    void paint(Canvas& c) override {
        const Rect r = rect();
        const auto& col = colors();
        const auto& acc = accent();
        const float radius = gfx::radii().surface;
        c.fillRounded(r, radius, acc.tint06);
        c.strokeRounded(r.inset(0.5f), radius, col.hairDefault);
        const float tw = textW(r.w);
        const float th = std::ceil(title_.measure(tw).h), bh = std::ceil(text_.measure(tw).h);
        const float body = th + 4 + bh;
        const float top = stacked(r.w) ? r.y + kPad : r.y + std::round((r.h - body) * 0.5f);
        const float iconCy = stacked(r.w) ? top + 20 : r.cy();
        c.fillCircle({r.x + kPad + 20, iconCy}, 20, acc.tint12);
        c.icon("coffee", {r.x + kPad + 10, iconCy - 10, 20, 20}, acc.base);
        c.text(title_, {r.x + kTextX, top, tw, th}, col.fgPrimary);
        c.text(text_, {r.x + kTextX, top + th + 4, tw, bh + 2}, col.fgSecondary);
        paintChildren(c);
    }

private:
    static constexpr float kTextX = kPad + 40 + 16;
    bool stacked(float w) const { return w < 640; }
    float textW(float w) const {
        const float right = stacked(w) ? kPad + 28 : kPad + 28 + 12 + std::ceil(give_->naturalWidth()) + 24;
        return std::max(120.f, w - kTextX - right);
    }
    gfx::Text title_, text_;
    ui::Button *give_, *close_;
};

} // namespace

void addSupportCard(ui::Column* c) {
    if (!supportCardDue(Settings::get().supportCardHiddenAt, nowUnix())) return;
    c->add<SupportCard>();
}

} // namespace st::app::home

namespace st::app {

void initHomeLayout() {
    // The active Spotify account's layout (app/Accounts); the profile's own without an account.
    homelayout::setStoreFile(accounts::file(L"home-layout.json"));
    ctx().accountEnterHooks.push_back([] { homelayout::setStoreFile(accounts::file(L"home-layout.json")); });
}

} // namespace st::app
