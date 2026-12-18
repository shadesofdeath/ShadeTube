#pragma once
// Top-level window hosting a widget tree. Windows: a Win32 window rendered with Direct2D (Window_win.cpp). Linux: a GTK 4
// window whose drawing area shows frames painted with cairo (Window_gtk.cpp); the same widgets, layout and painting
// (Window.cpp), a self-drawn title bar there too.
//
// - Custom chrome: the client area covers the whole window (WM_NCCALCSIZE) while keeping the DWM shadow,
//   rounded corners, resize borders, Aero Snap and Windows 11 snap layouts (HTMAXBUTTON).
// - Rendering is on demand: invalidate() marks the window dirty; the App loop renders dirty windows
//   (and keeps rendering while animations run).
// - Overlays (menus, dialogs, toasts) live in a separate layer above the root, with optional modality.
#include "gfx/Device.h"
#include "ui/Anim.h"
#include "ui/HoldGesture.h"
#include "ui/Widget.h"
#ifdef ST_NATIVE_MAC
#include "ui/MacGlassChrome.h"
#endif

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <typeinfo>
#include <vector>

namespace st::ui {

struct WindowOptions {
    std::wstring title = L"ShadeTube";
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, width = 1440, height = 900;   // DIPs
    int minWidth = 960, minHeight = 600;
    bool customChrome = true;
    bool resizable = true;
    bool topmost = false;
    bool toolWindow = false;     // no taskbar button and no minimize box (mini player)
    bool maximized = false;
    float zoom = 1.f;            // user zoom on top of the monitor DPI (see Window::setZoom)
    bool backdrop = false;       // Windows 11 Mica behind a translucent client area (Window::setBackdrop)
    // The window's own corners follow Ayarlar › Görünüm › Köşe yuvarlaklığı (gfx::Theme::cornerRadius(); the main
    // window, the mini player, the video window): Window::applyCorners. Without it they are the system's default.
    bool themeCorners = false;
};

class Overlay;
class Acrylic;

// The areas a partial frame repaints (Window::invalidateAfterShown(ms, area); Linux paints only those): `r` is added to
// `areas`, joined with one it overlaps or touches when their bounding box is not much more than the two (a strip along
// an edge and the corner next to it; the same area asked twice), so the list stays a few rectangles; past
// kMaxDirtyAreas they become their bounding box. Pure (uiport_test).
inline constexpr size_t kMaxDirtyAreas = 8;
void addDirtyArea(std::vector<Rect>& areas, const Rect& r);

// Optional interface of an overlay widget (pushOverlay; found with dynamic_cast), used by the overlay family
// (ui/Popups, the command palette):
// - prepareBackdrop(): called right before the overlay paints, with nothing pushed on the canvas, so it can capture
//   what has been painted below it (its acrylic material, ui/Acrylic.h). Only for overlays that are open.
// - exiting(): asked when removeOverlay() takes it out. While it returns true the overlay is still painted (above the
//   open overlays, so a capture never contains it) but gets no input, focus or modality and no window(); then it is
//   deleted. Its close animation.
// - coversWindow(): the open overlay paints every pixel of the window opaque now (a full-window view, faded in all the
//   way): the tree and the overlays below it are not painted at all (nothing of them would show), so whatever they
//   animate costs nothing meanwhile.
class OverlayLayer {
public:
    virtual ~OverlayLayer() = default;
    virtual void prepareBackdrop(Canvas&, Window&) {}
    virtual bool exiting() const { return false; }
    virtual bool coversWindow() const { return false; }
    // The tab stop that gets the focus when the overlay opens; `first` is the first one (the Window's choice).
    virtual Widget* initialFocus(Widget* first) { return first; }
};

class Window {
public:
    explicit Window(const WindowOptions& options);
    virtual ~Window();

#ifdef _WIN32
    HWND hwnd() const { return hwnd_; }
#elif defined(ST_NATIVE_MAC)
    // The NSWindow (NSWindow*), for native dialogs and platform integration.
    void* nativeWindow() const;
    void* gtkWindow() const { return nativeWindow(); }
#else
    // The GtkWindow (GtkWindow*), for native dialogs' parent and the platform glue.
    void* gtkWindow() const;
#endif
    void show(int cmd = SW_SHOW);
    void close();
    // Re-applies the theme-dependent native frame after a live gfx::Theme::load(): DWMWA_USE_IMMERSIVE_DARK_MODE and
    // the bg.base border/caption color, then relayout + repaint.
    void applyTheme();

    // System backdrop (Windows 11 22H2+ Mica, DWMSBT_MAINWINDOW). While in effect, DWM draws Mica behind the whole
    // window and the window paints its base surface with the translucent Canvas::surface(); anything that paints itself
    // opaque stays opaque. That needs the premultiplied composition swap chain, which is chosen when the window is
    // created (WindowOptions::backdrop) and kept: such a window turns Mica off and on again live (the setting,
    // WM_SETTINGCHANGE for transparency effects / high contrast), painting opaque while off, and never shows a
    // see-through frame. A window created without it keeps today's HWND swap chain: setBackdrop(true) there only
    // takes effect after a restart (backdropLive() false).
    void setBackdrop(bool on);
    bool backdropActive() const { return backdropOn_; }
    bool backdropLive() const;   // the window can show Mica now (composition swap chain)
    // Room (DIPs from the right edge) the system's own caption buttons take; 0 while the window draws its own. Only on
    // Windows under Mica, when something inside the process keeps the DWM frame extended into the window (a theming
    // mod hooking DwmExtendFrameIntoClientArea, issue #6): DWM's buttons then show through the translucent title bar,
    // so they become the buttons (they work as on a standard frame) and the title bar leaves out its own.
#ifdef _WIN32
    float systemCaptionWidth() const { return systemCaption_; }
#else
    float systemCaptionWidth() const { return 0.f; }
#endif
    // Room (DIPs from the left edge) the system's traffic lights take: macOS windows with a self-drawn title bar
    // (ui/MacChrome) show the native close / minimize / zoom buttons there instead of the title bar's own. 0 elsewhere,
    // and in full screen (the buttons hide with the title bar).
#ifdef __APPLE__
    float leadingCaptionWidth() const { return macTrafficLights_ && !fullscreen_ ? 78.f : 0.f; }
#else
    float leadingCaptionWidth() const { return 0.f; }
#endif
    // Two-pass macOS 26 Liquid Glass split:
    //   Composite: single-pass software composite (headless/screenshots or non-glass windows)
    //   Backdrop:  scrollable content behind floating glass (painted into backdrop layer)
    //   Foreground: floating chrome UI, wave, EdgeLight, and overlays (painted with transparent background)
    enum class GlassRenderPass { Composite, Backdrop, Foreground };
    GlassRenderPass glassRenderPass() const { return glassPass_; }
    bool nativeGlass() const { return nativeGlass_; }
    std::function<void(Canvas&)> onPaintBackdrop;
    std::function<bool(const Widget*)> isBackdropWidget;
#ifdef ST_NATIVE_MAC
    void setGlassSlot(mac::GlassSlot slot, const mac::GlassSlotSpec& spec);
    bool backdropPixels(const uint8_t*& pixels, int& width, int& height, int& stride) const;
#endif
    enum class BackdropAvailability { Available, NeedsWindows11, TransparencyOff, HighContrast };
    static BackdropAvailability backdropAvailability();

    void setRoot(std::unique_ptr<Widget> root);
    Widget* root() const { return root_.get(); }

    // Overlays are painted above the root, topmost last. A modal overlay blocks input to everything below.
    Widget* pushOverlay(std::unique_ptr<Widget> overlay, bool modal);
    void removeOverlay(Widget* overlay);
    bool hasModal() const;

    void invalidate();
    void invalidateForeground();
    // Widget::invalidate(): `source` asked, `top` is its root (the tree or an overlay). A repaint asked for from the
    // tree is also recorded as a content change where the source is (contentGeneration()).
    void invalidateFrom(const Widget* source, const Widget* top);
    void invalidateAfter(double ms);   // schedule a repaint (e.g. player position ticks)
    // A repaint `ms` after the frame being painted is shown (frame::now(), the vblank it lands on) rather than after
    // painting began: a steady cadence that doesn't depend on the refresh rate (25 ms = every second 60 Hz frame,
    // every fourth at 120 Hz, ~30 fps). For continuous low-rate motion: the seek wave, the playing bars.
    void invalidateAfterShown(double ms);
    // The same for a repaint only `area` (window DIPs) needs: the player bar's flowing wave and time, the edge light's
    // beam (app/EdgeLightUi). Linux paints just those parts of the frame when nothing else asks for one (its frames are
    // drawn on the CPU): each area of the frame (addDirtyArea) and of the one before (the image it paints into is the
    // frame before last) with its own clip, so a strip at the top and the player bar at the bottom do not make the
    // frame whole. Windows presents whole frames (the flip-model swap chain), so it is invalidateAfterShown(ms) there.
    void invalidateAfterShown(double ms, const Rect& area);
    // The display's refresh period in ms as DWM reported it for the last frame (0 = unknown).
    double refreshPeriod() const { return period_; }
    // Content changes below the overlays, for their acrylic backdrops (ui/Acrylic): the generation advances whenever
    // a widget of the tree asks for a repaint (recorded at its window rect, plus a margin for shadows) or a layout,
    // or the window is resized, zoomed or re-themed (the whole window). lastChangeIn() = the generation of the latest
    // change after `since` that touches `area` (window DIPs), 0 = none.
    uint64_t contentGeneration() const { return contentGen_; }
    uint64_t lastChangeIn(uint64_t since, const Rect& area) const;
    void scheduleLayout();
    // Hidden (tray / mini player) or minimized windows never need a frame and never schedule a wake-up, so a
    // window nobody can see costs 0% CPU. WM_PAINT / WM_SIZE on show/restore repaint it.
    //
    // The same goes for a shown window nobody can see (userCanSee() false): the session is locked
    // (WM_WTSSESSION_CHANGE), the display is off (GUID_CONSOLE_DISPLAY_STATE), the window is cloaked (on another
    // virtual desktop: EVENT_OBJECT_CLOAKED) or other windows cover it completely. Animations, the playing wave and a
    // blinking caret then cost nothing; the notifications bring the frames back at once (unlock, display on, uncloak),
    // and so do input, activation and a move of the window itself. DXGI never reports a covered windowed flip-model
    // swap chain as occluded, so coverage is worked out from the z-order (coveredByOthers): a window that draws checks
    // every kCoverCheckMs (and kCoverCheckMs / 4 after it lost the activation); a covered one looks again every
    // kUncoverCheckMs whether part of it shows (no frame drawn then).
    bool needsFrame() const;           // dirty, animating or a scheduled repaint is due
    double nextWakeMs() const;         // absolute time of the next scheduled repaint (or +inf)
    bool isShown() const;              // visible and not minimized
    bool userCanSee() const;           // shown, and not locked away, dark, cloaked or covered
    static constexpr double kCoverCheckMs = 1000, kUncoverCheckMs = 250;
    // The window's area left visible by the windows above it in the z-order (shown, not minimized or cloaked, opaque:
    // layered windows only with constant full alpha) and within the monitors is empty.
    bool coveredByOthers() const;
    // A frame never ends the app: when one throws (device trouble the target could not recover from, a widget's paint),
    // the target is rebuilt and the frame retried after 50 ms, backing off to 2 s while it keeps failing.
    void render();
    int failedFrames() const { return failedFrames_; }   // consecutive failed frames (tests)
    // Renders the current UI into a PNG (dev screenshots / docs). Returns false on failure.
    bool renderToPng(const std::wstring& path);

    // DIP -> pixel scale of everything drawn and hit-tested: the monitor's DPI / 96 times zoom().
#ifdef _WIN32
    float scale() const { return target_ ? target_->scale() : 1.f; }
#else
    float scale() const { return scale_; }
#endif
    // The monitor's DPI / 96 alone (window sizes that are saved in DIPs must not depend on the zoom).
    float dpiScale() const;
    // User zoom (Ayarlar › Arayüz ölçeği), clamped to 0.5..3. The window keeps its pixel size and the content
    // reflows: the client area is that many fewer / more DIPs, text and icons are rendered (icon masks re-rasterised)
    // at the new pixel sizes, mouse input, NC hit-testing and the minimum track size follow. A DPI change
    // (WM_DPICHANGED) keeps the zoom.
    void setZoom(float zoom);
    float zoom() const { return zoom_; }
    // Ctrl + mouse wheel (a touchpad pinch too), offered before the widgets see the wheel: delta in notches
    // (+ = away from the user). True = taken.
    std::function<bool(float delta)> onCtrlWheel;
    // Lays out the whole tree again before the next frame, also widgets whose size did not change (a setting that
    // changes preferred heights everywhere, e.g. the track list density).
    void relayoutAll();
    Rect clientRect() const { return {0, 0, widthDip_, heightDip_}; }
    bool isMaximized() const;
    bool isMinimized() const;
    // Borderless full screen on the window's monitor (the visualizer, app/Visualizer): no caption or frame, the whole
    // monitor, no resize borders or caption drag, square corners. A maximized window is restored first and maximized
    // again when it leaves; the saved placement (GetWindowPlacement) is only right again after it left.
    void setFullscreen(bool on);
    bool isFullscreen() const { return fullscreen_; }
    // The radius (DIPs) the system rounds the window's corners with now; 0 = square. Never a maximized or full-screen
    // window. Windows 11: a themeCorners window by DWM's radius for "Köşe yuvarlaklığı" (0 / 4 / 8 px at 96 DPI:
    // gfx::corners::dwmRadius), another one by DWM's default 8 px; Windows 10 never. Linux: GTK's client-side window
    // (window.csd), a themeCorners one by the value itself (all four corners), another one by GTK's own 8 px (its top
    // corners), not when tiled or without a compositor (solid-csd). The edge light (app/EdgeLight) turns with it.
    float cornerRadius() const;
    // A themeCorners window: its corners to the current "Köşe yuvarlaklığı" (Windows: DWMWA_WINDOW_CORNER_PREFERENCE,
    // gfx::corners::dwmPreference; Linux: the CSS border-radius of its window.csd), repainted. Nothing for another one
    // or in full screen (square there; leaving it calls this again).
    void applyCorners();
    // The value changed (app/ThemeStudio): applyCorners() on every window.
    static void cornersChanged();
    bool isActive() const { return active_; }
    void minimize();
    void toggleMaximize();
#ifdef _WIN32
    HANDLE frameWaitable() const { return target_ ? target_->frameLatencyWaitable() : nullptr; }
#endif

    // Focus
    //
    // Keyboard navigation: Tab / Shift+Tab move through the focusable, visible, enabled, non-empty widgets in tree
    // order (depth first, parent before children), wrapping around. While a modal overlay (Menu, Dialog) is open
    // focus is trapped inside it; it is moved into the overlay (first tab stop) when the overlay opens and given
    // back to the previous widget when it closes. A keyboard-focused widget inside a ScrollView is scrolled into
    // view. Tab always belongs to the Window (text fields never swallow it).
    //
    // "Focus visible": the Window draws a 2 px accent ring (2 px offset, the widget's focusShape(), clipped by
    // its clipping ancestors) in a pass above the tree and the overlays, only after keyboard interaction (Tab or
    // a navigation key the focused widget handled). The next mouse click hides it. Clicking a focusable widget
    // still focuses it (Tab then continues from there) but never shows the ring.
    Widget* focusedWidget() const { return focus_; }
    // Programmatic / mouse: keeps the current focus-visible state. While a modal overlay is open, a widget outside
    // it (e.g. a page behind a Dialog focusing its search box) is not focused now but when the overlay closes.
    void setFocus(Widget* w);
    bool focusVisible() const { return focusVisible_; }   // keyboard modality: focus indicators are shown
    // Moves focus to the next/previous tab stop of the current scope (as Tab / Shift+Tab). False if none.
    bool moveFocus(bool forward);
    // Focuses `w` as keyboard navigation does: ring visible, scrolled into view.
    void focusByKeyboard(Widget* w);

    // Called by widgets being destroyed so we never keep dangling hover/focus/capture pointers.
    void forget(Widget* w);
    // Widget::setVisible(false): focus inside `w` is dropped (a hidden control must not take Enter / Space or typed
    // characters); Tab continues from where it was.
    void widgetHidden(Widget* w);
    void deferDelete(std::unique_ptr<Widget> w);

    // Unhandled key presses (global shortcuts) and lifecycle hooks.
    std::function<bool(const KeyEvent&)> onKey;
    std::function<void()> onCloseRequested;   // default: DestroyWindow
    std::function<void(bool minimized)> onMinimizeChanged;
    std::function<void()> onDestroyed;
    std::function<void(MouseButton)> onNavButton;   // mouse back/forward buttons
#ifdef _WIN32
    std::function<void(UINT, WPARAM, LPARAM)> onMessage;   // app-specific messages (tray, SMTC...)
#else
    // Files dropped from the file manager (absolute paths) at a window point (DIPs). Unset: drops are refused.
    std::function<void(const std::vector<std::wstring>& paths, Point windowPos)> onFilesDropped;
    // A drag of files over the window (DIPs; inside = still over it): for a drop highlight. `paths` is empty until the
    // dragged files have arrived (and on leave). After a drop, onFilesDropped comes first.
    std::function<void(const std::vector<std::wstring>& paths, Point windowPos, bool inside)> onFilesDragOver;
    // A double click / right click on a drag region (Widget::isDragRegion) instead of maximizing / the window menu
    // (the mini player: back to the main window / its own menu). Right click: at a window point (DIPs).
    std::function<void()> onDragRegionDoubleClick;
    std::function<void(Point windowPos)> onDragRegionMenu;
    // The pointer entered (true) or left (false) the window.
    std::function<void(bool inside)> onPointerInside;
    // A new content size (DIPs at the current zoom): GTK resizes the window around it; the desktop keeps where it is.
    // A non-resizable window gets exactly that size.
    void resizeClient(float widthDip, float heightDip);
    // Dev (SHADETUBE_OVERLAY_DEMO): a key press dispatched like a real one (its modifiers held meanwhile; one nobody
    // takes types its control / printable character), and text typed into the focused field.
    void simulateKey(const KeyEvent& e);
    void simulateText(std::wstring_view text);
    // Dev (SHADETUBE_SCROLL_DEMO, SHADETUBE_MEM_DEMO): a wheel turn at a window point (DIPs) for the widgets under it,
    // as the wheel delivers it: `dy` / `dx` in notches (+ = away from the user / to the right; fractions: a touchpad).
    void simulateWheel(Point windowPos, float dy, float dx = 0);
    // Dev (SHADETUBE_MEM_DEMO's frame times): after each frame the window drew, the UI thread's CPU time of it in ms
    // (from the frame clock's before-paint to its after-paint: the paint, the hand-over and GTK's render).
    std::function<void(double cpuMs)> onFramePainted;
#endif

    // Tooltip support (Window draws it in the overlay layer).
    void showTooltipFor(Widget* w);
    // A tooltip text "Label\tHint" shows the hint after the label in the menus' shortcut style (mono 11, fg.tertiary).
    // A hint "@<id>" is looked up when the tooltip shows through this resolver (the app maps a shortcut action id to its
    // current key combo, so a rebound key is right at once); an empty answer shows the label alone.
    static void setTooltipHintResolver(std::function<std::wstring(std::string_view id)> resolver);
    // Dev (SHADETUBE_HOVER_AT): hover state as if the pointer rested at `windowPos` (DIPs), kept until the real pointer
    // moves over the window (a pointer outside does not clear it). For screenshots of hover looks and tooltips.
    void simulateHover(Point windowPos);
    // Re-sends the pointer's position as a mouse move (posted): content that slid under a still pointer (a scroll
    // settling) updates its hover. Nothing when the pointer is not over this window.
    void refreshHover();
    // Dev (screenshots of hover states): hovers the widget at window DIP `pos` and sends it a move, as if the pointer
    // were there, without touching the real cursor.
    void simulatePointer(Point pos);

    // Press and hold (song preview, app/Preview; logic in ui/HoldGesture): a plain left press (no modifier, not a
    // double click) that a widget took and that stays within holdSlop DIPs for holdDelayMs is offered to
    // onHold(widget, press position). Returning true takes the rest of the gesture: the widget's press ends at once with
    // a release outside every widget (its press look eases back; no click, no drag starts), it sees no more moves, and
    // onHoldEnd fires when the button goes up, at Esc or when the capture is lost. Declined, moved past the slop, released early or another
    // button pressed: nothing changes, so clicks, double clicks, drags and selections behave as before.
    std::function<bool(Widget* pressed, Point windowPos)> onHold;
    std::function<void()> onHoldEnd;
    double holdDelayMs = 350;
    float holdSlop = 6;
    bool holdTaken() const { return hold_.owned(); }
    // Drops a hold that owns the gesture without its release (the app saw the button go up elsewhere): the pressed
    // widget gets its outside release, onHoldEnd is not called.
    void cancelHold();

#ifdef _WIN32
    static Window* fromHwnd(HWND hwnd);
    LRESULT handleMessageThunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
#endif
    // Window class of every Window ("ShadeTube.Window"; single-instance lookups find the app by it). setClassName only
    // before the first Window exists: a test instance gets a class of its own (main.cpp, SHADETUBE_INSTANCE_CLASS).
    // Linux: the GtkWindow's name (CSS / tests).
    static void setClassName(std::wstring name);
    static const std::wstring& className();
#ifdef _WIN32
    // `r` (screen pixels) moved and, if needed, shrunk into the work area of the monitor it is mostly on (the nearest one
    // when it is on none): the constructor's placement rule, also kept by the mini player after a drag / mode switch.
    static RECT fitToWorkArea(const RECT& r);

protected:
    virtual LRESULT handleMessage(UINT msg, WPARAM wp, LPARAM lp);
#else
    // Linux: every window that exists (the frame pump renders those that need a frame).
    static const std::vector<Window*>& all();
    // Paints the frame into the window's own image (the drawing area shows it at its next draw). Called by GTK's
    // draw; tests may call it directly.
    void paintNow();
#endif

private:
#ifdef _WIN32
    LRESULT hitTestNc(POINT screen);
#endif
    void paintFrame();
    void frameNow();                 // a frame the user asked for (show, restore, resize, WM_PAINT): drawn even if covered
    void setOccluded(bool on);
    void setCloaked(bool on);
    static void visibilityChanged();   // lock / display state: frames back for every window that can be seen
#ifdef _WIN32
    static void CALLBACK cloakEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD);
    void onMouseMessage(UINT msg, WPARAM wp, LPARAM lp);
    Point toDip(LPARAM lp) const;
    void setDwmBackdrop(bool on);
    void applyFrameColors();   // DWM border + caption color (bg.base; no caption color under Mica)
    void unextendFrame();      // the DWM frame back to the window's edges (a theming tool may have extended it)
    void checkFrame();         // unextendFrame, then whose caption buttons the title bar shows (systemCaptionWidth)
#endif
    void placeImeWindows();          // the input method's composition / candidate windows at the focused caret
    Widget* hitTest(Point p);
    void updateHover(Widget* hit);
    // `keys`: Windows' MK_CONTROL / MK_SHIFT bits (a mouse message's WPARAM); Alt is read from the keyboard state.
    MouseEvent makeEvent(Widget* target, Point windowPos, MouseButton b, uintptr_t keys) const;
    void resized();
    double frameTime();
    void updateBackdrop();
    // Mouse capture and the press-and-hold timer (Win32: SetCapture / SetTimer; GTK: the implicit grab, a GLib timeout).
    void releaseMouseCapture();
    void startHoldTimer(double ms);
    void stopHoldTimer();
    void runLayout();
    void paintTooltip(Canvas& c);
    void paintLayers(Canvas& c);
    void paintFocusRing(Canvas& c);
    Widget* focusScope() const;                    // topmost modal overlay, else the root
    bool inScope(const Widget* w) const;           // attached under focusScope()
    bool dispatchKey(const KeyEvent& e);
    bool scrollByKey(const KeyEvent& e);
    void restartRing();
    void applyPendingOverlayFocus();

#ifdef _WIN32
    HWND hwnd_ = nullptr;
    std::unique_ptr<gfx::WindowTarget> target_;
#elif defined(ST_NATIVE_MAC)
    struct Mac;
    std::unique_ptr<Mac> mac_;
    float scale_ = 1.f;                // pixels per DIP (the backing scale times the zoom)
    double areaWakeAt_ = 1e300;        // invalidateAfterShown(ms, area): when, and the areas (addDirtyArea)
    std::vector<Rect> wakeAreas_;
    friend struct WindowMacAccess;
#else
    struct Gtk;                        // the GTK widgets, the frame image, input state (Window_gtk.cpp; Android: the
                                       // frame image, touch state, Window_android.cpp)
    std::unique_ptr<Gtk> gtk_;
    float scale_ = 1.f;                // pixels per DIP (the surface scale times the zoom)
    double areaWakeAt_ = 1e300;        // invalidateAfterShown(ms, area): when, and the areas (addDirtyArea)
    std::vector<Rect> wakeAreas_;
    void loadCss();                    // the window's style sheet: its background, "Köşe yuvarlaklığı" (applyCorners)
    friend struct WindowGtkAccess;
#endif
    WindowOptions options_;
    std::unique_ptr<Widget> root_;
    struct OverlayEntry {
        std::unique_ptr<Widget> widget;
        bool modal;
        OverlayLayer* layer = nullptr;
    };
    std::vector<OverlayEntry> overlays_;
    std::vector<std::unique_ptr<Widget>> exiting_;   // removed overlays playing their close animation (OverlayLayer)
    std::vector<std::unique_ptr<Widget>> graveyard_;
    void noteChange(const Rect& r);
    struct Change {
        uint64_t gen;
        Rect r;
    };
    std::vector<Change> changes_;   // the latest content changes (bounded; older ones count as "changed")
    uint64_t contentGen_ = 0, droppedGen_ = 0;

    float widthDip_ = 0, heightDip_ = 0;
    float zoom_ = 1.f;
    bool dirty_ = true;
    bool dirtyBackdrop_ = true;
    bool dirtyForeground_ = true;
    bool layoutDirty_ = true;
    bool animating_ = false;
    bool active_ = true;
    bool trackingLeave_ = false;
    bool maxButtonHot_ = false;
    bool simulatedHover_ = false;   // simulateHover(): WM_MOUSELEAVE leaves the hover alone
    bool backdropWanted_ = false;   // setBackdrop()
    bool backdropOn_ = false;       // wanted, available and live: DWM Mica + translucent base surface
    bool dwmOffPending_ = false;    // DWM backdrop goes off once the next (opaque) frame is up
    bool fullscreen_ = false;       // setFullscreen(): what to go back to
    bool themeCorners_ = false;     // WindowOptions::themeCorners (applyCorners)
#ifdef __APPLE__
    bool macTrafficLights_ = false; // leadingCaptionWidth()
#endif
    GlassRenderPass glassPass_ = GlassRenderPass::Composite;
    bool nativeGlass_ = false;
    bool savedMaximized_ = false;
#ifdef _WIN32
    LONG savedStyle_ = 0;
    RECT savedRect_{};
    float systemCaption_ = 0;       // systemCaptionWidth()
    RECT captionButtons_{};         // DWM's caption buttons in client pixels, while they are the window's
#endif
    double wakeAt_ = 1e300;
    double lastFrameAt_ = 0;   // frame time of the last render (frameTime())
    double period_ = 0;        // the refresh period frameTime() saw
    // Seen by nobody (userCanSee) and failed frames (render).
    bool occluded_ = false, cloaked_ = false;
    double coverCheckAt_ = 0;  // next coveredByOthers() (inactive and drawing, or covered)
    int failedFrames_ = 0;
    double retryAt_ = 0;       // a failed frame is tried again from then on
#ifdef _WIN32
    HPOWERNOTIFY displayNotify_ = nullptr;
#endif
    bool sessionNotify_ = false;

    Widget* hover_ = nullptr;
    Widget* capture_ = nullptr;
    Widget* pressing_ = nullptr;   // inside its onMouseDown; forget() clears it when the handler destroys it
    Widget* focus_ = nullptr;

    // Keyboard focus state
    bool focusVisible_ = false;
    Widget* navStart_ = nullptr;                   // where Tab starts when nothing is focused (last click, or the
                                                   // surviving parent of a destroyed focused widget)
    struct SavedFocus {
        Widget* overlay;
        Widget* previous;                          // focus to give back when the overlay closes (nulled if it dies)
    };
    std::vector<SavedFocus> savedFocus_;
    Widget* pendingOverlayFocus_ = nullptr;        // modal overlay whose first tab stop gets focus after layout
    UINT consumedVk_ = 0;                          // Enter / Space whose press was handled: its auto-repeat is too
    Anim ringAlpha_;
    // Pages rebuild their content wholesale (Library / Search tabs, Settings). When a keyboard-focused widget dies
    // that way, focus moves to the same-type tab stop that the rebuild puts at the same place (content coordinates
    // of the surviving parent), within a short window. See applyFocusRestore().
    struct LostFocus {
        Widget* parent = nullptr;                  // surviving parent (nulled if it dies too)
        const std::type_info* type = nullptr;
        Rect rect{};                               // focusRect in parent's content space
        double until = 0;
    } lost_;
    void applyFocusRestore();

    // Press and hold (onHold)
    HoldGesture hold_;
    Widget* holdWidget_ = nullptr;   // the pressed widget while a hold is pending (nulled by forget())
    void holdTimer();
    void endHold();                  // a hold that owns the gesture ended before the release (Esc, capture lost)
    void releasePressed();           // capture_ sees a release outside itself (keeps the Win32 capture)

    // Tooltip state
    Widget* tipWidget_ = nullptr;
    double tipHoverStart_ = 0;
    std::wstring tipText_;
    Point tipAnchor_{};
    // The tooltip on screen (kept while it fades out after its widget lost the hover) and its acrylic material.
    struct ShownTip {
        bool shown = false;
        std::wstring text;
        Rect anchor{};
        float alpha = 0, outFrom = 0;
        double outStart = -1, lastVisible = -1e9;
    } tip_;
    std::unique_ptr<Acrylic> tipMaterial_;
};

} // namespace st::ui
