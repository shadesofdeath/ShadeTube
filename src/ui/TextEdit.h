#pragma once
// Editing logic of the text fields (ui/TextBox), standalone (no widgets): where the caret may stop in UTF-16 text and
// the undo history. Tests drive it directly (tests/textedit).
//
// Caret stops are grapheme cluster boundaries (UAX #29: a surrogate pair, a letter with its combining marks, an emoji
// with its modifiers / variation selector / ZWJ sequence, a flag's pair of regional indicators, a Hangul syllable of
// jamo), so the caret never lands between the halves of an emoji and Backspace never leaves a lone surrogate. Windows'
// own ICU (icu.dll, Windows 10 1903+) finds them; without it a built-in subset of the rules does (the same answers for
// the cases above, Indic conjuncts aside).
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace st::ui::textedit {

// The cluster boundary after / before index i (s.size() / 0 at the ends). i inside a cluster: its end / its start.
size_t nextStop(std::wstring_view s, size_t i);
size_t prevStop(std::wstring_view s, size_t i);
// i moved back onto a cluster boundary (a hit test or an old index after an edit).
size_t snapStop(std::wstring_view s, size_t i);
// Where Backspace at i starts erasing: the previous cluster, or only its last code point when that is a combining mark
// after a letter (a decomposed accent, an Indic vowel sign come off one at a time, as in Windows' edit control; an
// emoji's modifier, variation selector or ZWJ never does).
size_t backspaceFrom(std::wstring_view s, size_t i);
// Ctrl+Left / Ctrl+Right / Ctrl+Backspace / double click: over the spaces, then over the word.
size_t wordLeft(std::wstring_view s, size_t i);
size_t wordRight(std::wstring_view s, size_t i);

// Tests: the built-in rules instead of ICU (false), or back to ICU when present (true).
void useIcu(bool on);
bool icuAvailable();

// Undo / redo of one field: snapshots of the text, caret and selection before each change. Consecutive edits of one
// kind continue the open group (typing a word, a run of Backspaces or Deletes) while each starts where the last one
// left the caret and comes within kGroupMs of it; a caret move, a selection, another kind of edit, a paste or a pause
// closes it, and so does a space typed after a word (each word is its own step). At most kMaxSteps are kept.
struct EditState {
    std::wstring text;
    size_t caret = 0, anchor = 0;
    bool operator==(const EditState&) const = default;
};

class History {
public:
    enum class Kind { Typing, Backspace, Delete, Other };
    static constexpr double kGroupMs = 2000;
    static constexpr size_t kMaxSteps = 100;

    // Call before applying an edit: `before` is the state it changes, `caretAfter` where the caret will be after it.
    void record(const EditState& before, Kind kind, size_t caretAfter, double nowMs, bool wordStart = false);
    void close() { open_ = false; }   // the next edit starts a new step
    // Swaps `current` with the state before the last step (undo) / after the last undone one (redo). False: none.
    bool undo(EditState& current);
    bool redo(EditState& current);
    void clear();
    bool canUndo() const { return !undo_.empty(); }
    bool canRedo() const { return !redo_.empty(); }
    size_t steps() const { return undo_.size(); }

private:
    std::vector<EditState> undo_, redo_;
    Kind kind_ = Kind::Other;
    size_t caret_ = 0;   // where the open group left the caret
    double at_ = 0;
    bool open_ = false;
};

} // namespace st::ui::textedit
