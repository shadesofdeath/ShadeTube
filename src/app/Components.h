#pragma once
// App-specific building blocks: artwork, media cards, section headers and the virtualized track table.
#include "app/AppContext.h"
#include "app/DragDrop.h"
#include "app/Preview.h"
#include "app/PageTransition.h"
#include "app/TrackColumns.h"
#include "gfx/Text.h"
#include "ui/Anim.h"
#include "ui/Controls.h"
#include "ui/Micro.h"
#include "ui/Widget.h"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace st::app {

using gfx::Color;
using gfx::Rect;
using ui::Canvas;

enum class Placeholder { Album, Artist, Playlist, Folder };   // Folder: a Spotify library folder

// Draws the best-fitting image (or the design placeholder while loading / when missing).
void drawArtwork(Canvas& c, const std::vector<catalog::Image>& images, const Rect& r, float radius,
                 Placeholder ph = Placeholder::Album, bool circle = false, Priority prio = Priority::High);

// The playing indicator (ui::paintEqualizer) for the current track's row / tile: the bars move while the player plays
// and freeze where they are while it is paused or loading. `owner` repaints while they move (not under the full-screen
// lyrics, which cover every list).
void drawPlayingBars(Canvas& c, ui::Widget* owner, const Rect& box, Color color);

// Deterministic deep color from the category palette for tiles without artwork (a dark-theme tone; paint it
// through tileFill()).
Color tileColor(std::string_view seed);
// The fill a tile tone gets in the current theme: dark = the tone itself, light = a pale paper tint of its hue
// (so fg.primary text keeps its contrast). Evaluated at paint time, so tiles follow a live theme switch.
Color tileFill(Color tone);

// ---------------------------------------------------------------------------------------------------
// Track change in the blocks that show the current track (player bar, mini player): the old cover and lines slide
// 10 DIP out and fade while the new ones slide in (motion::slow; next: up, previous: down). Only a new track id after
// another track starts it: metadata refreshes of the same track (tags, a station's song title), the first track and
// a cleared player change in place. Reduce motion = instant.
class TrackSwap {
public:
    // From sync(): true when the track changed and the transition started (the caller keeps what it showed so far as
    // the outgoing layer). The direction comes from the play order: an earlier slot of the same queue = previous.
    bool update(const player::Player* p);
    bool running() const { return t_.running(); }
    struct Layer {
        float alpha = 1, dy = 0;
    };
    Layer outgoing() const;   // alpha 0 when done
    Layer incoming() const;
    float progress() const;   // eased 0..1 (things that move from the old layout to the new one)

private:
    std::string id_;
    int index_ = -1;
    uint64_t gen_ = 0;
    bool started_ = false;
    float dir_ = 1;
    ui::Anim t_{1.f};
};

// Cover art of the current track that cross-fades in over the placeholder when its image arrives after the first
// paint (a new track whose cover is still loading); one per place it is drawn.
class FadingArt {
public:
    void draw(Canvas& c, const std::vector<catalog::Image>& images, const Rect& r, float radius);

private:
    std::string url_;
    bool waiting_ = false;
    ui::Anim in_{1.f};
};

// ---------------------------------------------------------------------------------------------------
// Opening it (click, Enter, the play button) arms its cover for the page transition (app/PageTransition); a press and
// hold on the cover previews it (app/Preview).
class MediaCard : public ui::Widget, public CoverSource, public PreviewSource {
public:
    enum class Shape { Square, Circle };
    MediaCard(std::wstring title, std::wstring subtitle, std::vector<catalog::Image> images, Shape shape = Shape::Square,
              Placeholder ph = Placeholder::Album);

    std::function<void()> onOpen;
    std::function<void()> onPlay;              // hover play button (hidden when unset)
    std::function<void(gfx::Point)> onContext;
    // Square cards: draws the artwork into the given rect instead of drawArtwork (a cover of its own while the image
    // loads or when there is none: Sesli kitaplar' books); unset = drawArtwork.
    std::function<void(Canvas&, const Rect&)> drawArt;
    // Small accent pill on the artwork's top-left corner ("YENİ"); "" = none. Square cards only.
    void setBadge(std::wstring text) { badge_ = gfx::Text(std::move(text), gfx::type::monoBadge); }
    // A neutral text badge before the subtitle (badge::aiLabel(): İçerik filtreleri' "AI"); nullptr = none. The label
    // is shared, never owned.
    void setMark(gfx::Text* label) { mark_ = label; }
    // Song preview (app/Preview): what a press and hold on the cover samples (preview::collectionTarget of the route
    // it opens); unset = none.
    std::optional<preview::Target> previewTarget;
    std::optional<PreviewHit> previewAt(gfx::Point windowPos, bool keyboard) override;

    float preferredHeight(float width) override;
    void paint(Canvas& c) override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseUp(const ui::MouseEvent& e) override;
    void onMouseMove(const ui::MouseEvent& e) override;
    void onMouseEnter() override { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }
    void onMouseLeave() override;
    LPCWSTR cursor() const override { return IDC_HAND; }
    // Keyboard (focusable, see ui::Widget): Enter / Space open, menu key / Shift+F10 open the context menu.
    bool activatable() const override { return true; }
    bool onActivate() override;
    bool onKeyDown(const ui::KeyEvent& e) override;
    Rect focusRect() const override;
    ui::FocusShape focusShape() const override { return shape_ == Shape::Circle ? ui::FocusShape::Circle : ui::FocusShape::Rect; }
    bool coverFor(const std::string& key, SharedCover& out) override;

private:
    Rect artRect() const;
    Rect playRect() const;
    SharedCover cover() const;
    gfx::Text title_, subtitle_, badge_;
    gfx::Text* mark_ = nullptr;
    std::vector<catalog::Image> images_;
    Shape shape_;
    Placeholder ph_;
    ui::Anim hover_, press_;
    bool playHot_ = false;
    bool playPressed_ = false;          // the press is on the play button (it shrinks, the card stays)
    ui::Anim playHotA_, playPressA_;    // ui::card::Play's hot / press
};

// ---------------------------------------------------------------------------------------------------
class SectionHeader : public ui::Widget {
public:
    SectionHeader(std::wstring title, std::wstring meta = {}, std::wstring link = {});
    std::function<void()> onLink;
    // More links left of the main one ("Ülke değiştir" before "Tümünü gör"), in the order added (right to left).
    ui::Button* addLink(std::wstring label, std::string icon, std::function<void()> onClick);
    void setMeta(std::wstring meta) {
        meta_.setText(std::move(meta));
        invalidate();
    }
    float preferredHeight(float) override { return 48; }
    void layout() override;
    void paint(Canvas& c) override;

private:
    gfx::Text title_, meta_;
    ui::Button* link_ = nullptr;
    std::vector<ui::Button*> extra_;
    float linksW_ = 0;   // room the links take at the right (title and meta stay left of it)
    float titleW_ = 0;   // the title's natural width
    uint64_t titleGen_ = ~0ull;
};

// ---------------------------------------------------------------------------------------------------
// Badges: one look for every mark next to a song (track tables, the queue panel, the player bar, Now Playing).
//  - Text badges: 14 DIP, the badge radius, a 1 px outline and mono 9 text. Neutral: hairline.strong / fg.secondary
//    ("ENGELLİ", "YEREL", "KULLANILAMIYOR"); Accent: the accent's outline and text over accent.tint06 ("ÖNERİLEN"
//    with its sparkle, a listen-together guest's "+ AD").
//  - Explicit: the spec's filled "E" square (fg at 14 %).
//  - Downloaded: a 12 DIP accent disc with a check.
// They sit on the title line after the title, in this order: E, downloaded, recommended / added by, blocked, local.
namespace badge {
enum class Tone { Neutral, Accent };
inline constexpr float kH = 14, kGap = 6, kMark = 12;
// Width of a text badge with `label` (and an 8 DIP icon before it).
float width(gfx::Text& label, bool icon = false);
// Draws a text badge with its left edge at x, centered on cy; returns its width.
float draw(Canvas& c, float x, float cy, gfx::Text& label, Tone tone, std::string_view icon = {});
float drawExplicit(Canvas& c, float x, float cy);      // returns its width (14)
float drawDownloaded(Canvas& c, float x, float cy);    // returns its width (12)
// The shared labels (created once): "ENGELLİ", "YEREL", "KULLANILAMIYOR", "AI" (İçerik filtreleri).
gfx::Text& blockedLabel();
// "ERTELENDİ · 12 GÜN" (app/Snooze): one per day count, created on first use.
gfx::Text& snoozedLabel(int daysLeft);
gfx::Text& aiLabel();
// "MAX": a song known to have a Maksimum version (app/MaxTracks; YouTube Premium's 256 kbps audio).
gfx::Text& maxLabel();
gfx::Text& localLabel();
gfx::Text& unavailableLabel();
} // namespace badge

// ---------------------------------------------------------------------------------------------------
// Virtualized track table (spec: Track row). Rows are painted from the model: no per-row widgets.
// Rows can be dragged (app/DragDrop): the pressed row, or the whole selection when the pressed row is part of it, onto
// the sidebar's playlists / Liked Songs or the queue panel. Escape cancels the drag. A reorderable table (a playlist the
// user may edit) also takes its own rows: they move in front of the row under the pointer (a line shows where).
//
// Columns (app/TrackColumns): # | title block | album | added | plays | actions | duration | more. The optional columns
// give way to the title as the table narrows; which of them a list shows is the user's (the column header's context
// menu, Settings::trackColumns). Clicking a column header sorts by it (asc -> desc -> the list's own order); the page
// hears it through onSortChanged and keeps its sort menu in step. The hover actions (add to queue, more) fade and slide
// into room reserved for them, so nothing moves. The header sticks to the top of the page while the table scrolls
// under it, unless a collapsing page header docks it (CollapseBar: setHeaderDocked).
class TrackTable : public ui::Widget, public DropTarget, public PreviewSource {
public:
    ~TrackTable() override;
    struct Options {
        bool showArt = true;
        bool showAlbum = true;
        bool showAdded = true;
        bool albumNumbering = false;   // show track numbers instead of the row index
        bool showHeader = true;
        bool markLocal = true;         // the "YEREL" badge on local files (off where every row is one: Yerel dosyalar)
        bool markDownloaded = true;    // the "downloaded" disc (off where every row is one: İndirilenler)
    };
    explicit TrackTable(Options opts);

    void setTracks(std::vector<catalog::Track> tracks);
    void appendTracks(std::vector<catalog::Track> tracks);   // paging
    const std::vector<catalog::Track>& tracks() const { return tracks_; }
    // Visible tracks in display order (after sort/filter) — this is what gets queued on play.
    std::vector<catalog::Track> displayedTracks() const;
    // The search text; "bpm:150-175", "bpm:>140", "bpm:<100" or "bpm:128" in it keep only songs of that tempo (app/Bpm).
    void setFilter(const std::wstring& text);
    // A BPM range kept besides the search (the column header's menu: presets, a custom range); 0, 0 = none.
    void setBpmRange(float lo, float hi);
    enum class SortKey { None, Title, Album, Added, Duration, Plays, Bpm, Key };   // Key: Camelot order (1A 1B 2A...)
    void setSort(SortKey key, bool descending);
    SortKey sortKey() const { return sortKey_; }
    bool sortDescending() const { return sortDesc_; }
    // A sort as a settings value: "title", "added:desc"... ("" = None), and back (anything else = None).
    static std::string sortValue(SortKey key, bool descending);
    static SortKey sortFromValue(std::string_view value, bool& descending);
    bool hasPlays() const { return hasPlays_; }   // some row has a play count (SortKey::Plays means something)
    void setPlaylistId(std::string id) { playlistId_ = std::move(id); }
    void setLoadingRows(int n) { loadingRows_ = n; requestLayout(); }   // skeleton rows at the end

    std::function<void(int displayIndex)> onPlay;   // index into displayedTracks()
    std::function<void()> onNearEnd;                 // request next page
    // Up on the first row / Down on the last (-1 / +1) is offered here first: true takes the key (a page moving the
    // keyboard on to what is above / below the list). Unset: the cursor stays.
    std::function<bool(int dir)> onEdge;
    // The sort changed from a column header click (key, descending): the page's sort menu / label follows. Not called
    // for setSort() itself.
    std::function<void(SortKey, bool)> onSortChanged;
    // "Geliştir" (app/SmartShuffle): recommended rows get "+" (add it to the list) and "×" (hide it) in place of the
    // heart when these are set; `key` is the collection they were recommended for (the track menu's entries).
    std::function<void(const catalog::Track&)> onAddRecommended, onHideRecommended;
    void setRecommendKey(std::string key) { recommendKey_ = std::move(key); }
    // A label chip after the title (accent tint, mono, upper case as given; "" = none): a blend's "AYŞE" / "ORTAK".
    std::function<std::wstring(const catalog::Track&)> chipFor;

    // Reordering by drag (needs onReorder). Only in the list's own order ("Özel sıra"), unfiltered and with no
    // "Geliştir" recommendations between the rows.
    void setReorderable(bool on) { reorderable_ = on; }
    bool canReorder() const;
    // The moved rows (tracks_ indices, display order) and the tracks_ index they go in front of (size() = the end).
    // Runs after the drop event (posted): the handler may rebuild the table.
    std::function<void(std::vector<int> rows, int insertBefore)> onReorder;
    // Delete key (and the track menu's "remove from this list", see showTrackMenu): the list's own selected rows.
    // Posted like onReorder.
    std::function<void(const std::vector<catalog::Track>&)> onRemove;
    // Selects these tracks_ indices (rows that just moved); the keyboard cursor goes to the first.
    void selectRows(const std::vector<int>& rows);

    bool dragOver(const DragPayload& payload, gfx::Point windowPos) override;
    void dragLeave() override;
    void drop(const DragPayload& payload, gfx::Point windowPos) override;
    // Song preview: the row under the press (not its heart, artist link, number or "+" / "×"), or the keyboard cursor.
    std::optional<PreviewHit> previewAt(gfx::Point windowPos, bool keyboard) override;

    static constexpr float kHeaderH = 28;
    float headerHeight() const { return opts_.showHeader ? kHeaderH + 8 : 0; }
    // Row geometry of the density in effect (Ayarlar › Liste yoğunluğu, app/Display), read at every layout / paint:
    // Rahat = the spec's track row (h 56, art 40, title B 14/600, artist B 12), Sıkı = h 40, art 28, title B 13/600,
    // artist B 11. Offsets are from the row's top.
    struct RowMetrics {
        bool compact;
        float h, art, artGap;
        float titleY, titleH, artistY, artistH;
    };
    static RowMetrics rowMetrics();
    // The column header in r (r.x / r.w: the table's own columns are used; r.y / r.h: where). Also the docked copy
    // (CollapseBar) and the sticky copy.
    void paintHeader(Canvas& c, const Rect& r);
    // A collapsing page header docks this table's column header under its bar and paints it (CollapseBar::attach):
    // the table then doesn't stick its own copy to the page's top.
    void setHeaderDocked(bool docked) { headerDocked_ = docked; }
    // Input on the docked copy (window DIPs; the CollapseBar forwards what lands on it): a left press sorts by the
    // column under it, a right press opens the columns menu; hover lights the sortable label.
    bool headerPress(gfx::Point windowPos, bool right);
    void headerHover(gfx::Point windowPos);
    void headerLeave();
    bool headerHot() const { return headerHot_ >= 0; }   // a sortable label is under the pointer
    // Placeholder rows (loading) in this table's geometry: art + title / artist bars, an album bar and the duration.
    // Also the shared SkeletonRows (app/PageWidgets).
    static void paintSkeletonRows(Canvas& c, ui::Widget* owner, const Rect& area, int rows, int seed, bool art);

    float preferredHeight(float width) override;
    void paint(Canvas& c) override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseUp(const ui::MouseEvent& e) override;
    void onMouseMove(const ui::MouseEvent& e) override;
    void onMouseLeave() override;
    // Keyboard (focused: owns its keys like before): Up/Down/PageUp/PageDown/Home/End move the selection cursor
    // (Shift extends it), Enter plays it, menu key / Shift+F10 opens the track menu, Ctrl+A selects all, Escape clears a
    // selection of several rows.
    bool onKeyDown(const ui::KeyEvent& e) override;
    Rect focusRect() const override;
    LPCWSTR cursor() const override;

private:
    enum class Hit { None, Number, Artist, Heart, Queue, More, RecAdd, RecHide };
    struct RowText {
        gfx::Text title, artist, album, added, dur, num, plays, chip;   // chip: chipFor's label, "" = none
        gfx::Text bpm;            // the tempo (app/Bpm), "" = unknown; re-read when bpmRev changes
        uint64_t bpmRev = ~0ull;
        gfx::Text key;            // the musical key ("8A" / "A min"), with the tempo; keyCamelot: the notation it used
        bool keyCamelot = true;
        // Natural widths, measured once: a gfx::Text keeps one layout per width, so measuring at another width than
        // the one it is drawn at would lay the text out again on every frame.
        float titleW = 0, artistW = 0;
        bool blocked = false;     // kara liste (cached with the texts; see blockRev_)
        int snoozedDays = 0;      // "30 gün ertele": days left, 0 = not snoozed (cached the same way)
        bool skipped = false;     // İçerik filtreleri: an explicit song while they are skipped (dimmed like blocked)
        bool ai = false;          // ... an AI artist's song while the AI filter is on (the "AI" badge)
        bool downloaded = false;  // DownloadManager::isDownloaded, re-read when dlRev changes
        uint64_t dlRev = 0;
        bool max = false;         // app/MaxTracks: the song has a Maksimum version (the MAX badge), re-read on its revision
        uint64_t maxRev = 0;
    };
    trackcols::Layout columns() const;
    uint32_t wantedColumns() const;   // what this table may show x what the user picked
    int rowAt(float y) const;         // display index or -1 (the sticky header's band is no row)
    Rect rowRect(int i) const;
    RowText& rowText(int displayIndex);
    void rebuildView();
    void paintRow(Canvas& c, int i, const Rect& r, const trackcols::Layout& col);
    void paintSelection(Canvas& c, int first, int last);   // the selected runs among the visible rows
    Hit hitAt(int i, gfx::Point p);
    int headerColumnAt(float x) const;    // SortKey under local x (as int), -1 = none
    void headerClick(float x);
    void showColumnsMenu(gfx::Point windowPos);
    void sortBy(SortKey key, bool descending);   // setSort + onSortChanged
    void setHover(int row, Hit hit);
    bool multiSelect() const { return selected_.size() > 1; }
    std::vector<catalog::Track> dragTracks() const;   // what a drag from pressRow_ carries
    std::vector<int> dragRows() const;                // the same rows as tracks_ indices
    std::vector<catalog::Track> selectedOwnRows() const;   // selection minus recommendations (display order)
    std::vector<catalog::Track> selectedTracks() const;    // the whole selection (display order)
    int dropIndexAt(gfx::Point windowPos) const;      // insertion row under the pointer (0..view_.size())
    void autoScroll(gfx::Point windowPos);            // scrolls the page while a drag rests near its edge
    // onRemove for the track menu (dropped once the table is gone).
    std::function<void(const std::vector<catalog::Track>&)> menuRemove();
    // Dev: SHADETUBE_LIST_DEMO (docs/DEVELOPMENT.md 5.4) runs its steps on the first table that gets rows.
    void scheduleDemo();
    void runDemoStep(const std::string& step);

    Options opts_;
    std::vector<catalog::Track> tracks_;
    std::vector<int> view_;          // display order -> tracks_ index
    std::wstring filter_;
    SortKey sortKey_ = SortKey::None;
    bool sortDesc_ = false;
    std::unordered_set<int> selected_;   // tracks_ indices
    int anchor_ = -1;                // keyboard cursor / range anchor (display index)
    int hover_ = -1;
    Hit hoverHit_ = Hit::None;
    int headerHot_ = -1;             // SortKey (as int) of the column header label under the pointer
    std::string recommendKey_;
    int pressRow_ = -1;
    gfx::Point pressPos_{};          // window DIPs of the press (drag threshold)
    bool dragging_ = false;          // rows are being dragged (app/DragDrop)
    int collapseOnUp_ = -1;          // tracks_ index: a plain click on a selected row selects only it on release
                                     // (a press there may start dragging the whole selection instead)
    int loadingRows_ = 0;
    std::string playlistId_;
    std::unordered_map<int, RowText> texts_;
    bool textsCompact_ = false;      // the density the cached rows' text styles are for
    uint64_t blockRev_ = 0;          // filters::revision() (kara liste + content filters) the cached rows were built with
    uint64_t snoozeRev_ = 0;         // snooze::revision() the same
    std::string genreKey_;           // the search's "tür:<genre>" (genres::key), "" = none
    uint64_t genreRev_ = 0;          // genrelookup::revision() the view was filtered with
    uint64_t dlRev_ = 1;             // bumped when the downloads change (rows re-read their mark)
    ui::HoverFade hoverFade_;        // the hovered row's background and glyphs fade in / out (ui/Micro)
    std::string popId_;              // the track whose heart was just clicked: its like / unlike feedback
    ui::HeartPop pop_;
    std::string curId_;              // the playing song at the last paint and whether it was liked (a like made
    bool curLiked_ = false;          // elsewhere pops its row's heart too)
    bool nearEndSignaled_ = false;
    bool reorderable_ = false;
    bool headerDocked_ = false;
    bool hasPlays_ = false;          // some row has a play count (the Dinlenme column may show)
    float bpmLo_ = 0, bpmHi_ = 0;    // the search's bpm: range, else the menu's (0, 0 = none)
    float menuBpmLo_ = 0, menuBpmHi_ = 0;
    void showBpmRangeDialog();
    int rangeFrom_ = -1;             // where a Shift range starts (display index)
    mutable std::string userColsSrc_;   // Settings::trackColumns as last parsed
    mutable uint32_t userCols_ = 0;
    mutable bool userColsRead_ = false;
    struct HeaderTexts {
        gfx::Text num, title, album, added, plays, dur, count, bpm, key;
        int64_t countN = -1;
        bool made = false;
    } hdr_;
    float stickyY_ = -1;             // local y of the sticky header copy at the last paint (-1: not stuck)
    std::vector<int> reorderRows_;   // tracks_ indices this table's own drag moves (empty: it can't reorder)
    int dropAt_ = -1;                // insertion line while its own rows are dragged over it
    ui::Anim dropY_;                 // the line glides between slots
    double lastScrollTick_ = 0;
    Lifetime life_;                  // posted onReorder / onRemove calls die with the table
};

} // namespace st::app
