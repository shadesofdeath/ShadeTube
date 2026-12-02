// Developer test for the text fields (ui/TextEdit, ui/TextBox), offline. The editing logic directly, then a TextBox
// in a hidden window driven through the window procedure (WM_KEYDOWN / WM_CHAR, the modifier keys set in this thread's
// keyboard state).
//   clusters    caret stops are grapheme clusters: a surrogate pair, a letter with combining marks, an emoji with a
//               skin tone / variation selector, a ZWJ family, flags (regional indicator pairs), a keycap, CR LF, Hangul
//               jamo; with Windows' ICU and with the built-in rules (the same answers)
//   backspace   Backspace takes a whole emoji, but a decomposed accent comes off on its own
//   words       Ctrl+Left / Ctrl+Right stops
//   history     typing groups into one step per word, a pause / a caret move / another kind of edit starts a new one;
//               undo / redo restore the text, the caret and the selection; at most kMaxSteps
//   textbox     typing, Backspace on an emoji, arrows over it, a typed surrogate pair (two WM_CHARs), a lone second
//               half dropped, Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z, AltGr (Ctrl+Alt) + A types instead of selecting all,
//               Ctrl+A still selects, setText starts a new history, the caret rect for the input method
//   textedit_test
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/TextBox.h"
#include "ui/TextEdit.h"
#include "ui/Window.h"

#include <windows.h>

#include <cstdio>
#include <string>

using namespace st;
using namespace st::ui;
namespace te = st::ui::textedit;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

// Every stop from the start, then from the end, as one list each.
std::vector<size_t> forward(std::wstring_view s) {
    std::vector<size_t> out;
    for (size_t i = 0; i < s.size();) out.push_back(i = te::nextStop(s, i));
    return out;
}
std::vector<size_t> backward(std::wstring_view s) {
    std::vector<size_t> out;
    for (size_t i = s.size(); i > 0;) out.push_back(i = te::prevStop(s, i));
    return out;
}
using V = std::vector<size_t>;

void testClusters(bool icu) {
    std::printf("\n== clusters (%s)\n", icu ? "ICU" : "built-in rules");
    te::useIcu(icu);
    CHECK(forward(L"abc") == (V{1, 2, 3}));
    CHECK(forward(L"a\U0001F600b") == (V{1, 3, 4}));                      // a 😀 b
    CHECK(backward(L"a\U0001F600b") == (V{3, 1, 0}));
    CHECK(te::snapStop(L"a\U0001F600b", 2) == 1);                         // between the halves: back to its start
    CHECK(te::prevStop(L"a\U0001F600b", 2) == 1 && te::nextStop(L"a\U0001F600b", 2) == 3);
    CHECK(forward(L"éx") == (V{2, 3}));                             // e + combining acute
    CHECK(forward(L"\U0001F44D\U0001F3FD!") == (V{4, 5}));                // 👍🏽 (skin tone)
    CHECK(forward(L"❤️a") == (V{2, 3}));                        // ❤️ (variation selector)
    CHECK(forward(L"\U0001F468‍\U0001F469‍\U0001F467") == (V{8}));   // 👨‍👩‍👧 (ZWJ)
    CHECK(forward(L"\U0001F1F9\U0001F1F7\U0001F1E9\U0001F1EA") == (V{4, 8}));  // 🇹🇷🇩🇪
    CHECK(backward(L"\U0001F1F9\U0001F1F7\U0001F1E9\U0001F1EA") == (V{4, 0}));
    CHECK(forward(L"1️⃣x") == (V{3, 4}));                       // 1️⃣ (keycap)
    CHECK(forward(L"a\r\nb") == (V{1, 3, 4}));                            // CR LF
    CHECK(forward(L"각ᄀ") == (V{3, 4}));             // 각 from jamo, then ᄀ
    const wchar_t lone[] = {0xD83D, 0};
    CHECK(forward(lone) == (V{1}));                                       // a lone high surrogate is a stop of its own
    CHECK(te::nextStop(L"ab", 2) == 2 && te::prevStop(L"ab", 0) == 0);
}

void testBackspace(bool icu) {
    std::printf("\n== backspace (%s)\n", icu ? "ICU" : "built-in rules");
    te::useIcu(icu);
    CHECK(te::backspaceFrom(L"a\U0001F600", 3) == 1);                     // the whole emoji
    CHECK(te::backspaceFrom(L"\U0001F44D\U0001F3FD", 4) == 0);            // with its skin tone
    CHECK(te::backspaceFrom(L"❤️", 2) == 0);                    // with its variation selector
    CHECK(te::backspaceFrom(L"\U0001F468‍\U0001F469", 5) == 0);      // the whole ZWJ sequence
    CHECK(te::backspaceFrom(L"xé", 3) == 2);                        // only the accent: e stays
    CHECK(te::backspaceFrom(L"ab", 2) == 1);
}

void testWords() {
    std::printf("\n== words\n");
    const std::wstring s = L"hello  big world";
    CHECK(te::wordRight(s, 0) == 7);
    CHECK(te::wordRight(s, 7) == 11);
    CHECK(te::wordRight(s, 11) == s.size());
    CHECK(te::wordLeft(s, s.size()) == 11);
    CHECK(te::wordLeft(s, 11) == 7);
    CHECK(te::wordLeft(s, 7) == 0);
}

void testHistory() {
    std::printf("\n== history\n");
    using K = te::History::Kind;
    te::History h;
    te::EditState s;
    auto type = [&](const std::wstring& t, double at, bool wordStart = false) {
        h.record(s, K::Typing, s.caret + t.size(), at, wordStart);
        s.text.insert(s.caret, t);
        s.caret = s.anchor = s.caret + t.size();
    };
    type(L"h", 0);
    type(L"i", 100);
    type(L" ", 200);
    type(L"y", 300, true);   // a word after a space: its own step
    type(L"o", 400);
    CHECK(h.steps() == 2);
    CHECK(h.undo(s) && s.text == L"hi " && s.caret == 3);
    CHECK(h.undo(s) && s.text.empty() && s.caret == 0);
    CHECK(!h.undo(s));
    CHECK(h.redo(s) && s.text == L"hi ");
    CHECK(h.redo(s) && s.text == L"hi yo" && s.caret == 5);
    CHECK(!h.redo(s));

    // A pause longer than kGroupMs starts a new step; so does a caret move (close) and another kind of edit.
    h.clear();
    s = {};
    type(L"a", 0);
    type(L"b", 100 + te::History::kGroupMs);
    CHECK(h.steps() == 2);
    h.close();
    type(L"c", 5000);
    CHECK(h.steps() == 3);
    h.record(s, K::Backspace, s.caret - 1, 5100);
    s.text.pop_back();
    s.caret = s.anchor = s.text.size();
    h.record(s, K::Backspace, s.caret - 1, 5200);
    s.text.pop_back();
    s.caret = s.anchor = s.text.size();
    CHECK(h.steps() == 4);   // the two Backspaces are one step
    CHECK(h.undo(s) && s.text == L"abc");

    // A new edit after an undo drops the redo steps; the selection comes back with the text.
    h.clear();
    s = {L"hello", 4, 1};   // "ell" selected, the caret at its end
    h.record(s, K::Typing, 2, 0);
    s = {L"hXo", 2, 2};
    CHECK(h.undo(s) && s.text == L"hello" && s.anchor == 1 && s.caret == 4);
    h.record(s, K::Other, 0, 10);
    s = {L"", 0, 0};
    CHECK(!h.canRedo());

    h.clear();
    s = {};
    for (size_t i = 0; i < te::History::kMaxSteps + 20; ++i) {
        h.record(s, K::Other, s.caret + 1, static_cast<double>(i));
        s.text += L'x';
        s.caret = s.anchor = s.text.size();
    }
    CHECK(h.steps() == te::History::kMaxSteps);
}

// ---- a TextBox in a hidden window ------------------------------------------------------------------------------

void setKeys(std::initializer_list<int> down) {
    BYTE state[256]{};
    for (int vk : down) state[vk] = 0x80;
    SetKeyboardState(state);
}

void keyDown(Window& w, UINT vk) {
    w.handleMessageThunk(w.hwnd(), WM_KEYDOWN, vk, 1);
    w.handleMessageThunk(w.hwnd(), WM_KEYUP, vk, 0xC0000001);
}

void chars(Window& w, std::wstring_view s) {
    for (wchar_t c : s) w.handleMessageThunk(w.hwnd(), WM_CHAR, c, 1);
}

class Host : public Widget {
public:
    TextBox* box = nullptr;
    Host() { box = add<TextBox>(TextBox::Look::Field, L""); }
    void layout() override { box->setRect({20, 20, rect().w - 40, 44}); }
};

void testTextBox() {
    std::printf("\n== textbox\n");
    te::useIcu(true);
    WindowOptions o;
    o.title = L"textedit_test";
    o.width = 600;
    o.height = 200;
    o.minWidth = 300;
    o.minHeight = 150;
    Window w(o);
    auto host = std::make_unique<Host>();
    TextBox* box = host->box;
    w.setRoot(std::move(host));
    w.invalidate();
    w.render();
    w.setFocus(box);
    setKeys({});

    chars(w, L"ab");
    chars(w, L"\U0001F600");   // two WM_CHARs, as Win+. sends it
    CHECK(box->text() == L"ab\U0001F600" && box->caret() == 4);
    keyDown(w, VK_LEFT);
    CHECK(box->caret() == 2);   // over the whole emoji
    keyDown(w, VK_RIGHT);
    CHECK(box->caret() == 4);
    chars(w, L"\b");
    CHECK(box->text() == L"ab" && box->caret() == 2);   // the whole emoji, no lone surrogate left
    chars(w, std::wstring_view(L"\U0001F600").substr(1));   // a lone second half: dropped
    CHECK(box->text() == L"ab");

    // Undo / redo.
    box->setText(L"");
    CHECK(!box->history().canUndo());
    chars(w, L"hello world");
    setKeys({VK_CONTROL, VK_LCONTROL});
    keyDown(w, 'Z');
    CHECK(box->text() == L"hello ");
    keyDown(w, 'Z');
    CHECK(box->text().empty());
    keyDown(w, 'Y');
    CHECK(box->text() == L"hello ");
    setKeys({VK_CONTROL, VK_LCONTROL, VK_SHIFT, VK_LSHIFT});
    keyDown(w, 'Z');
    CHECK(box->text() == L"hello world" && box->caret() == 11);
    setKeys({});
    chars(w, L"\b\b");
    CHECK(box->text() == L"hello wor");
    setKeys({VK_CONTROL, VK_LCONTROL});
    keyDown(w, 'Z');
    CHECK(box->text() == L"hello world");   // the run of Backspaces is one step

    // AltGr (Ctrl+Alt) + A on a Polish keyboard types ą; before the fix it selected everything, and the ą then
    // replaced the whole text.
    setKeys({VK_CONTROL, VK_LCONTROL, VK_MENU, VK_RMENU});
    keyDown(w, 'A');
    CHECK(box->caret() == 11 && box->selectionAnchor() == 11);
    chars(w, L"ą");
    CHECK(box->text() == L"hello worldą");
    setKeys({VK_CONTROL, VK_LCONTROL});
    keyDown(w, 'A');   // Ctrl alone still selects all
    CHECK(box->selectionAnchor() == 0 && box->caret() == 12);
    setKeys({});

    // A password field (Ayarlar › Proxy): the whole text is one word for Ctrl+arrows and Ctrl+Backspace, nothing is cut
    // out of it (Ctrl+X leaves the text; Ctrl+C is not tried here, it would touch the clipboard of the PC's user), undo
    // works inside the field, and setText() starts the history over (an applied password can't be brought back).
    box->setMasked(true);
    box->setText(L"pass word.x");
    CHECK(!box->history().canUndo());
    setKeys({VK_CONTROL, VK_LCONTROL});
    keyDown(w, VK_END);
    keyDown(w, VK_LEFT);
    CHECK(box->caret() == 0);
    keyDown(w, VK_RIGHT);
    CHECK(box->caret() == 11);
    keyDown(w, 'A');
    keyDown(w, 'X');
    CHECK(box->text() == L"pass word.x");
    keyDown(w, VK_END);
    chars(w, L"\b");   // Ctrl+Backspace
    CHECK(box->text().empty());
    keyDown(w, 'Z');
    CHECK(box->text() == L"pass word.x");
    box->setText(L"");
    keyDown(w, 'Z');
    CHECK(box->text().empty());
    setKeys({});
    box->setMasked(false);
    box->setText(L"hello worldą");

    // The input method's windows go to the caret: inside the field, after a frame.
    w.invalidate();
    w.render();
    Rect caret;
    CHECK(box->caretRect(caret));
    const Rect field = box->rect();
    CHECK(caret.h > 0 && caret.y >= field.y && caret.bottom() <= field.bottom() + 0.5f);
    w.setFocus(nullptr);
    CHECK(!box->caretRect(caret));
}

} // namespace

int wmain() {
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::printf("ICU %s\n", te::icuAvailable() ? "available" : "not available (built-in rules only)");
    if (te::icuAvailable()) {
        testClusters(true);
        testBackspace(true);
    }
    testClusters(false);
    testBackspace(false);
    testWords();
    testHistory();

    gfx::Device::get().init();
    gfx::Fonts::init();
    gfx::Theme::get().load(false);
    testTextBox();
    gfx::Device::get().shutdown();
    CoUninitialize();
    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAILED" : "PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
