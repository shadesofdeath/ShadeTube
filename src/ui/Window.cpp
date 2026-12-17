#include "ui/Window.h"

// The platform-neutral half of ui::Window: overlays, focus and keyboard navigation, hover and tooltips, key dispatch,
// press and hold, layout and painting the layers. The native window is Window_win.cpp (Win32 + Direct2D) or
// Window_gtk.cpp (GTK 4 + cairo).

#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Acrylic.h"
#include "ui/Anim.h"
#include "ui/Layout.h"
#include "ui/Micro.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <typeinfo>

namespace st::ui {

using gfx::ComPtr;

namespace {

constexpr double kTooltipDelay = 400;

// Moving from one tooltip to the next within this time shows the next one after kTooltipReshow instead of the full
// delay (as Windows' own tooltips do); fade in / out (motion-spec "Tooltip": in 120 ms).
constexpr double kTooltipReshowWindow = 300, kTooltipReshow = 60, kTooltipIn = 120, kTooltipOut = 90;

} // namespace

void Window::setRoot(std::unique_ptr<Widget> root) {
    root_ = std::move(root);
    root_->window_ = this;
    scheduleLayout();
}

Widget* Window::pushOverlay(std::unique_ptr<Widget> overlay, bool modal) {
    overlay->window_ = this;
    auto* layer = dynamic_cast<OverlayLayer*>(overlay.get());
    overlays_.push_back({std::move(overlay), modal, layer});
    auto* raw = overlays_.back().widget.get();
    raw->setRect(clientRect());
    if (modal) {
        if (capture_) {
            capture_->pressed_ = false;
            capture_ = nullptr;
            releaseMouseCapture();
        }
        // Trap keyboard focus: remember who had it, take it off the layer below and give the overlay's first tab
        // stop focus after the next layout (a Dialog's content is added after open() returns). A widget the
        // opener focuses itself (box->focus()) wins over that.
        savedFocus_.push_back({raw, focus_});
        pendingOverlayFocus_ = raw;
        if (focus_) setFocus(nullptr);
        scheduleLayout();
        // A keyboard-focus tooltip (not cleared by a click here) would be painted over the menu / dialog.
        tipWidget_ = nullptr;
        tipText_.clear();
    }
    updateHover(nullptr);
    invalidate();
    return raw;
}

void Window::removeOverlay(Widget* overlay) {
    auto it = std::find_if(overlays_.begin(), overlays_.end(), [&](const auto& e) { return e.widget.get() == overlay; });
    if (it == overlays_.end()) return;
    // Focus to give back (kept valid by forget() while the overlay was open).
    Widget* previous = nullptr;
    bool restore = false;
    if (auto s = std::find_if(savedFocus_.begin(), savedFocus_.end(), [&](const SavedFocus& f) { return f.overlay == overlay; });
        s != savedFocus_.end()) {
        previous = s->previous;
        restore = true;
        savedFocus_.erase(s);
    }
    forget(overlay);
    auto owned = std::move(it->widget);
    OverlayLayer* layer = it->layer;
    overlays_.erase(it);
    owned->window_ = nullptr;
    // A close animation keeps it on screen a little longer (painted, nothing else); render() deletes it after.
    if (layer && layer->exiting()) exiting_.push_back(std::move(owned));
    else deferDelete(std::move(owned));
    // setFocus() hands it on again if another modal overlay still covers `previous`.
    if (restore && !focus_ && previous) setFocus(previous);
    invalidate();
}

bool Window::hasModal() const {
    return std::any_of(overlays_.begin(), overlays_.end(), [](const auto& e) { return e.modal; });
}

void Window::invalidate() {
    dirty_ = true;
    dirtyBackdrop_ = true;
    dirtyForeground_ = true;
}

void Window::invalidateForeground() {
    dirty_ = true;
    dirtyForeground_ = true;
}

void Window::invalidateFrom(const Widget* source, const Widget* top) {
    dirty_ = true;
    if (top != root_.get()) {
        dirtyForeground_ = true;
    } else if (source && source != root_.get() && isBackdropWidget) {
        if (isBackdropWidget(source)) dirtyBackdrop_ = true;
        else dirtyForeground_ = true;
    } else {
        dirtyBackdrop_ = true;
        dirtyForeground_ = true;
    }
    if (!source || !top || top != root_.get()) return;
    // Where the source is, with room for what widgets paint around themselves (hover shadows, glows).
    constexpr float kSpill = 24;
    noteChange(source->toWindow(source->rect()).inset(-kSpill));
}

void Window::noteChange(const Rect& r) {
    ++contentGen_;
    // The same widget asking again (a ticking label): one entry, moved to the new generation.
    if (!changes_.empty()) {
        const Rect& last = changes_.back().r;
        if (last.x == r.x && last.y == r.y && last.w == r.w && last.h == r.h) {
            changes_.back().gen = contentGen_;
            return;
        }
    }
    changes_.push_back({contentGen_, r});
    constexpr size_t kKeep = 64;
    if (changes_.size() > kKeep) {
        droppedGen_ = changes_.front().gen;
        changes_.erase(changes_.begin());
    }
}

uint64_t Window::lastChangeIn(uint64_t since, const Rect& area) const {
    if (since < droppedGen_) return contentGen_;   // older than what is kept: count it as changed
    for (auto it = changes_.rbegin(); it != changes_.rend() && it->gen > since; ++it)
        if (it->r.intersects(area)) return it->gen;
    return 0;
}

void Window::invalidateAfter(double ms) { wakeAt_ = std::min(wakeAt_, frame::realNow() + ms); }

void Window::invalidateAfterShown(double ms) {
    // frame::now() is this frame's presentation time (later than now while painting); never earlier than a plain
    // invalidateAfter(ms) would wake.
    wakeAt_ = std::min(wakeAt_, std::max(frame::now(), frame::realNow()) + ms);
}

void Window::invalidateAfterShown(double ms, const Rect& area) {
#ifdef _WIN32
    (void)area;
    invalidateAfterShown(ms);
#else
    if (area.empty()) return;
    areaWakeAt_ = std::min(areaWakeAt_, std::max(frame::now(), frame::realNow()) + ms);
    addDirtyArea(wakeAreas_, area);
#endif
}

void addDirtyArea(std::vector<Rect>& areas, const Rect& r) {
    if (r.empty()) return;
    const auto size = [](const Rect& a) { return a.w * a.h; };
    const auto unite = [](const Rect& a, const Rect& b) {
        const float l = std::min(a.x, b.x), t = std::min(a.y, b.y);
        return Rect{l, t, std::max(a.right(), b.right()) - l, std::max(a.bottom(), b.bottom()) - t};
    };
    // Joined with one it overlaps or touches when that costs little; the joined one may then join another.
    Rect cur = r;
    for (bool joined = true; joined;) {
        joined = false;
        for (size_t i = 0; i < areas.size(); ++i) {
            const Rect& a = areas[i];
            if (a.x > cur.right() || cur.x > a.right() || a.y > cur.bottom() || cur.y > a.bottom()) continue;
            const Rect u = unite(a, cur);
            if (size(u) > 1.6f * (size(a) + size(cur))) continue;   // e.g. a strip down one edge and one along another
            cur = u;
            areas.erase(areas.begin() + static_cast<std::ptrdiff_t>(i));
            joined = true;
            break;
        }
    }
    areas.push_back(cur);
    if (areas.size() > kMaxDirtyAreas) {
        Rect all = areas.front();
        for (const Rect& a : areas) all = unite(all, a);
        areas.assign(1, all);
    }
}

void Window::scheduleLayout() {
    layoutDirty_ = true;
    invalidate();
}

void Window::setFocus(Widget* w) {
    if (w == focus_) return;
    if (Widget* scope = focusScope(); w && scope != root_.get() && !inScope(w)) {
        // Focus trap: a widget below the open modal overlay (a page behind a Dialog focusing its search box after a
        // global shortcut navigated) gets focus when that overlay closes, not now.
        for (auto it = savedFocus_.rbegin(); it != savedFocus_.rend(); ++it) {
            if (it->overlay == scope) {
                it->previous = w;
                break;
            }
        }
        return;
    }
    Widget* old = focus_;
    focus_ = w;
    if (w) {
        navStart_ = w;
        lost_ = {};
    }
    if (old) old->onFocusChanged(false);
    if (w) w->onFocusChanged(true);
    if (w && focusVisible_) restartRing();
    // Dev (SHADETUBE_FOCUS_LOG=1): every focus change with the widget's class, its window rect and tooltip, to check a
    // page's Tab order without a screen (e.g. SHADETUBE_OVERLAY_DEMO's key=Tab steps).
    static const bool logFocus = [] {
#ifdef _WIN32
        wchar_t b[8]{};
        return GetEnvironmentVariableW(L"SHADETUBE_FOCUS_LOG", b, 8) > 0 && b[0] == L'1';
#else
        const char* v = std::getenv("SHADETUBE_FOCUS_LOG");
        return v && v[0] == '1';
#endif
    }();
    if (logFocus && w) {
        const Rect r = w->toWindow(w->focusRect());
        ST_LOG_INFO("focus", "{} at {:.0f},{:.0f} {:.0f}x{:.0f}{}", typeid(*w).name(), r.x, r.y, r.w, r.h,
                    w->tooltip().empty() ? std::string() : " \"" + toUtf8(w->tooltip()) + "\"");
    }
    invalidate();
}

void Window::restartRing() {
    // motion-spec "Focus ring (keyboard)": opacity 0 -> 1, 120 ms standard (instant with reduce-motion).
    ringAlpha_.snap(0);
    ringAlpha_.to(1, motion::fast, Ease::Standard);
}

void Window::focusByKeyboard(Widget* w) {
    const bool wasVisible = focusVisible_;
    focusVisible_ = true;
    if (w != focus_) setFocus(w);            // restarts the ring
    else if (!wasVisible && w) restartRing();
    if (w && w != focus_) return;            // below an open modal overlay: deferred by setFocus()
    // An icon button's tooltip is its only label: show it after the usual hover delay (rapid Tabbing never flashes
    // tooltips). The next mouse move over something else replaces it, a click or an activation key hides it.
    tipText_.clear();
    tipWidget_ = nullptr;
    if (w && !w->tooltip().empty()) {
        tipWidget_ = w;
        tipHoverStart_ = frame::realNow();
        invalidateAfter(kTooltipDelay + 10);
    }
    if (w) w->scrollIntoView();              // last: scroll listeners may rebuild content (forget() then cleans up)
    invalidate();
}

Widget* Window::focusScope() const {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it)
        if (it->modal) return it->widget.get();
    return root_.get();
}

bool Window::inScope(const Widget* w) const {
    if (!w) return false;
    while (w->parent_) w = w->parent_;
    return w == focusScope();
}

namespace {

// `w` and all its ancestors are visible.
bool shown(const Widget* w) {
    for (; w; w = w->parent())
        if (!w->visible()) return false;
    return true;
}

// Window position of `p`'s content space origin (where a child at {0, 0} would be).
Point contentOrigin(const Widget* p) {
    const Rect r = p->toWindow(p->rect());
    const Point o = p->contentOffset();
    return {r.x + o.x, r.y + o.y};
}

// Pre-order walk collecting tab stops. Hidden / disabled subtrees are still walked (eligible = false) so that the
// position of an anchor inside them is known. anchorPos = number of stops that precede `anchor`.
void collectStops(Widget* node, bool eligible, const Widget* anchor, std::vector<Widget*>& stops, int& anchorPos) {
    eligible = eligible && node->visible() && node->enabled();
    const bool empty = node->rect().w <= 0 || node->rect().h <= 0;
    if (node == anchor) anchorPos = static_cast<int>(stops.size());
    if (eligible && node->focusable && !empty) stops.push_back(node);
    if (empty && node->clipsChildren) eligible = false;   // nothing inside can be seen
    for (const auto& c : node->children()) collectStops(c.get(), eligible, anchor, stops, anchorPos);
}

} // namespace

bool Window::moveFocus(bool forward) {
    Widget* scope = focusScope();
    if (!scope) return false;
    // Start from the focused widget, else from the last click / the parent of a destroyed focused widget.
    const Widget* anchor = inScope(focus_) ? focus_ : inScope(navStart_) ? navStart_ : nullptr;
    std::vector<Widget*> stops;
    int anchorPos = -1;
    collectStops(scope, true, anchor, stops, anchorPos);
    if (stops.empty()) return false;
    const int n = static_cast<int>(stops.size());
    int next = forward ? 0 : n - 1;
    if (anchorPos >= 0) {
        const bool anchorIsStop = anchorPos < n && stops[anchorPos] == anchor;
        next = forward ? (anchorIsStop ? anchorPos + 1 : anchorPos) : anchorPos - 1;
        next = (next % n + n) % n;   // wrap around
    }
    focusByKeyboard(stops[next]);
    return true;
}

void Window::applyPendingOverlayFocus() {
    Widget* overlay = pendingOverlayFocus_;
    if (!overlay) return;
    pendingOverlayFocus_ = nullptr;
    if (overlay != focusScope() || inScope(focus_)) return;   // closed meanwhile, or the opener focused a field
    std::vector<Widget*> stops;
    int unused = -1;
    collectStops(overlay, true, nullptr, stops, unused);
    if (stops.empty()) return;   // Menu: keys go to the overlay itself
    // Dialog: first field, else its default button (ring only in keyboard modality).
    Widget* first = stops.front();
    if (auto* layer = dynamic_cast<OverlayLayer*>(overlay)) first = layer->initialFocus(first);
    if (!first) first = stops.front();
    setFocus(first);
    if (focusVisible_) first->scrollIntoView();
}

void Window::applyFocusRestore() {
    if (!lost_.parent) return;
    if (focus_ || !focusVisible_ || frame::realNow() > lost_.until || !inScope(lost_.parent)) {
        lost_ = {};
        return;
    }
    std::vector<Widget*> stops;
    int unused = -1;
    collectStops(lost_.parent, true, nullptr, stops, unused);
    const Point o = contentOrigin(lost_.parent);
    for (Widget* s : stops) {
        if (typeid(*s) != *lost_.type) continue;
        const Rect r = s->toWindow(s->focusRect());
        const Rect& l = lost_.rect;
        if (std::abs(r.x - o.x - l.x) < 1.5f && std::abs(r.y - o.y - l.y) < 1.5f && std::abs(r.w - l.w) < 1.5f &&
            std::abs(r.h - l.h) < 1.5f) {
            lost_ = {};
            setFocus(s);
            ringAlpha_.snap(1);   // same spot as before: no fade
            return;
        }
    }
    // No match yet: the rebuild may still be queued (Dispatcher::post); retried after the next layout until `until`.
}

void Window::forget(Widget* w) {
    // Also forget descendants (they die with w).
    std::function<bool(const Widget*)> contains = [&](const Widget* node) {
        if (!node) return false;
        for (const Widget* p = node; p; p = p->parent_)
            if (p == w) return true;
        return false;
    };
    if (contains(hover_)) hover_ = nullptr;
    if (contains(capture_)) {
        capture_ = nullptr;
        releaseMouseCapture();
    }
    // A destroyed focused widget (e.g. its page was replaced) leaves Tab starting at its surviving parent. In the
    // destructor path the parent is forgotten first, so navStart_ never points into a dying subtree.
    if (contains(focus_)) {
        if (focusVisible_ && w->parent_) {   // release path: everything is still attached and alive here
            const Point o = contentOrigin(w->parent_);
            const Rect fr = focus_->toWindow(focus_->focusRect());
            lost_ = {w->parent_, &typeid(*focus_), {fr.x - o.x, fr.y - o.y, fr.w, fr.h}, frame::realNow() + 1000};
        }
        focus_ = nullptr;
        navStart_ = w->parent_;
    }
    if (contains(navStart_)) navStart_ = w->parent_;
    if (contains(lost_.parent)) lost_ = {};
    for (auto& s : savedFocus_)
        if (contains(s.previous)) s.previous = nullptr;
    std::erase_if(savedFocus_, [&](const SavedFocus& s) { return s.overlay == w; });
    if (contains(pendingOverlayFocus_)) pendingOverlayFocus_ = nullptr;
    if (contains(pressing_)) pressing_ = nullptr;
    if (contains(holdWidget_)) {
        holdWidget_ = nullptr;
        if (hold_.pending()) hold_.cancel();
    }
    if (contains(tipWidget_)) {
        tipWidget_ = nullptr;
        tipText_.clear();
    }
}

void Window::widgetHidden(Widget* w) {
    for (const Widget* p = tipWidget_; p; p = p->parent_) {
        if (p != w) continue;
        tipWidget_ = nullptr;   // e.g. a keyboard-focus tooltip of a title-bar button hidden by Now Playing
        tipText_.clear();
        break;
    }
    for (const Widget* p = focus_; p; p = p->parent_) {
        if (p != w) continue;
        Widget* was = focus_;
        setFocus(nullptr);
        navStart_ = was;   // kept valid by forget()
        return;
    }
}

void Window::deferDelete(std::unique_ptr<Widget> w) {
    graveyard_.push_back(std::move(w));
    invalidate();
}

void Window::runLayout() {
    if (!layoutDirty_) return;
    layoutDirty_ = false;
    const Rect r = clientRect();
    if (root_) {
        if (root_->layoutPending_) noteChange(r);   // the tree itself asked for a layout (not only an overlay)
        root_->layoutPending_ = true;
        root_->setRect(r);
    }
    for (auto& o : overlays_) {
        o.widget->layoutPending_ = true;
        o.widget->setRect(r);
    }
    applyPendingOverlayFocus();
    applyFocusRestore();
}

// The tree, the open overlays (each may first capture what is below it: prepareBackdrop) and, on top, the overlays
// playing their close animation, so no capture ever contains one that is going away.
void Window::paintLayers(Canvas& c) {
    // An open overlay that covers the whole window (coversWindow) hides everything below it: start there.
    size_t first = 0;
    for (size_t i = overlays_.size(); i-- > 0;)
        if (overlays_[i].layer && overlays_[i].layer->coversWindow()) {
            first = i + 1;
            break;
        }
    if (first == 0 && root_) root_->paint(c);
    for (size_t i = first > 0 ? first - 1 : 0; i < overlays_.size(); ++i) {
        if (overlays_[i].layer) overlays_[i].layer->prepareBackdrop(c, *this);
        overlays_[i].widget->paint(c);
    }
    for (auto& w : exiting_) w->paint(c);
    if (!exiting_.empty()) frame::requestNext();   // one more frame after the last one deletes them
}

void Window::relayoutAll() {
    const std::function<void(Widget*)> mark = [&](Widget* w) {
        w->layoutPending_ = true;
        for (auto& child : w->children_) mark(child.get());
    };
    if (root_) mark(root_.get());
    for (auto& o : overlays_) mark(o.widget.get());
    scheduleLayout();
}

Widget* Window::hitTest(Point p) {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it) {
        if (Widget* hit = it->widget->hitTest(p)) return hit;
        if (it->modal) return nullptr;
    }
    return root_ ? root_->hitTest(p) : nullptr;
}

void Window::updateHover(Widget* hit) {
    if (hit && !hit->enabled_) hit = nullptr;
    if (hit == hover_) return;
    // Leave/enter along the ancestor chains (so a card stays "hovered" while over its play button).
    std::vector<Widget*> oldChain, newChain;
    for (Widget* w = hover_; w; w = w->parent_) oldChain.push_back(w);
    for (Widget* w = hit; w; w = w->parent_) newChain.push_back(w);
    for (Widget* w : oldChain) {
        if (std::find(newChain.begin(), newChain.end(), w) == newChain.end()) {
            w->hovered_ = false;
            w->onMouseLeave();
        }
    }
    for (auto it = newChain.rbegin(); it != newChain.rend(); ++it) {
        if (!(*it)->hovered_) {
            (*it)->hovered_ = true;
            (*it)->onMouseEnter();
        }
    }
    hover_ = hit;
    // Tooltip: restart the delay for the new widget.
    tipText_.clear();
    tipWidget_ = nullptr;
    for (Widget* w = hit; w; w = w->parent_) {
        if (!w->tooltip().empty()) {
            tipWidget_ = w;
            tipHoverStart_ = frame::realNow();
            // Gliding along a row of buttons: once one tooltip was up, the next follows almost at once.
            if (tipHoverStart_ - tip_.lastVisible < kTooltipReshowWindow) tipHoverStart_ -= kTooltipDelay - kTooltipReshow;
            invalidateAfter(tipHoverStart_ + kTooltipDelay + 10 - frame::realNow());
            break;
        }
    }
    invalidate();
}

void Window::simulatePointer(Point pos) {
    updateHover(hitTest(pos));
    if (hover_) hover_->onMouseMove(makeEvent(hover_, pos, MouseButton::Left, 0));
    invalidate();
}

void Window::showTooltipFor(Widget* w) {
    tipWidget_ = w;
    tipHoverStart_ = frame::realNow() - kTooltipDelay;
    invalidate();
}

namespace {

std::function<std::wstring(std::string_view)>& tooltipHintResolver() {
    static std::function<std::wstring(std::string_view)> resolver;
    return resolver;
}

} // namespace

void Window::setTooltipHintResolver(std::function<std::wstring(std::string_view id)> resolver) {
    tooltipHintResolver() = std::move(resolver);
}

void Window::paintTooltip(Canvas& c) {
    // Spec "Tooltip": h 28, padX 10, bg.elevated, hairline.strong, B 12 fg.primary, 8 from the anchor; motion-spec:
    // delay 400 ms, opacity 0 -> 1 and 4 DIP up in 120 ms (standard). It fades out (90 ms) when its widget loses the
    // hover, on the overlay family's surface (ui/Acrylic).
    const double now = frame::realNow();
    std::wstring text;
    float in = 1;
    if (tipWidget_ && !capture_ && now - tipHoverStart_ >= kTooltipDelay) {
        text = tipWidget_->tooltip();
        const double d = overlay::duration(kTooltipIn);
        in = d > 0 ? std::min(1.f, static_cast<float>((now - tipHoverStart_ - kTooltipDelay) / d)) : 1.f;
    }
    if (!text.empty()) {
        if (tip_.shown && tip_.outStart < 0 && text != tip_.text) in = 1.f;   // its text changed in place: no new fade
        tip_.shown = true;
        tip_.text = std::move(text);
        tip_.anchor = tipWidget_->toWindow(tipWidget_->rect());
        tip_.alpha = in;
        tip_.outStart = -1;
        tip_.lastVisible = now;
    } else if (tip_.shown) {
        if (tip_.outStart < 0) {
            tip_.outStart = now;
            tip_.outFrom = tip_.alpha;
        }
        const double d = overlay::duration(kTooltipOut);
        const float k = d > 0 ? static_cast<float>((now - tip_.outStart) / d) : 1.f;
        if (k >= 1.f) {
            tip_.shown = false;
            tipMaterial_->release();
            return;
        }
        tip_.alpha = tip_.outFrom * (1 - k);
        tip_.lastVisible = now;
    } else {
        return;
    }
    if (tip_.alpha < 1.f || tip_.outStart >= 0) frame::requestNext();
    const auto& col = gfx::colors();
    // "Label\tHint": the hint (a key combo) after the label, as menus show shortcuts.
    std::wstring_view label = tip_.text, hint;
    std::wstring resolved;
    if (const size_t tab = tip_.text.find(L'\t'); tab != std::wstring::npos) {
        label = std::wstring_view(tip_.text).substr(0, tab);
        hint = std::wstring_view(tip_.text).substr(tab + 1);
        if (!hint.empty() && hint.front() == L'@') {
            const std::wstring_view id = hint.substr(1);
            std::string key;   // action ids are ASCII
            for (const wchar_t ch : id) key += static_cast<char>(ch);
            resolved = tooltipHintResolver() ? tooltipHintResolver()(key) : std::wstring();
            hint = resolved;
        }
    }
    auto layout = gfx::makeLayout(label, gfx::type::caption, 320);
    const gfx::TextMetrics m = gfx::textMetrics(layout.Get());
    gfx::ComPtr<gfx::TextLayout> hintLayout;
    gfx::TextMetrics hm{};
    constexpr float kHintGap = 12;
    if (!hint.empty()) {
        hintLayout = gfx::makeLayout(hint, gfx::type::monoMeta, 160);
        hm = gfx::textMetrics(hintLayout.Get());
    }
    const float w = std::ceil(m.width) + (hintLayout ? kHintGap + std::ceil(hm.width) : 0.f) + 20, h = 28;
    const float x = std::clamp(tip_.anchor.cx() - w * 0.5f, 8.f, widthDip_ - w - 8);
    float y = tip_.anchor.bottom() + 8;
    if (y + h > heightDip_ - 8) y = tip_.anchor.y - 8 - h;
    const Rect box{std::round(x), std::round(y), w, h};
    tipMaterial_->capture(c, *this, box, overlay::surfaceColor(overlay::Elevation::Tooltip));
    const float e = ease(Ease::Standard, tip_.alpha);
    const float rise = tip_.outStart < 0 ? (1 - e) * 4 : 0;   // rises in, fades out in place
    c.pushOpacity(e);
    c.pushTransform(gfx::Matrix::Translation(0, rise));
    paintOverlaySurface(c, box, overlay::Elevation::Tooltip, tipMaterial_.get());
    c.text(layout.Get(), box.x + 10, box.y + (h - m.height) * 0.5f, col.fgPrimary);
    if (hintLayout)
        c.text(hintLayout.Get(), box.x + 10 + std::ceil(m.width) + kHintGap, box.y + (h - hm.height) * 0.5f, col.fgTertiary);
    c.popTransform();
    c.popLayer();
}

void Window::paintFocusRing(Canvas& c) {
    Widget* f = focus_;
    if (!f || !focusVisible_ || !inScope(f)) return;
    const FocusShape shape = f->focusShape();
    if (shape == FocusShape::None) return;
    for (const Widget* w = f; w; w = w->parent_)
        if (!w->visible_ || !w->enabled_) return;
    const Rect fr = f->toWindow(f->focusRect());
    if (fr.empty()) return;
    // Clip like the tree does (a row scrolled half out of its ScrollView shows only the visible part)...
    Rect clip = clientRect();
    for (const Widget* p = f->parent_; p; p = p->parent_)
        if (p->clipsChildren) clip = clip.intersect(p->toWindow(p->rect_));
    if (!fr.intersects(clip)) return;
    // ...but on a side where the widget itself is not cut, the ring may pass the clip edge by its own extent, so a
    // row flush with its list's edge still gets a complete ring.
    constexpr float kOffset = 2, kWidth = 2, kExtent = kOffset + kWidth + 1;
    const float l = fr.x >= clip.x ? fr.x - kExtent : clip.x;
    const float t = fr.y >= clip.y ? fr.y - kExtent : clip.y;
    const float r = fr.right() <= clip.right() ? fr.right() + kExtent : clip.right();
    const float b = fr.bottom() <= clip.bottom() ? fr.bottom() + kExtent : clip.bottom();
    const Rect allowed = Rect{l, t, r - l, b - t}.intersect(clientRect());
    if (allowed.empty()) return;
    const Color col = gfx::accent().base.mulAlpha(ringAlpha_.value());
    const float mid = kOffset + kWidth * 0.5f;   // the stroke is centered on its path
    c.pushClip(allowed);
    switch (shape) {
    case FocusShape::Circle: {
        const float d = std::min(fr.w, fr.h);
        c.strokeCircle({fr.cx(), fr.cy()}, d * 0.5f + mid, col, kWidth);
        break;
    }
    case FocusShape::Pill: c.strokePill(fr.inset(-mid), col, kWidth); break;
    default: {   // concentric with the widget's corner (gfx::radii().surface) once that is rounder than 2
        const float rr = gfx::radii().surface;
        c.strokeRounded(fr.inset(-mid), rr > 2 ? rr + mid : rr, col, kWidth);
        break;
    }
    }
    c.popClip();
}

bool Window::dispatchKey(const KeyEvent& e) {
    // Tab always belongs to the Window (text fields never swallow it).
    if (e.vk == VK_TAB && !e.ctrl && !e.alt) {
        if (!moveFocus(!e.shift)) {
            // A modal scope without tab stops (Menu) gets the key itself: Tab / Shift+Tab walk its items.
            if (Widget* scope = focusScope(); scope && scope != root_.get()) scope->onKeyDown(e);
        }
        return true;
    }
    const bool activation = (e.vk == VK_RETURN || e.vk == VK_SPACE) && !e.ctrl && !e.alt;
    const bool navigation = e.vk == VK_LEFT || e.vk == VK_RIGHT || e.vk == VK_UP || e.vk == VK_DOWN || e.vk == VK_HOME ||
                            e.vk == VK_END || e.vk == VK_PRIOR || e.vk == VK_NEXT;
    Widget* f = inScope(focus_) && shown(focus_) ? focus_ : nullptr;
    // A control focused by a mouse click takes no keys: Space still reaches the global play/pause etc.
    if (f && f->activatable() && !focusVisible_) f = nullptr;
    bool handled = false;
    const Widget* chainTop = nullptr;
    for (Widget* w = f; w && !handled; w = w->parent_) {
        handled = w->onKeyDown(e);
        if (!handled && w == f && activation && focusVisible_)
            handled = e.repeat ? f->activatable() : f->onActivate();   // holding Enter/Space never re-fires
        if (handled && w == f && navigation) {
            // Arrow keys inside a focused list / control are keyboard interaction: show the ring, follow it.
            if (!focusVisible_) {
                focusVisible_ = true;
                restartRing();
            }
            if (focus_) focus_->scrollIntoView();
        }
        chainTop = w;
    }
    if (handled && activation) {   // like a click: the keyboard-focus tooltip goes away
        tipWidget_ = nullptr;
        tipText_.clear();
    }
    if (!handled) {
        // The open modal overlay (Menu / Dialog), else the topmost overlay, unless it already saw the key above.
        Widget* scope = focusScope();
        Widget* target = scope != root_.get() ? scope : (!overlays_.empty() ? overlays_.back().widget.get() : nullptr);
        if (target && target != chainTop) handled = target->onKeyDown(e);
    }
    if (!handled && onKey) handled = onKey(e);
    if (!handled) handled = scrollByKey(e);
    return handled;
}

// Page keys nobody took (PageUp / PageDown / Home / End / Up / Down): the scroll view the user last clicked in, else
// the one under the pointer (innermost that can scroll), else the biggest one on screen (the page). A focused widget
// inside a ScrollView already offered them to it.
bool Window::scrollByKey(const KeyEvent& e) {
    if (e.ctrl || e.alt || e.shift) return false;
    if (e.vk != VK_PRIOR && e.vk != VK_NEXT && e.vk != VK_HOME && e.vk != VK_END && e.vk != VK_UP && e.vk != VK_DOWN)
        return false;
    for (Widget* start : {inScope(navStart_) ? navStart_ : nullptr, inScope(hover_) ? hover_ : nullptr}) {
        for (Widget* w = start; w; w = w->parent_)
            if (auto* sv = dynamic_cast<ScrollView*>(w); sv && sv->visible() && sv->onKeyDown(e)) return true;
    }
    if (focusScope() != root_.get() || !root_) return false;   // a modal overlay: not the page behind it
    ScrollView* best = nullptr;
    float bestArea = 0;
    std::function<void(Widget*)> walk = [&](Widget* w) {
        if (!w->visible()) return;
        auto* sv = dynamic_cast<ScrollView*>(w);
        if (const float area = sv ? sv->rect().w * sv->rect().h : 0; sv && sv->maxScroll() > 0 && area > bestArea) {
            best = sv;
            bestArea = area;
        }
        for (auto& c : w->children_) walk(c.get());
    };
    walk(root_.get());
    return best && best->onKeyDown(e);
}

void Window::simulateHover(Point windowPos) {
    simulatedHover_ = true;
    updateHover(hitTest(windowPos));
    if (hover_) hover_->onMouseMove(makeEvent(hover_, windowPos, MouseButton::Left, 0));
    invalidate();
}

void Window::holdTimer() {
    stopHoldTimer();
    if (!hold_.pending()) return;
    const double now = frame::realNow();
    if (!hold_.due(now)) {   // WM_TIMER may come a little early: wait for the rest
        startHoldTimer(std::ceil(hold_.remainingMs(now)));
        return;
    }
    Widget* w = holdWidget_;
    holdWidget_ = nullptr;
    if (!w || w != capture_ || !onHold) {
        hold_.cancel();
        return;
    }
    const auto fn = onHold;   // may change the hooks
    if (fn(w, hold_.origin())) {
        hold_.take();
        // The widget's press ends now: it sees a release outside itself (its press look eases back; no click, no drag
        // later). The window keeps the mouse capture, so the hold's own release still arrives.
        if (capture_ == w) releasePressed();
    } else {
        hold_.cancel();
    }
    invalidate();
}

void Window::releasePressed() {
    Widget* w = capture_;
    if (!w) return;
    capture_ = nullptr;
    w->pressed_ = false;
    w->onMouseUp(makeEvent(w, {-1e6f, -1e6f}, MouseButton::Left, 0));
}

void Window::cancelHold() {
    const bool owned = hold_.owned();
    hold_.cancel();
    holdWidget_ = nullptr;
    stopHoldTimer();
    if (owned) {
        releasePressed();
        releaseMouseCapture();
    }
    invalidate();
}

void Window::endHold() {
    if (!hold_.taken()) return;
    hold_.finish();
    if (onHoldEnd) {
        const auto fn = onHoldEnd;
        fn();
    }
    invalidate();
}

} // namespace st::ui
