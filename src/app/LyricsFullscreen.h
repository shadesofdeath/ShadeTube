#pragma once
// Full-screen karaoke lyrics (ctx().toggleLyricsFullscreen): a modal overlay over the whole main window on Now Playing's
// drifting backdrop in the cover's colours, large centered lines, the active one filled with the accent as it is sung (per word when
// the lyrics have word times, else across the line until the next one starts) behind a soft leading edge, a thin
// progress bar and the track. Lines are drawn as geometry and ease into and out of being sung (app/LyricsRender).
// The top controls (lyrics source, "Yanlış sözler mi?", romanization, translation, timing offset −/+, share, close)
// fade out while the mouse rests. Esc / F
// close it, − / + shift the timing, a click on a line (or its translation) seeks there, the wheel scrolls for a
// moment. Everything it holds (backdrop, lyrics, text layouts, shapes) goes with it when it closes.
#include "app/Components.h"
#include "app/CoverBackdrop.h"
#include "app/LyricsRender.h"
#include "app/LyricsRomanization.h"
#include "app/LyricsService.h"
#include "lyrics/Lyrics.h"
#include "ui/Anim.h"
#include "ui/Controls.h"
#include "ui/Window.h"

#include <string>
#include <vector>

namespace st::app {

// It opens and closes with the overlay family's motion (fade in 240 ms, fade out 140 ms; none with Hareketi azalt or
// Windows' animation effects off).
class LyricsFullscreen : public ui::Widget, public ui::OverlayLayer {
public:
    static void toggle();          // opens over the main window, or closes it
    static bool isOpen();
    static void trackChanged();    // a new track started: reload (trackChangedHooks)

    LyricsFullscreen();
    ~LyricsFullscreen() override;
    void close();

    void layout() override;
    void paint(Canvas& c) override;
    bool onKeyDown(const ui::KeyEvent& e) override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseMove(const ui::MouseEvent& e) override;
    void onMouseLeave() override;
    bool onWheel(float dy, float, const ui::MouseEvent& e) override;
    LPCWSTR cursor() const override { return hoverLine_ >= 0 ? IDC_HAND : IDC_ARROW; }
    bool exiting() const override { return closing_ && exit_.running(); }

private:
    enum class State { None, Loading, Synced, Plain, Instrumental, Missing, Live };
    void load();
    void syncControls();
    void rebuildSubLines();              // romanized / translated lines under the lyrics, for their states
    float subHeight(int i, float width); // both, with their gaps above; 0 = nothing under line i
    void shiftOffset(int ms);
    void showControls();
    float lineHeight(int i, float width);
    int lineAt(gfx::Point p) const;
    double paintBackdrop(Canvas& c, const Rect& r);   // the delay until its next drift step (0 = still)
    void paintLyrics(Canvas& c, const Rect& area);
    // The karaoke fill of line i: how far each of its rows is sung at `posMs` (lyricsview::drawFill's `fill`).
    void sweepRows(int i, float width, int posMs, std::vector<float>& fill);
    float bgHeight(int i, float width);  // its background vocals with the gap above; 0 = none
    void paintFooter(Canvas& c, const Rect& r);
    void paintTop(Canvas& c, const Rect& r);

    Lifetime life_;
    std::string trackId_;
    State state_ = State::None;
    lyrics::Lyrics lyrics_;
    gfx::TextStyle style_{};
    std::vector<gfx::Text> lines_;       // a line keeps its layout only while it is on screen
    std::vector<gfx::TextShape> shapes_; // ... and its shape (app/LyricsRender)
    std::vector<float> lineH_;           // measured heights (-1 = not yet) for width lineHW_
    float lineHW_ = -1;
    lyricsview::LineMotion motion_;      // each line easing into / out of being sung
    lyricsview::BlurredLines blur_;      // CoreImage Gaussian blur cache for non-active lines
    std::vector<float> fill_, bgFill_;   // sweepRows' scratch, the background vocals' fill
    // Per line: its words for the fill (empty = timed per line), its background vocals' words, its side in a duet.
    std::vector<std::vector<lyricsview::TimedRange>> words_, bgWords_;
    std::vector<gfx::TextAlign> aligns_;
    gfx::TextStyle bgStyle_{};
    lyricsview::SubLines bg_;            // background vocals under the line (smaller, dimmer)
    LyricsTranslation translation_;      // "Çeviri"
    LyricsRomanization romanization_;    // "Romanizasyon"
    gfx::TextStyle subStyle_{};
    lyricsview::SubLines trans_, roman_; // each line's translation / romanization while shown
    std::vector<Rect> lineRects_;        // last painted (hit testing), translation included
    int active_ = -1;
    int hoverLine_ = -1;
    ui::SmoothScroll scroll_;            // follows the active line; the wheel takes over for 3 s (manualUntil_)
    ui::Anim open_, controls_, exit_;
    ui::Anim manualClear_{0.f};          // 0 -> 1 clears blur while manual scrolling
    bool closing_ = false;
    bool interludeActive_ = false;
    double manualUntil_ = 0;
    double lastMove_ = 0;
    Rect lyricsArea_{};

    ui::Widget* drag_;                   // the top strip moves the window (the title bar is covered)
    ui::Button *translate_, *earlier_, *offset_, *later_, *close_;
    ui::Button* romanize_;               // "Romanizasyon" (app/LyricsRomanization)
    ui::Button* share_;                  // "Sözleri paylaş" (app/LyricsShare)
    ui::Button* picker_;                 // "Yanlış sözler mi?" (app/LyricsPicker)
    lyrics::Choice pick_;                // the user's pick for this track
    Lifetime subs_;                      // the lyrics-choice subscription

    CoverBackdrop backdrop_;             // Now Playing's drifting cover colours (app/CoverBackdrop)
    gfx::Text title_, artist_, time_, label_;
};

} // namespace st::app
