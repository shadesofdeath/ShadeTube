#pragma once
// Single-line text input (search pill / text field): caret, selection, clipboard, word navigation, undo / redo.
//
// Editing (logic in ui/TextEdit): the caret, Backspace, Delete and Shift+arrow selections step over grapheme clusters
// (an emoji, a letter with its accents) and a typed surrogate pair arrives as one character; Ctrl+Z undoes, Ctrl+Y /
// Ctrl+Shift+Z redoes (typing a word, a run of Backspaces or Deletes, a paste, a cut, the clear button are each one
// step). Ctrl+ shortcuts are only Ctrl without Alt: AltGr (Ctrl+Alt) types characters (Polish ą ć ź, @ and # on Czech
// and Hungarian layouts). An input method's composition window sits at the caret (caretRect). The caret blinks for
// Windows' caret timeout (5 s by default) after the last edit or move, then stays on; it is hidden while the window is
// inactive, so a forgotten focused field costs no frames.
#include "gfx/Text.h"
#include "ui/Anim.h"
#include "ui/TextEdit.h"
#include "ui/Widget.h"

#include <functional>
#include <memory>
#include <string>

namespace st::ui {

class TextBox : public Widget {
public:
    enum class Look { Search, Field };
    explicit TextBox(Look look = Look::Search, std::wstring placeholder = {});

    std::function<void(const std::wstring&)> onChange;
    std::function<void(const std::wstring&)> onSubmit;
    std::function<void()> onEscape;
    std::function<bool(const KeyEvent&)> onKey;   // e.g. arrow keys for suggestion lists
    // Focus moved to another widget or went away (not when the box itself is destroyed: its page is going).
    std::function<void()> onBlur;

    // Replaces the text from code (a new baseline: the undo history starts over).
    void setText(std::wstring text, bool notify = false);
    const std::wstring& text() const { return text_; }
    void setPlaceholder(std::wstring p) { placeholder_.setText(std::move(p)); }
    void selectAll();
    void setError(bool e) { error_ = e; invalidate(); }
    // A password field: dots instead of the text, nothing copied or cut out of it (Ctrl+C / Ctrl+X do nothing), one
    // "word" for Ctrl+arrows. Undo / redo work inside the field as usual; setText() starts the history over.
    void setMasked(bool on);
    // Tests: caret / selection (UTF-16 indices) and the undo history.
    size_t caret() const { return caret_; }
    size_t selectionAnchor() const { return anchor_; }
    void setSelection(size_t anchor, size_t caret);
    const textedit::History& history() const { return history_; }

    float preferredHeight(float) override { return look_ == Look::Search ? 48.f : 44.f; }
    void paint(Canvas& c) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseMove(const MouseEvent& e) override;
    bool onKeyDown(const KeyEvent& e) override;
    bool onChar(wchar_t ch) override;
    void onFocusChanged(bool focused) override;
    void onMouseEnter() override { hover_.to(1, motion::fast); }
    void onMouseLeave() override { hover_.to(0, motion::fast); }
    LPCWSTR cursor() const override { return IDC_IBEAM; }
    // Owns its keys whenever focused (not activatable); its accent border is the focus indicator, so the Window
    // draws no ring. Tab / Shift+Tab always leave it (handled by the Window).
    FocusShape focusShape() const override { return FocusShape::None; }
    bool caretRect(Rect& windowRect) const override;

private:
    Rect textRect() const;
    Rect clearRect() const;
    size_t indexAt(float x);
    // Replaces the selection with `s` (typed, pasted). Line breaks and tabs become spaces, other control characters go.
    void insert(const std::wstring& s, textedit::History::Kind kind);
    // The text becomes `text` with the caret at `caret`, as one step of the undo history (nothing when unchanged).
    void apply(std::wstring text, size_t caret, textedit::History::Kind kind, bool wordStart = false);
    void restore(const textedit::EditState& s);   // undo / redo
    void changed();
    bool hasSelection() const { return anchor_ != caret_; }
    // Masked: a dot per UTF-16 unit (the layout's indices stay the text's), and the whole text is one word (Ctrl+arrows,
    // Ctrl+Backspace / Delete, a double click): a password shows no word boundaries.
    std::wstring display() const { return masked_ ? std::wstring(text_.size(), L'\u2022') : text_; }
    size_t wordBack(size_t i) const { return masked_ ? 0 : textedit::wordLeft(text_, i); }
    size_t wordForward(size_t i) const { return masked_ ? text_.size() : textedit::wordRight(text_, i); }

    Look look_;
    std::wstring text_;
    gfx::Text placeholder_;
    gfx::Text shown_;
    size_t caret_ = 0, anchor_ = 0;
    float scrollX_ = 0;
    double blinkStart_ = 0;
    bool error_ = false;
    bool masked_ = false;
    bool wasActive_ = true;      // the window was active at the last paint (activation restarts the blink)
    bool lastTypedSpace_ = false;
    wchar_t pendingHigh_ = 0;    // a typed surrogate pair's first half, until the second arrives
#ifndef _WIN32
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);   // a paste's callback checks the field still exists
#endif
    textedit::History history_;
    Rect caretWin_{};            // the caret at the last paint, window DIPs (caretRect)
    Anim hover_, focusA_;
};

} // namespace st::ui
