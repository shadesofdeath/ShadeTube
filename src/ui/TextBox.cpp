#include "ui/TextBox.h"

#include "gfx/Theme.h"
#include "ui/Window.h"

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace st::ui {

using gfx::colors;
using gfx::accent;
using Kind = textedit::History::Kind;

namespace {

// Windows' caret settings: the blink half-period (Control Panel › Keyboard; INFINITE = no blinking) and how long the
// caret blinks after the last input before it stays on (SPI_GETCARETTIMEOUT, 5 s by default).
double caretBlinkMs() {
    const UINT t = GetCaretBlinkTime();
    return t == INFINITE || t == 0 ? 0.0 : static_cast<double>(t);
}

double caretTimeoutMs() {
    constexpr UINT kGetCaretTimeout = 0x2022;   // SPI_GETCARETTIMEOUT (Windows 10+)
    DWORD ms = 0;
    if (!SystemParametersInfoW(kGetCaretTimeout, 0, &ms, 0) || ms == 0) ms = 5000;
    return static_cast<double>(ms);
}

} // namespace

TextBox::TextBox(Look look, std::wstring placeholder) : look_(look) {
    focusable = true;
    const auto style = look == Look::Search ? gfx::type::bodyL : gfx::type::bodyRegular;
    placeholder_ = gfx::Text(std::move(placeholder), style);
    shown_ = gfx::Text({}, style);
}

void TextBox::setText(std::wstring text, bool notify) {
    text_ = std::move(text);
    caret_ = anchor_ = text_.size();
    pendingHigh_ = 0;
    lastTypedSpace_ = false;
    history_.clear();
    shown_.setText(display());
    if (notify && onChange) onChange(text_);
    invalidate();
}

void TextBox::setMasked(bool on) {
    masked_ = on;
    shown_.setText(display());
    invalidate();
}

void TextBox::selectAll() {
    anchor_ = 0;
    caret_ = text_.size();
    history_.close();
    invalidate();
}

void TextBox::setSelection(size_t anchor, size_t caret) {
    anchor_ = textedit::snapStop(text_, anchor);
    caret_ = textedit::snapStop(text_, caret);
    history_.close();
    blinkStart_ = frame::realNow();
    invalidate();
}

Rect TextBox::textRect() const {
    const Rect r = rect();
    if (look_ == Look::Search) return {r.x + 20 + 18 + 12, r.y, r.w - 20 - 18 - 12 - 44, r.h};
    return {r.x + 14, r.y, r.w - 28, r.h};
}

Rect TextBox::clearRect() const {
    const Rect r = rect();
    return {r.right() - 12 - 24, r.cy() - 12, 24, 24};
}

size_t TextBox::indexAt(float x) {
    auto* l = shown_.layout(100000.f);
    if (!l) return 0;
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    l->HitTestPoint(x - textRect().x + scrollX_, 1, &trailing, &inside, &m);
    return textedit::snapStop(text_, std::min(text_.size(), static_cast<size_t>(m.textPosition + (trailing ? m.length : 0))));
}

bool TextBox::onMouseDown(const MouseEvent& e) {
    if (e.button != MouseButton::Left) return false;
    if (look_ == Look::Search && !text_.empty() && clearRect().contains(e.pos)) {
        apply({}, 0, Kind::Other);   // undoable: Ctrl+Z brings the query back
        return true;
    }
    history_.close();
    caret_ = indexAt(e.pos.x);
    if (!e.shift) anchor_ = caret_;
    if (e.clicks == 2) {
        anchor_ = wordBack(caret_);
        caret_ = wordForward(caret_);
    }
    blinkStart_ = frame::realNow();
    invalidate();
    return true;
}

void TextBox::onMouseMove(const MouseEvent& e) {
    if (!pressed()) return;
    caret_ = indexAt(e.pos.x);
    blinkStart_ = frame::realNow();
    invalidate();
}

void TextBox::onFocusChanged(bool f) {
    focusA_.to(f ? 1.f : 0.f, motion::fast);
    blinkStart_ = frame::realNow();
    pendingHigh_ = 0;
    history_.close();
    if (!f) anchor_ = caret_;
    invalidate();
}

void TextBox::changed() {
    shown_.setText(display());
    blinkStart_ = frame::realNow();
    if (onChange) onChange(text_);
    invalidate();
}

void TextBox::apply(std::wstring text, size_t caret, Kind kind, bool wordStart) {
    if (text != text_) {
        history_.record({text_, caret_, anchor_}, kind, caret, frame::realNow(), wordStart);
        text_ = std::move(text);
    }
    caret_ = anchor_ = std::min(caret, text_.size());
    changed();
}

void TextBox::restore(const textedit::EditState& s) {
    text_ = s.text;
    caret_ = std::min(s.caret, text_.size());
    anchor_ = std::min(s.anchor, text_.size());
    lastTypedSpace_ = false;
    changed();
}

void TextBox::insert(const std::wstring& s, Kind kind) {
    // A single line: a pasted line break (or tab) becomes one space; the trailing line break of a copied line goes.
    std::wstring_view in = s;
    while (!in.empty() && (in.back() == L'\r' || in.back() == L'\n')) in.remove_suffix(1);
    std::wstring clean;
    clean.reserve(in.size());
    for (const wchar_t ch : in) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            if (clean.empty() || clean.back() != L' ') clean.push_back(L' ');
        } else if (ch >= 32 && ch != 127) {
            clean.push_back(ch);
        }
    }
    const size_t a = std::min(anchor_, caret_), b = std::max(anchor_, caret_);
    if (clean.empty() && a == b) return;
    // Typing: a word after a space starts a new undo step.
    const bool space = clean.size() == 1 && std::iswspace(clean[0]);
    const bool wordStart = kind == Kind::Typing && lastTypedSpace_ && !space;
    if (kind == Kind::Typing) lastTypedSpace_ = space;
    std::wstring t = text_;
    t.replace(a, b - a, clean);
    apply(std::move(t), a + clean.size(), kind, wordStart);
}

static std::wstring clipboardText(HWND hwnd) {
    std::wstring out;
    if (!OpenClipboard(hwnd)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            out = p;
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

static void setClipboardText(HWND hwnd, const std::wstring& s) {
    if (!OpenClipboard(hwnd)) return;
    EmptyClipboard();
    const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        memcpy(GlobalLock(h), s.c_str(), bytes);
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
}

bool TextBox::onKeyDown(const KeyEvent& e) {
    if (onKey && onKey(e)) return true;
    const size_t a = std::min(anchor_, caret_), b = std::max(anchor_, caret_);
    // Ctrl alone: AltGr is Ctrl+Alt to Windows, and AltGr + a letter types a character (Polish ą = AltGr+A).
    const bool ctrl = e.ctrl && !e.alt;
    auto move = [&](size_t to) {
        caret_ = to;
        if (!e.shift) anchor_ = caret_;
        history_.close();
        lastTypedSpace_ = false;
        blinkStart_ = frame::realNow();
        invalidate();
    };
    switch (e.vk) {
    case VK_LEFT:
        move(ctrl ? wordBack(caret_) : hasSelection() && !e.shift ? a : textedit::prevStop(text_, caret_));
        return true;
    case VK_RIGHT:
        move(ctrl ? wordForward(caret_) : hasSelection() && !e.shift ? b : textedit::nextStop(text_, caret_));
        return true;
    case VK_HOME: move(0); return true;
    case VK_END: move(text_.size()); return true;
    case VK_DELETE: {
        if (hasSelection()) {
            std::wstring t = text_;
            t.erase(a, b - a);
            apply(std::move(t), a, Kind::Delete);
        } else if (caret_ < text_.size()) {
            const size_t to = ctrl ? wordForward(caret_) : textedit::nextStop(text_, caret_);
            std::wstring t = text_;
            t.erase(caret_, to - caret_);
            apply(std::move(t), caret_, ctrl ? Kind::Other : Kind::Delete);
        } else {
            changed();
        }
        return true;
    }
    case VK_RETURN:
        // Without a submit handler Enter goes on to the ancestors (a Dialog presses its default button).
        if (!onSubmit) return false;
        onSubmit(text_);
        return true;
    case VK_ESCAPE: {
        if (onEscape) {
            onEscape();
            return true;
        }
        // Inside an overlay (Dialog) Escape cancels the overlay rather than just leaving the field.
        const Widget* top = this;
        while (top->parent()) top = top->parent();
        auto* w = window();
        if (!w || top != w->root()) return false;
        w->setFocus(nullptr);
        return true;
    }
    default: break;
    }
    if (ctrl) {
        auto* w = window();
        HWND hwnd = w ? w->hwnd() : nullptr;
        switch (e.vk) {
        case 'A': selectAll(); return true;
        case 'C': if (hasSelection() && !masked_) setClipboardText(hwnd, text_.substr(a, b - a)); return true;
        case 'X':
            if (hasSelection() && !masked_) {
                setClipboardText(hwnd, text_.substr(a, b - a));
                std::wstring t = text_;
                t.erase(a, b - a);
                apply(std::move(t), a, Kind::Other);
            }
            return true;
        case 'V':
            history_.close();   // a paste is a step of its own
            insert(clipboardText(hwnd), Kind::Other);
            return true;
        case 'Z':
        case 'Y': {
            textedit::EditState s{text_, caret_, anchor_};
            const bool redo = e.vk == 'Y' || e.shift;
            if (redo ? history_.redo(s) : history_.undo(s)) restore(s);
            return true;   // nothing to undo: still the field's key (no global shortcut behind it)
        }
        default: break;
        }
    }
    return false;
}

bool TextBox::onChar(wchar_t ch) {
    // A character outside the BMP (an emoji from Win+.) arrives as two WM_CHARs: it is typed once both halves are here.
    if (IS_HIGH_SURROGATE(ch)) {
        pendingHigh_ = ch;
        return true;
    }
    if (IS_LOW_SURROGATE(ch)) {
        if (!pendingHigh_) return true;   // a lone second half: dropped
        const wchar_t pair[2] = {pendingHigh_, ch};
        pendingHigh_ = 0;
        insert(std::wstring(pair, 2), Kind::Typing);
        return true;
    }
    pendingHigh_ = 0;
    if (ch == 8) {   // backspace
        const size_t a = std::min(anchor_, caret_), b = std::max(anchor_, caret_);
        if (hasSelection()) {
            std::wstring t = text_;
            t.erase(a, b - a);
            apply(std::move(t), a, Kind::Backspace);
        } else if (caret_ > 0) {
            const bool ctrl = GetKeyState(VK_CONTROL) < 0;
            const size_t from = ctrl ? wordBack(caret_) : textedit::backspaceFrom(text_, caret_);
            std::wstring t = text_;
            t.erase(from, caret_ - from);
            apply(std::move(t), from, ctrl ? Kind::Other : Kind::Backspace);
        } else {
            changed();
        }
        lastTypedSpace_ = false;
        return true;
    }
    if (ch == 127) {   // ctrl+backspace generates DEL on some layouts
        const size_t from = wordBack(caret_);
        std::wstring t = text_;
        t.erase(from, caret_ - from);
        apply(std::move(t), from, Kind::Other);
        return true;
    }
    if (ch < 32) return false;
    insert(std::wstring(1, ch), Kind::Typing);
    return true;
}

bool TextBox::caretRect(Rect& out) const {
    if (!focused() || caretWin_.h <= 0) return false;
    out = caretWin_;
    return true;
}

void TextBox::paint(Canvas& c) {
    const auto& col = colors();
    const auto& acc = accent();
    const Rect r = rect();
    const float f = focusA_, h = hover_;

    if (look_ == Look::Search) {
        c.fillPill(r, col.bgRaised);
        c.fillPill(r, acc.tint06.mulAlpha(f));
        c.strokePill(r, Color::lerp(Color::lerp(col.hairSubtle, col.hairStrong, h), acc.base, f));
        c.icon("search", {r.x + 20, r.cy() - 9, 18, 18}, Color::lerp(col.fgTertiary, col.fgSecondary, f));
        if (!text_.empty()) {
            const Rect cr = clearRect();
            c.icon("close", cr.center(14, 14), col.fgSecondary);
        }
    } else {
        c.fillRounded(r, gfx::radii().field, col.bgRaised.mulAlpha(0.6f));
        const Color border = error_ ? col.error : Color::lerp(Color::lerp(col.hairDefault, col.hairStrong, h), acc.base, f);
        c.strokeRounded(r, gfx::radii().field, border);
    }

    const Rect tr = textRect();
    c.pushClip(tr);
    auto* l = shown_.layout(100000.f);
    float caretX = 0;
    if (l && !text_.empty()) {
        DWRITE_HIT_TEST_METRICS m{};
        float px, py;
        l->HitTestTextPosition(static_cast<UINT32>(caret_), FALSE, &px, &py, &m);
        caretX = px;
        // Keep the caret visible.
        if (caretX - scrollX_ > tr.w - 2) scrollX_ = caretX - tr.w + 2;
        if (caretX - scrollX_ < 0) scrollX_ = caretX;
    } else {
        scrollX_ = 0;
    }
    DWRITE_TEXT_METRICS tm{};
    if (l) l->GetMetrics(&tm);
    const float lineH = shown_.style().size * shown_.style().lineHeight;
    const float ty = r.cy() - lineH * 0.5f;
    if (hasSelection() && l) {
        const UINT32 a = static_cast<UINT32>(std::min(anchor_, caret_)), b = static_cast<UINT32>(std::max(anchor_, caret_));
        UINT32 count = 0;
        l->HitTestTextRange(a, b - a, 0, 0, nullptr, 0, &count);
        std::vector<DWRITE_HIT_TEST_METRICS> ms(count);
        l->HitTestTextRange(a, b - a, 0, 0, ms.data(), count, &count);
        for (auto& m : ms) c.fillRect({tr.x + m.left - scrollX_, ty, m.width, lineH}, acc.tint25);
    }
    if (text_.empty()) {
        c.text(placeholder_, {tr.x, r.y, tr.w, r.h}, col.fgTertiary, gfx::VAlign::Center);
    } else if (l) {
        c.text(l, tr.x - scrollX_, ty, col.fgPrimary);
    }
    const Rect caret{tr.x + caretX - scrollX_, ty + 1, 1.5f, lineH - 2};
    caretWin_ = focused() ? toWindow(caret) : Rect{};
    if (focused()) {
        // The caret blinks for Windows' caret timeout after the last input, then stays on; while the window is inactive
        // it is hidden (as Windows' own fields do) and nothing is scheduled: an idle focused field costs no frames.
        auto* w = window();
        const bool active = w && w->isActive();
        const double now = frame::realNow();
        if (active && !wasActive_) blinkStart_ = now;
        wasActive_ = active;
        if (active) {
            const double since = now - blinkStart_, blink = caretBlinkMs(), timeout = caretTimeoutMs();
            bool on = true;
            if (blink > 0 && since < timeout) {
                const double t = std::fmod(since, blink * 2);
                on = t < blink;
                w->invalidateAfter(std::min(on ? blink - t : blink * 2 - t, timeout - since));
            }
            if (on) c.fillRect(caret, acc.base);
        }
    }
    c.popClip();
}

} // namespace st::ui
