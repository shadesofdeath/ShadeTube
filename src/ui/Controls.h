#pragma once
// Basic controls, painted exactly per ShadeTube-Design/components/spec.md.
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/Anim.h"
#include "ui/Micro.h"
#include "ui/Widget.h"

#include <functional>
#include <string>
#include <vector>

namespace st::ui {

using gfx::TextStyle;

// ---------------------------------------------------------------------------------------------------
// Label: a piece of text with a color role. Single line (ellipsis) or wrapping.
enum class Tone { Primary, Secondary, Tertiary, Accent, OnAccent, Error, Inverse };
Color toneColor(Tone t);

class Label : public Widget {
public:
    Label(std::wstring text = {}, TextStyle style = gfx::type::body, Tone tone = Tone::Primary);
    void setText(std::wstring text);
    void setText(std::string_view utf8);
    void setStyle(const TextStyle& s);
    void setTone(Tone t) { tone_ = t; invalidate(); }
    void setColor(Color c) { custom_ = c; hasCustom_ = true; invalidate(); }
    void setWrap(bool wrap, int maxLines = 0);
    void setAlign(gfx::TextAlign a);
    void setVAlign(gfx::VAlign v) { valign_ = v; }
    const std::wstring& text() const { return text_.text(); }
    float preferredHeight(float width) override;
    float naturalWidth();
    void paint(Canvas& c) override;
    std::wstring tooltip() const override;
    gfx::Text& textObj() { return text_; }

private:
    gfx::Text text_;
    Tone tone_;
    Color custom_{};
    bool hasCustom_ = false;
    gfx::VAlign valign_ = gfx::VAlign::Center;
    gfx::TextOptions opts_{};
};

// ---------------------------------------------------------------------------------------------------
enum class ButtonKind {
    Primary,      // accent pill
    Secondary,    // hairline pill
    Ghost,        // text-only pill
    Icon,         // circular icon button (size = rect)
    IconOutline,  // circular icon button with hairline ring (detail header actions)
    Caption,      // window caption (min/max/close)
    CaptionClose,
    Nav,          // sidebar navigation item
    SidebarItem,  // sidebar playlist row (label + mono count)
    Chip,
    Link,         // "Tümünü gör →"
    Tab,
};

class Button : public Widget {
public:
    explicit Button(ButtonKind kind, std::wstring label = {}, std::string icon = {});

    std::function<void()> onClick;
    std::function<void(const MouseEvent&)> onContext;   // right click

    void setLabel(std::wstring label);
    void setIcon(std::string icon);
    const std::string& icon() const { return icon_; }
    void setActive(bool active);         // toggled state (shuffle on, nav selected, chip selected)
    bool active() const { return active_; }
    void setTrailing(std::wstring trailing);   // SidebarItem count / Chip close etc.
    void setIconSize(float s) { iconSize_ = s; }
    ButtonKind kind() const { return kind_; }
    // A heart (Icon / IconOutline kinds): the icon is `outline`, or `filled` in the accent while active() (= liked);
    // pulse() then plays the like / unlike feedback for the current state (ui::HeartPop). Call it for a change the
    // user made (a click, the like shortcut), not when the button just shows another song.
    void setHeart(std::string outline, std::string filled);
    void pulse();
    // Secondary / Ghost: a destructive action ("Sil", "Çıkış yap" in a confirmation): label, icon and (Secondary)
    // outline in status.error, like a destructive menu item.
    void setDestructive(bool on);
    bool destructive() const { return destructive_; }
    // Secondary: a dropdown (a picker that opens a menu): the label on the left and a chevron at the right end, like
    // the title bar's account chip. The icon given to the constructor is not drawn then.
    void setDropdown(bool on);

    // Width the button wants (pills size to their label).
    float naturalWidth();

    void paint(Canvas& c) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseUp(const MouseEvent& e) override;
    void onMouseEnter() override;
    void onMouseLeave() override;
    LPCWSTR cursor() const override;

    // Keyboard: every kind except the window caption buttons is a Tab stop. Enter / Space = click; Shift+F10 /
    // the menu key = onContext; Left / Right move between the Tab buttons of one row (selecting them).
    bool activatable() const override { return true; }
    bool onActivate() override;
    bool onKeyDown(const KeyEvent& e) override;
    FocusShape focusShape() const override;

protected:
    ButtonKind kind_;
    gfx::Text label_;
    gfx::Text trailing_;
    std::string icon_;
    float iconSize_ = 0;   // 0 = default for the kind
    bool active_ = false;
    bool destructive_ = false, dropdown_ = false;
    Anim hover_, press_, activeA_;
    std::string heartOutline_, heartFilled_;   // setHeart()
    HeartPop pop_;
};

// ---------------------------------------------------------------------------------------------------
// Keyboard stand-in for something a parent paints itself (a text link inside a painted view): an invisible Tab stop
// at the parent's rect for it. Enter / Space run onActivate; the Window draws the focus ring around it. It takes no
// pointer input (the parent keeps handling clicks and hover) and hides itself while its rect is empty.
class FocusProxy : public Widget {
public:
    explicit FocusProxy(std::wstring tip = {}) {
        focusable = true;
        hitTestVisible = false;
        setTooltip(std::move(tip));
    }
    std::function<void()> onActivateFn;
    // Parent-local rect of the painted target (empty = not shown now: no Tab stop).
    void place(const Rect& r) {
        if (r.w <= 0 || r.h <= 0) {
            if (visible()) setVisible(false);
            return;
        }
        if (!visible()) setVisible(true);
        setRect(r);
    }
    bool activatable() const override { return true; }
    bool onActivate() override {
        if (!onActivateFn) return false;
        const auto fn = onActivateFn;   // may open a dialog / navigate
        fn();
        return true;
    }
    Widget* hitTest(gfx::Point) override { return nullptr; }
    void paint(Canvas&) override {}
};

// ---------------------------------------------------------------------------------------------------
// Circular play/pause button with the play <-> pause morph and spring press (motion-spec).
// Accent: accent.base fill around the same outline glyph in accent.onAccent (page headers).
// Outline: the thin outline style of the player bar and the mini player: a 1.25 DIP fg.primary ring around an outline
// glyph whose triangle splits into the two pause bars continuously; hover turns ring and glyph accent over an
// accent.tint12 fill; loading = an accent arc running around a faint ring.
class PlayButton : public Widget {
public:
    enum class Look { Accent, Outline };
    explicit PlayButton(Look look = Look::Accent);
    std::function<void()> onClick;
    void setPlaying(bool playing);
    bool playing() const { return playing_; }
    void setLoading(bool loading);
    void setLook(Look l) { look_ = l; }

    void paint(Canvas& c) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseUp(const MouseEvent& e) override;
    void onMouseEnter() override { hover_.to(1, motion::microMs(motion::fast)); }
    void onMouseLeave() override { hover_.to(0, motion::microMs(motion::fast)); }
    LPCWSTR cursor() const override { return IDC_HAND; }
    bool activatable() const override { return true; }
    bool onActivate() override;
    FocusShape focusShape() const override { return FocusShape::Circle; }

private:
    void paintOutlineGlyph(Canvas& c, Point center, float size, Color color, float stroke);
    Look look_;
    bool playing_ = false;
    bool loading_ = false;
    Anim morph_, hover_, press_;
};

// ---------------------------------------------------------------------------------------------------
// On / off switch: the knob slides (motion::normal); hover brightens the track's outline (off) or fill (on) and the
// knob, a press stretches the knob 4 DIP towards where it will go.
class Toggle : public Widget {
public:
    Toggle() { focusable = true; }
    std::function<void(bool)> onChange;
    void setOn(bool on, bool animate = true);
    bool on() const { return on_; }
    void paint(Canvas& c) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseUp(const MouseEvent& e) override;
    void onMouseEnter() override { hover_.to(1, motion::microMs(motion::fast)); }
    void onMouseLeave() override { hover_.to(0, motion::microMs(motion::fast)); }
    LPCWSTR cursor() const override { return IDC_HAND; }
    // Enter / Space flip it (same as a click).
    bool activatable() const override { return true; }
    bool onActivate() override;
    Rect focusRect() const override { return rect().center(40, 22); }   // the track
    FocusShape focusShape() const override { return FocusShape::Pill; }

private:
    bool on_ = false;
    Anim knob_, hover_, press_;
};

// ---------------------------------------------------------------------------------------------------
// The wave progress line (the player bar's seek bar, the mini player's progress line). The played part, from `x` to
// x + w * value, is a sine wave of `amp` DIP (0 = a straight line) that starts and ends on the line; `phase` (radians,
// wavePhase()) makes it flow to the right. The rest is a straight line, its buffered part in `bufferedColor`. `gap`
// leaves room around the playhead (the handle is the caller's).
struct WaveLine {
    float value = 0, buffered = 0;
    float amp = 0, wavelength = 26, phase = 0;
    float stroke = 2, restStroke = 2, gap = 0;
    Color played{}, rest{}, bufferedColor{};
    bool full = false;   // a live stream: the whole line is "now" (a wave end to end, no playhead)
};
void drawWaveLine(Canvas& c, float x, float y, float w, const WaveLine& s);
// The flow at frame time `ms`: one wavelength every 1.9 s. Constant under reduce motion (a still wave).
float wavePhase(double ms);
// "Dalgalı ilerleme çubuğu" off (Settings::seekWave): the wave seek bars are drawn as a straight line (amplitude 0)
// and stop their flowing repaints; the look (accent played part, track, buffered range, chapters, playhead) stays.
// Set at startup and by Ayarlar. Separate from the wave going still, which reduce motion and the system's animation
// switch do (motion::systemAnimations, ui/Micro.h).
bool flatSeek();
void setFlatSeek(bool flat);
// Wave amplitude in DIP for the played part (scaled by the flowing animation, 0..1).
inline constexpr float kWaveAmp = 3.f;
// Repaint interval of a flowing wave: the wake-up plus the wait for vsync lands on every second 60 Hz frame (~30 fps).
inline constexpr double kWaveFrameMs = 25;

// ---------------------------------------------------------------------------------------------------
// Horizontal slider: seek bar (buffered range, hover-grow, handle on hover), volume slider, or the wave seek bar.
// Wave: the played part is a WaveLine that flows while setFlowing(true) (playing) and flattens into a straight line
// otherwise (paused, stopped, buffering; 420 ms); a short vertical playhead pill grows on hover / drag / keyboard
// focus. The owner keeps it moving: while waveMoving() it asks its window for a repaint every kWaveFrameMs (only while
// that bar is on screen), so a paused or covered bar draws nothing.
class Slider : public Widget {
public:
    enum class Look { Seek, Volume, Plain, Wave };
    explicit Slider(Look look = Look::Seek);

    std::function<void(float)> onScrub;    // while dragging
    std::function<void(float)> onCommit;   // on release (seek)

    void setValue(float v);                // ignored while dragging
    float value() const { return dragging_ ? dragValue_ : value_; }
    void setBuffered(float b) { buffered_ = b; }
    bool dragging() const { return dragging_; }
    // Wave look: playing (flowing wave) or not (straight line); live = a stream (a wave end to end, no playhead).
    void setFlowing(bool on);
    void setLive(bool live) { live_ = live; }
    // The wave is moving (playing, still visible, reduce motion off): the owner keeps repainting.
    bool waveMoving() const;
    // Extra vertical hit area (the visual track is 2 px).
    float hitPadding = 8;
    // Keyboard step for Left/Right/Up/Down (fraction of the range); 0 = default (seek 2 %, volume/plain 5 %).
    // PageUp/PageDown move 10 %, Home/End jump to the ends. Keyboard changes commit immediately (onCommit).
    float keyStep = 0;

    void paint(Canvas& c) override;
    Widget* hitTest(Point p) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseMove(const MouseEvent& e) override;
    void onMouseUp(const MouseEvent& e) override;
    void onMouseEnter() override { hover_.to(1, motion::microMs(motion::fast)); }
    void onMouseLeave() override { hover_.to(0, motion::microMs(motion::fast)); }
    bool onWheel(float dy, float, const MouseEvent&) override;
    LPCWSTR cursor() const override { return IDC_HAND; }
    bool activatable() const override { return true; }
    bool onKeyDown(const KeyEvent& e) override;
    // The ring circles the thumb (keyboard focus also shows the hover look: thicker track + thumb).
    Rect focusRect() const override;
    FocusShape focusShape() const override { return FocusShape::Circle; }
    // Fraction under the cursor while hovering (for time preview tooltips); -1 if not hovering.
    float hoverFraction() const { return hovered() ? hoverFrac_ : -1.f; }
    // Marks along the bar (fractions 0..1: a podcast episode's chapters), drawn as short hairline ticks.
    void setMarks(std::vector<float> marks);

private:
    float fractionAt(float x) const;
    void paintWave(Canvas& c);
    Look look_;
    void paintMarks(Canvas& c, float cy, float height, Color color);
    float value_ = 0, buffered_ = 0, dragValue_ = 0, hoverFrac_ = 0;
    std::vector<float> marks_;
    bool dragging_ = false;
    bool live_ = false;
    Anim hover_;
    Anim flow_;   // wave amplitude 0..1
    Anim drag_;   // pressed / dragging: the thumb grows over a soft halo, the playhead keeps its hover size
};

// ---------------------------------------------------------------------------------------------------
// Hi-fi volume knob: 36 ring, 2x12 accent indicator, -135..+135 deg; drag vertically or scroll.
class Knob : public Widget {
public:
    Knob() { focusable = true; }
    std::function<void(float)> onChange;
    void setValue(float v);
    float value() const { return value_; }
    void paint(Canvas& c) override;
    bool onMouseDown(const MouseEvent& e) override;
    void onMouseMove(const MouseEvent& e) override;
    void onMouseUp(const MouseEvent&) override { drag_.to(0, motion::microMs(motion::normal)); }
    bool onWheel(float dy, float, const MouseEvent&) override;
    void onMouseEnter() override { hover_.to(1, motion::microMs(motion::normal)); }
    void onMouseLeave() override { hover_.to(0, motion::microMs(motion::normal)); }
    LPCWSTR cursor() const override { return IDC_SIZENS; }
    std::wstring tooltip() const override;
    // Keyboard: Up/Right +5 %, Down/Left -5 %, PageUp/PageDown 10 %, Home/End; Enter / Space = press to mute
    // (and back to the previous level), like a hi-fi amplifier knob.
    bool activatable() const override { return true; }
    bool onKeyDown(const KeyEvent& e) override;
    bool onActivate() override;
    Rect focusRect() const override { return rect().center(36, 36); }
    FocusShape focusShape() const override { return FocusShape::Circle; }

private:
    float value_ = 0.7f;
    float unmuted_ = 0.7f;   // level restored by the mute press
    float dragStartValue_ = 0, dragStartY_ = 0;
    Anim angle_{0.7f}, hover_, drag_;   // drag_: held, the ring turns fg.primary
};

// ---------------------------------------------------------------------------------------------------
class Spinner : public Widget {
public:
    explicit Spinner(float size = 20) : size_(size) { hitTestVisible = false; }
    void paint(Canvas& c) override;

private:
    float size_;
};

// Separator hairline (horizontal).
class Hairline : public Widget {
public:
    Hairline() { hitTestVisible = false; }
    void paint(Canvas& c) override;
};

// Formats milliseconds as "m:ss" / "h:mm:ss" (tabular mono in the UI).
std::wstring formatDuration(int64_t ms, bool padMinutes = true);

} // namespace st::ui
