// uiport_test: the drawing stack and the widget toolkit on Windows and Linux alike (offline, no window shown).
//   text      : layouts of the bundled fonts (sizes, line height, trimming, wrapping to N lines), hit testing
//   textedit  : caret stops over clusters (emoji, combining marks, flags; UTF-16 on Windows, UTF-32 on Linux)
//   canvas    : an Offscreen render: fills, a rounded rect, an icon, text; pixels read back where they must be
//   seekwave  : the wave seek bar flows only with reduce motion off, the system's animations on and "Dalgalı ilerleme
//               çubuğu" on (ui::setFlatSeek); each one alone stops it
//   gallery   : a window's tree (labels in every type style, buttons of each kind, a text field, a list in a scroll
//               view) rendered with renderToPng in the dark and the light theme, then a menu, a toast and a dialog
//               over it (their acrylic captures). The PNGs go to SHADETUBE_UIPORT_SHOTS when set (to compare the two
//               platforms side by side), else to a temp folder that is removed.
#include "core/Utf.h"
#include "gfx/Bitmap.h"
#include "gfx/Canvas.h"
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Micro.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/TextEdit.h"
#include "ui/Window.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <objbase.h>
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using namespace st;
using namespace st::ui;
namespace fs = std::filesystem;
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

fs::path g_dir;
bool g_keep = false;

void testText() {
    std::printf("\n== text\n");
    const auto line = gfx::makeLayout(L"Merhaba dünya — Şarkılar", gfx::type::body, 1000.f);
    CHECK(line);
    const auto m = gfx::textMetrics(line.Get());
    std::printf("  body: %.2f x %.2f\n", m.width, m.height);
    CHECK(m.width > 100 && m.width < 260);
    CHECK(std::abs(m.height - 14 * 1.3f) < 1.5f);   // one line of the style's line height
    CHECK(m.lineCount == 1);

    const auto big = gfx::makeLayout(L"Kesfet", gfx::type::displayM, 1000.f);
    const auto bm = gfx::textMetrics(big.Get());
    std::printf("  displayM: %.2f x %.2f\n", bm.width, bm.height);
    CHECK(std::abs(bm.height - 56) < 3);

    // Trimming and wrapping as DirectWrite does them (its numbers, measured on Windows, are the expectations; a
    // sheet of the cases is drawn too): a trimmed line measures its trimmed run, a word longer than a wrapped line
    // is trimmed (not broken), a clamped paragraph keeps its natural line breaks and puts "..." at the last one.
    struct Case {
        const char* name;
        std::wstring text;
        float width;
        bool wrap, ellipsis;
        int maxLines;
        float w, ws, h;   // DirectWrite's metrics (width, with trailing whitespace, height)
    };
    const std::wstring words = L"Uzun bir başlık ki bu kutuya hiç sığmayacak kadar uzun";
    const std::wstring longWord = L"Çokuzunbirkelimeburayasığmazdiyedüşünüyorum";
    const Case cases[] = {
        {"trimmed", words, 120, false, true, 0, 109.82f, 109.82f, 18.2f},
        {"overflowing", words, 120, false, false, 0, 372.19f, 372.19f, 18.2f},
        {"one word trimmed", longWord, 120, false, true, 0, 111.10f, 111.10f, 18.2f},
        {"trailing spaces", L"Kısa   ", 120, false, true, 0, 28.83f, 38.82f, 18.2f},
        {"fits", L"Kısa metin", 120, false, true, 0, 71.08f, 71.08f, 18.2f},
        {"wrapped", words, 120, true, true, 0, 114.65f, 117.98f, 72.8f},
        {"two lines", words, 120, true, true, 2, 114.65f, 117.98f, 36.4f},
        {"long word wrapped", L"a " + longWord + L" b", 120, true, true, 0, 111.10f, 111.10f, 54.6f},
        {"newline, one line", L"Bir\nİki satır", 300, false, true, 0, 19.08f, 19.08f, 18.2f},
        {"newline, wrapped", L"Bir\nİki satır", 300, true, true, 0, 49.87f, 49.87f, 36.4f},
    };
    gfx::Offscreen sheet(2 * 440, 2 * 60 * static_cast<int>(std::size(cases)), 2.f);
    Canvas* sc = sheet.begin();
    if (sc) sc->clear(Color::rgb(0x16130F));
    float row = 0;
    for (const Case& k : cases) {
        gfx::TextOptions o;
        o.wrap = k.wrap;
        o.ellipsis = k.ellipsis;
        o.maxLines = k.maxLines;
        const auto l = gfx::makeLayout(k.text, gfx::type::body, k.width, o);
        const auto km = gfx::textMetrics(l.Get());
        const bool same = std::abs(km.width - k.w) < 2.5f &&
                          std::abs(km.widthIncludingTrailingWhitespace - k.ws) < 2.5f && std::abs(km.height - k.h) < 0.5f;
        std::printf("  %s %-18s w %6.2f ws %6.2f h %5.2f  (DirectWrite %6.2f %6.2f %5.2f)\n", same ? "ok  " : "FAIL",
                    k.name, km.width, km.widthIncludingTrailingWhitespace, km.height, k.w, k.ws, k.h);
        g_failures += same ? 0 : 1;
        if (sc) {
            sc->text(toWide(k.name), gfx::type::monoMeta, {8, row + 4, 140, 16}, Color::rgb(0x9A9083));
            sc->strokeRounded({150, row + 4, k.width, k.h}, 0, Color::rgb(0x4A4038));
            sc->pushClip({150, row + 4, 290, 56});
            sc->text(l.Get(), 150, row + 4, Color::rgb(0xF2EDE4));
            sc->popClip();
        }
        row += 60;
    }
    if (sc && sheet.end() && g_keep) {
        gfx::Pixels px;
        if (sheet.pixels(px)) gfx::savePng(px, (g_dir / "text-sheet.png").wstring());
    }
    gfx::Text t(words, gfx::type::body);
    CHECK(!t.isTrimmed(120.f));   // DirectWrite measures the trimmed run, so it never says so
    CHECK(!gfx::Text(L"Kısa", gfx::type::body).isTrimmed(120.f));
    gfx::TextOptions overflow;
    overflow.ellipsis = false;
    CHECK(gfx::Text(words, gfx::type::body, overflow).isTrimmed(120.f));

    // Hit testing: the caret after the 3rd character lies inside, the point there maps back.
    float x = 0, y = 0;
    gfx::hitTestPosition(line.Get(), 3, false, &x, &y);
    bool trailing = false, inside = false;
    const auto hm = gfx::hitTestPoint(line.Get(), x + 0.5f, 5, &trailing, &inside);
    std::printf("  caret at 3: x %.2f -> position %u (trailing %d)\n", x, hm.textPosition, trailing ? 1 : 0);
    CHECK(x > 5 && x < 40);
    CHECK(hm.textPosition + (trailing ? hm.length : 0) == 3 || hm.textPosition == 3);
    const auto boxes = gfx::hitTestRange(line.Get(), 0, 7);
    CHECK(!boxes.empty() && boxes[0].width > 20);
}

std::vector<size_t> forward(std::wstring_view s) {
    std::vector<size_t> out;
    for (size_t i = 0; i < s.size();) out.push_back(i = te::nextStop(s, i));
    return out;
}

void testTextEdit() {
    std::printf("\n== textedit\n");
    using V = std::vector<size_t>;
    // One wchar_t per code point on Linux, two for a supplementary one on Windows.
    constexpr size_t u = sizeof(wchar_t) == 2 ? 2 : 1;
    for (bool icu : {true, false}) {
        te::useIcu(icu);
        std::printf("  (%s)\n", icu ? "system segmentation" : "built-in rules");
        CHECK(forward(L"abc") == (V{1, 2, 3}));
        CHECK(forward(L"a\U0001F600b") == (V{1, 1 + u, 2 + u}));
        CHECK(forward(L"éx") == (V{2, 3}));                                    // e + combining acute
        CHECK(forward(L"\U0001F44D\U0001F3FD!") == (V{2 * u, 2 * u + 1}));          // skin tone
        CHECK(forward(L"\U0001F1F9\U0001F1F7\U0001F1E9\U0001F1EA") == (V{2 * u, 4 * u}));   // flags
        CHECK(te::backspaceFrom(L"xé", 2) == 1);
        CHECK(te::backspaceFrom(L"xé", 3) == 2);                                // only the accent
    }
    te::useIcu(true);
}

void testCanvas() {
    std::printf("\n== canvas\n");
    gfx::Offscreen off(200, 100, 2.f);
    Canvas* c = off.begin();
    CHECK(c != nullptr);
    if (!c) return;
    c->clear(Color::rgb(0x101010));
    // 100 x 50 DIPs at 2 pixels each.
    c->fillRect({4, 4, 20, 20}, Color::rgb(0xFF0000));
    c->fillRounded({28, 4, 30, 20}, 8, Color::rgb(0x00FF00));
    c->icon("play", {64, 4, 20, 20}, Color::rgb(0xFFFFFF));
    c->text(L"Aa", gfx::type::title, {4, 26, 60, 24}, Color::rgb(0xFFFFFF));
    CHECK(off.end());
    gfx::Pixels px;
    CHECK(off.pixels(px));
    CHECK(px.width == 200 && px.height == 100);
    auto at = [&](int x, int y) {
        const uint8_t* p = &px.bgra[static_cast<size_t>(y) * px.stride + static_cast<size_t>(x) * 4];
        return Color{p[2] / 255.f, p[1] / 255.f, p[0] / 255.f, p[3] / 255.f};
    };
    const Color red = at(28, 28), green = at(86, 28), corner = at(57, 9), bg = at(190, 90);
    CHECK(red.r > 0.95f && red.g < 0.05f);
    CHECK(green.g > 0.95f && green.r < 0.05f);
    CHECK(corner.g < 0.5f);   // the rounded corner leaves the background
    CHECK(bg.r < 0.1f && bg.a > 0.99f);
    // The icon put white pixels into its box.
    int lit = 0;
    for (int y = 8; y < 48; ++y)
        for (int x = 128; x < 168; ++x) lit += at(x, y).r > 0.8f;
    CHECK(lit > 50);
    if (g_keep) gfx::savePng(px, (g_dir / "canvas.png").wstring());

    // A gradient through several stops (the edge light's beam): black, red at 25 %, black at 50 %, blue at the end.
    gfx::Offscreen grad(200, 20, 2.f);
    Canvas* g = grad.begin();
    CHECK(g != nullptr);
    if (!g) return;
    g->clear(Color::rgb(0x000000));
    const std::pair<float, Color> stops[] = {
        {0.f, Color::rgb(0x000000)}, {0.25f, Color::rgb(0xFF0000)}, {0.5f, Color::rgb(0x000000)}, {1.f, Color::rgb(0x0000FF)}};
    g->fillLinearGradient({0, 0, 100, 10}, {0, 5}, {100, 5}, stops, std::size(stops));
    CHECK(grad.end());
    gfx::Pixels gp;
    CHECK(grad.pixels(gp));
    auto gat = [&](int x) {
        const uint8_t* p = &gp.bgra[static_cast<size_t>(10) * gp.stride + static_cast<size_t>(x) * 4];
        return Color{p[2] / 255.f, p[1] / 255.f, p[0] / 255.f, p[3] / 255.f};
    };
    CHECK(gat(50).r > 0.9f && gat(50).b < 0.1f);    // 25 %: red
    CHECK(gat(100).r < 0.1f && gat(100).b < 0.1f);  // 50 %: black
    CHECK(gat(75).r > 0.4f && gat(75).r < 0.6f);    // between: half red
    CHECK(gat(198).b > 0.9f && gat(198).r < 0.1f);  // the end: blue
}

void testDirtyAreas() {
    std::printf("\n== dirty areas (partial frames)\n");
    std::vector<Rect> a;
    addDirtyArea(a, {});                              // nothing
    CHECK(a.empty());
    addDirtyArea(a, {0, 0, 300, 6});                  // the beam along the top edge
    addDirtyArea(a, {0, 0, 300, 6});                  // asked twice
    CHECK(a.size() == 1);
    addDirtyArea(a, {294, 0, 6, 6});                  // inside it
    CHECK(a.size() == 1 && a[0].w == 300 && a[0].h == 6);
    addDirtyArea(a, {300, 0, 8, 8});                  // the corner next to it: joined, little more than the two
    CHECK(a.size() == 1 && a[0].w == 308 && a[0].h == 8);
    addDirtyArea(a, {302, 8, 6, 400});                // down the right edge: their box would be the window
    CHECK(a.size() == 2);
    addDirtyArea(a, {0, 600, 800, 80});               // the player bar's wave, far below: its own
    CHECK(a.size() == 3);
    float sum = 0;
    for (const Rect& r : a) sum += r.w * r.h;
    CHECK(sum < 308 * 8 + 6 * 400 + 800 * 80 + 1);    // nothing painted twice, nothing between them
    // A chain: an area joining one may then join the next.
    std::vector<Rect> b;
    addDirtyArea(b, {0, 0, 10, 10});
    addDirtyArea(b, {20, 0, 10, 10});
    CHECK(b.size() == 2);
    addDirtyArea(b, {10, 0, 10, 10});                 // fills the gap: one 30 x 10
    CHECK(b.size() == 1 && b[0].x == 0 && b[0].w == 30 && b[0].h == 10);
    // Past kMaxDirtyAreas apart ones become their bounding box.
    std::vector<Rect> many;
    for (int i = 0; i <= static_cast<int>(kMaxDirtyAreas); ++i) addDirtyArea(many, {i * 100.f, i * 100.f, 4, 4});
    CHECK(many.size() == 1 && many[0].x == 0 && many[0].right() == kMaxDirtyAreas * 100.f + 4);
}

// ---- the gallery

class Gallery : public Widget {
public:
    Gallery() {
        auto* col = add<Column>(10.f, 24.f, 20.f, 20.f);
        col_ = col;
        struct Row {
            const wchar_t* name;
            gfx::TextStyle style;
        };
        const Row rows[] = {{L"Keşfet ve dinle", gfx::type::displayS}, {L"Başlık · Title 22", gfx::type::title},
                            {L"Bölüm başlığı 18", gfx::type::sectionTitle},
                            {L"Gövde metni 14 yarı kalın: çalma listesi, şarkı, sanatçı", gfx::type::body},
                            {L"Gövde normal 14: İstanbul'da ılık bir öğle sonrası, ğüşiöç ĞÜŞİÖÇ", gfx::type::bodyRegular},
                            {L"İkincil 13 — 3:45 · 12 şarkı", gfx::type::secondary},
                            {L"MONO ETİKET 10", gfx::type::monoLabel}, {L"mono meta 11 · 1:02:33", gfx::type::monoMeta}};
        for (const auto& r : rows) col->add<Label>(r.name, r.style);
        auto* buttons = col->add<Box>();
        buttons->onPreferredHeight = [](float) { return 40.f; };
        buttons->add<Button>(ButtonKind::Primary, L"Çal", "play");
        buttons->add<Button>(ButtonKind::Secondary, L"Karıştır", "shuffle");
        buttons->add<Button>(ButtonKind::Ghost, L"Vazgeç");
        buttons->add<Button>(ButtonKind::Icon, L"", "heart");
        buttons->add<Button>(ButtonKind::IconOutline, L"", "more");
        auto* chip = buttons->add<Button>(ButtonKind::Chip, L"Rock");
        chip->setActive(true);
        buttons->add<Button>(ButtonKind::Chip, L"Caz");
        buttons->onLayout = [](Box& b) {
            float x = 0;
            for (auto& ch : b.children()) {
                auto* btn = static_cast<Button*>(ch.get());
                const float w = btn->kind() == ButtonKind::Icon || btn->kind() == ButtonKind::IconOutline
                                    ? 36.f
                                    : btn->naturalWidth();
                btn->setRect({x, 2, w, 36});
                x += w + 10;
            }
        };
        field_ = col->add<TextBox>(TextBox::Look::Search, L"Ara: şarkı, sanatçı, albüm");
        auto* fieldBox = field_;
        (void)fieldBox;
        auto* filled = col->add<TextBox>(TextBox::Look::Field, L"");
        filled->setText(L"Yazılmış metin — çğıöşü");
        auto* scroll = col->add<ScrollView>();
        list_ = scroll;
        auto* list = scroll->setContent<Column>(2.f);
        for (int i = 1; i <= 30; ++i) {
            auto* rowLabel = list->add<Label>(std::to_wstring(i) + L".  Şarkı adı " + std::to_wstring(i) + L" — Sanatçı",
                                              gfx::type::bodyRegular, i % 3 ? Tone::Primary : Tone::Secondary);
            (void)rowLabel;
        }
    }
    void layout() override {
        col_->setRect(rect());
        for (auto& ch : col_->children())
            if (ch.get() == list_) ch->setRect(ch->rect());
    }
    float preferredHeight(float) override { return rect().h; }
    void paint(Canvas& c) override { paintChildren(c); }
    Column* col_ = nullptr;
    Widget* list_ = nullptr;
    TextBox* field_ = nullptr;
};

void settle(Window& w, double ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(ms);
    while (std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        w.renderToPng((g_dir / "_settle.png").wstring());
    }
}

bool shoot(Window& w, const std::string& name) {
    const fs::path p = g_dir / (name + ".png");
    const bool ok = w.renderToPng(p.wstring());
    std::printf("  %s %s\n", ok ? "wrote" : "FAILED", p.string().c_str());
    return ok && fs::file_size(p) > 1000;
}

void testGallery() {
    std::printf("\n== gallery\n");
    for (const bool light : {false, true}) {
        gfx::Theme::get().load(light);
        const std::string theme = light ? "light" : "dark";
        WindowOptions o;
        o.title = L"uiport_test";
        o.width = 900;
        o.height = 720;
        o.minWidth = 400;
        o.minHeight = 300;
        Window w(o);
        auto root = std::make_unique<Gallery>();
        auto* g = root.get();
        w.setRoot(std::move(root));
        settle(w, 50);
        CHECK(shoot(w, "gallery-" + theme));
        w.setFocus(g->field_);
        CHECK(shoot(w, "gallery-focus-" + theme));

        std::vector<MenuItem> items;
        items.push_back({L"Sıradaki olarak çal", "queue", L"Ctrl+Shift+Q"});
        items.push_back({L"Sıraya ekle", "plus"});
        MenuItem sub;
        sub.label = L"Çalma listesine ekle";
        sub.icon = "playlist";
        sub.submenu = [] { return std::vector<MenuItem>{{L"Favoriler"}, {L"Yol şarkıları"}}; };
        items.push_back(sub);
        items.push_back(MenuItem::sep());
        MenuItem checked{L"Karıştır", "shuffle"};
        checked.checked = true;
        items.push_back(checked);
        MenuItem disabled{L"İndir", "download"};
        disabled.enabled = false;
        items.push_back(disabled);
        MenuItem del{L"Kitaplıktan kaldır", "trash"};
        del.destructive = true;
        items.push_back(del);
        Menu* menu = Menu::open(&w, {300, 160}, items);
        CHECK(menu != nullptr);
        settle(w, 400);
        CHECK(shoot(w, "menu-" + theme));
        if (menu) w.removeOverlay(menu);
        settle(w, 300);

        Toasts::show(&w, L"Çalma listesine eklendi: Yol şarkıları", ToastKind::Success, L"Geri al", [] {});
        settle(w, 400);
        CHECK(shoot(w, "toast-" + theme));

        Dialog* d = Dialog::open(&w, L"Çalma listesi silinsin mi?",
                                 L"“Yol şarkıları” kalıcı olarak silinecek. Bu işlem geri alınamaz.");
        d->addButton(L"Vazgeç", ButtonKind::Ghost, [] {});
        d->addButton(L"Sil", ButtonKind::Secondary, [] {})->setDestructive(true);
        settle(w, 450);
        CHECK(shoot(w, "dialog-" + theme));
        d->close();
        settle(w, 250);
    }
    gfx::Theme::get().load(false);
}

void testSeekWave() {
    std::printf("seekwave\n");
    Slider s(Slider::Look::Wave);
    s.setFlowing(true);
    motion::setReduced(false);
    motion::setSystemAnimations(true);
    setFlatSeek(false);
    CHECK(s.waveMoving());
    motion::setSystemAnimations(false);   // Windows' animation effects / the desktop's animations off: still
    CHECK(!s.waveMoving());
    CHECK(wavePhase(1234.0) == 0.f);
    motion::setSystemAnimations(true);
    setFlatSeek(true);                    // "Dalgalı ilerleme çubuğu" off: a straight line, no flowing repaints
    CHECK(flatSeek() && !s.waveMoving());
    setFlatSeek(false);
    motion::setReduced(true);
    CHECK(!s.waveMoving());
    motion::setReduced(false);
    CHECK(s.waveMoving());
    s.setFlowing(false);                  // paused
    CHECK(!s.waveMoving());
    motion::refreshSystemAnimations();
}

} // namespace

int main() {
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (const char* shots = std::getenv("SHADETUBE_UIPORT_SHOTS"); shots && *shots) {
        g_dir = fs::path(shots);
        g_keep = true;
    } else {
        g_dir = fs::temp_directory_path() / ("uiport_test_" + std::to_string(getpid()));
    }
    fs::create_directories(g_dir);
    gfx::Device::get().init();
    gfx::Fonts::init();
    gfx::Theme::get().load(false);
    testText();
    testTextEdit();
    testCanvas();
    testDirtyAreas();
    testSeekWave();
    testGallery();
    std::error_code ec;
    fs::remove(g_dir / "_settle.png", ec);
    if (!g_keep) fs::remove_all(g_dir, ec);
    gfx::Device::get().shutdown();
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
