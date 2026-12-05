#include "ui/Window.h"
#ifdef __APPLE__
#include "ui/MacChrome.h"
#endif

// ui::Window on Linux: a GTK 4 window holding one GtkDrawingArea. Frames are painted with cairo into the window's own
// image (device pixels) and the drawing area shows that image; the widgets, layout and painting are the same code as
// on Windows (Window.cpp). The platform-neutral half is Window.cpp; Window_win.cpp is the Win32 one.
//
// - Chrome: GTK's client-side decorations with an empty title bar (GTK keeps the shadow and the outer resize edges);
//   the app draws its own title bar as on Windows. A press on a widget marked isDragRegion moves the window
//   (gdk_toplevel_begin_move; a double click maximizes, a right click opens the window menu), an 8 px band inside the
//   edges resizes it like Windows' frame.
// - Frames on demand: a GLib source (the "frame pump") looks at every window before the main loop sleeps; a window
//   that needsFrame() queues a draw, painted at the next tick of GTK's frame clock (vsync paced). Nothing is queued
//   while nothing changes: an idle window costs no CPU. A window the compositor reports as suspended (minimized,
//   another workspace) counts as cloaked.
// - Input: pointer buttons and the wheel through a legacy event controller (raw presses and releases: drags keep their
//   implicit grab), motion and leave through a motion controller, keys through a key controller in the capture phase
//   (KeyEvent with Windows' virtual-key codes) and then the input method (GtkIMMulticontext), whose committed text is
//   typed as WM_CHAR would type it. Files dropped from a file manager arrive through a GtkDropTarget.

#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Bitmap.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Acrylic.h"
#include "ui/Anim.h"
#include "ui/Layout.h"
#include "ui/Micro.h"

#include <gtk/gtk.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace st::ui {

namespace {

constexpr uintptr_t kMkShift = 0x0004, kMkControl = 0x0008;   // MK_SHIFT / MK_CONTROL (winuser.h)
constexpr double kEdgePx = 8;          // the resize band inside the window's edges (logical pixels), as Windows' frame
constexpr double kPxPerNotch = 60;     // touchpad scrolling (surface pixels) in wheel notches

// CPU time of the calling thread (ms): frame costs that stay comparable while other processes share the machine.
double threadCpuMs() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
}

// Dev: SHADETUBE_FRAME_STATS=1 logs, for every 5 s in which a window drew, one "frames" line: the frames, the UI
// thread's CPU per frame (the frame clock's before-paint to after-paint: our paint, the hand-over and GTK's render of
// the frame) mean / p95 / max, our paint's mean, and the frames of a running animation that came more than 1.5
// refresh periods after the previous one (dropped). An idle window logs nothing.
bool frameStatsOn() {
    static const bool on = std::getenv("SHADETUBE_FRAME_STATS") != nullptr;
    return on;
}

// GTK's renderer: cairo, unless the user chose one (GSK_RENDERER). Every pixel of our windows is painted on the CPU, so
// a GL renderer only takes that image as a texture each frame: on a software GL (llvmpipe: virtual machines, WSL) the
// upload and its draw cost about a core while a list scrolls and the driver ~130 MB of heap, and a hardware GL loads its
// driver for the same picture (docs/DEVELOPMENT.md 3.84). Set before main(): GTK reads the variable when the first
// window gets its renderer, and no other thread runs yet.
[[maybe_unused]] const bool g_cairoRenderer = [] {
    g_setenv("GSK_RENDERER", "cairo", FALSE);
    return true;
}();

bool shown(const Widget* w) {
    for (; w; w = w->parent())
        if (!w->visible()) return false;
    return true;
}

std::wstring& classNameStorage() {
    static std::wstring name = L"ShadeTube.Window";
    return name;
}

std::vector<Window*>& allWindows() {
    static std::vector<Window*> list;
    return list;
}

// Modifier and button state as of the latest input event of any window (sys::keyDown).
GdkModifierType g_mods = static_cast<GdkModifierType>(0);
unsigned g_buttons = 0;   // bit n: button n held
guint g_layout = 0;       // the keyboard layout (group) of the latest key press (sys::keyChar)

// macOS: ⌘ is the app's Ctrl (⌘C / ⌘V / ⌘A in text fields, the Ctrl shortcuts, ⌘-click), once the menu bar has had
// its key equivalents (keyPressed); the Control key still counts too. Elsewhere unchanged.
GdkModifierType commandAsCtrl(GdkModifierType m) {
#ifdef __APPLE__
    if (m & GDK_META_MASK) m = static_cast<GdkModifierType>(m | GDK_CONTROL_MASK);
#endif
    return m;
}

bool gtkReady() {
    static const bool ok = [] {
        if (gtk_is_initialized()) return true;
        const bool r = gtk_init_check() != FALSE;
        if (!r) ST_LOG_WARN("ui", "GTK could not open a display: windows are headless (renderToPng only)");
        return r;
    }();
    return ok;
}

// Windows' virtual-key code of a key press: named keys by their keysym, letters and digits by the key's unshifted
// symbol (or, in a non-Latin layout, its position), punctuation by position (VK_OEM_*: the key, not the character).
UINT vkFor(guint keyval, guint keycode, GdkDisplay* display, guint layout) {
    switch (keyval) {
    case GDK_KEY_BackSpace: return VK_BACK;
    case GDK_KEY_Tab: case GDK_KEY_ISO_Left_Tab: case GDK_KEY_KP_Tab: return VK_TAB;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: case GDK_KEY_ISO_Enter: return VK_RETURN;
    case GDK_KEY_Escape: return VK_ESCAPE;
    case GDK_KEY_space: case GDK_KEY_KP_Space: return VK_SPACE;
    case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up: return VK_PRIOR;
    case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: return VK_NEXT;
    case GDK_KEY_End: case GDK_KEY_KP_End: return VK_END;
    case GDK_KEY_Home: case GDK_KEY_KP_Home: return VK_HOME;
    case GDK_KEY_Left: case GDK_KEY_KP_Left: return VK_LEFT;
    case GDK_KEY_Up: case GDK_KEY_KP_Up: return VK_UP;
    case GDK_KEY_Right: case GDK_KEY_KP_Right: return VK_RIGHT;
    case GDK_KEY_Down: case GDK_KEY_KP_Down: return VK_DOWN;
    case GDK_KEY_Insert: case GDK_KEY_KP_Insert: return VK_INSERT;
    case GDK_KEY_Delete: case GDK_KEY_KP_Delete: return VK_DELETE;
    case GDK_KEY_Shift_L: case GDK_KEY_Shift_R: return VK_SHIFT;
    case GDK_KEY_Control_L: case GDK_KEY_Control_R: return VK_CONTROL;
#ifdef __APPLE__
    case GDK_KEY_Alt_L: case GDK_KEY_Alt_R: return VK_MENU;               // ⌥
    case GDK_KEY_Meta_L: case GDK_KEY_Meta_R: return VK_CONTROL;          // ⌘ (see commandAsCtrl)
#else
    case GDK_KEY_Alt_L: case GDK_KEY_Alt_R: case GDK_KEY_Meta_L: case GDK_KEY_Meta_R: return VK_MENU;
#endif
    case GDK_KEY_Super_L: return VK_LWIN;
    case GDK_KEY_Super_R: return VK_RWIN;
    case GDK_KEY_Menu: return VK_APPS;
    case GDK_KEY_Pause: return VK_PAUSE;
    case GDK_KEY_Caps_Lock: return VK_CAPITAL;
    case GDK_KEY_Print: return VK_SNAPSHOT;
    case GDK_KEY_Num_Lock: return VK_NUMLOCK;
    case GDK_KEY_Scroll_Lock: return VK_SCROLL;
    case GDK_KEY_KP_Multiply: return VK_MULTIPLY;
    case GDK_KEY_KP_Add: return VK_ADD;
    case GDK_KEY_KP_Subtract: return VK_SUBTRACT;
    case GDK_KEY_KP_Decimal: case GDK_KEY_KP_Separator: return VK_DECIMAL;
    case GDK_KEY_KP_Divide: return VK_DIVIDE;
    case GDK_KEY_AudioPlay: case GDK_KEY_AudioPause: return VK_MEDIA_PLAY_PAUSE;
    case GDK_KEY_AudioNext: return VK_MEDIA_NEXT_TRACK;
    case GDK_KEY_AudioPrev: return VK_MEDIA_PREV_TRACK;
    case GDK_KEY_AudioStop: return VK_MEDIA_STOP;
    case GDK_KEY_AudioMute: return VK_VOLUME_MUTE;
    case GDK_KEY_AudioLowerVolume: return VK_VOLUME_DOWN;
    case GDK_KEY_AudioRaiseVolume: return VK_VOLUME_UP;
    case GDK_KEY_Back: return VK_BROWSER_BACK;
    case GDK_KEY_Forward: return VK_BROWSER_FORWARD;
    case GDK_KEY_Refresh: return VK_BROWSER_REFRESH;
    case GDK_KEY_Search: return VK_BROWSER_SEARCH;
    case GDK_KEY_HomePage: return VK_BROWSER_HOME;
    case GDK_KEY_Favorites: return VK_BROWSER_FAVORITES;
    default: break;
    }
    if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F24) return VK_F1 + (keyval - GDK_KEY_F1);
    if (keyval >= GDK_KEY_KP_0 && keyval <= GDK_KEY_KP_9) return VK_NUMPAD0 + (keyval - GDK_KEY_KP_0);
    // Punctuation keys by position (X keycodes are evdev codes + 8; the US layout's key there).
    switch (keycode) {
    case 20: return VK_OEM_MINUS;
    case 21: return VK_OEM_PLUS;
    case 34: return VK_OEM_4;
    case 35: return VK_OEM_6;
    case 47: return VK_OEM_1;
    case 48: return VK_OEM_7;
    case 49: return VK_OEM_3;
    case 51: return VK_OEM_5;
    case 59: return VK_OEM_COMMA;
    case 60: return VK_OEM_PERIOD;
    case 61: return VK_OEM_2;
    case 94: return VK_OEM_102;
    default: break;
    }
    guint base = keyval;
    if (display) {
        guint kv = 0;
        if (gdk_display_translate_key(display, keycode, static_cast<GdkModifierType>(0), static_cast<int>(layout), &kv,
                                      nullptr, nullptr, nullptr))
            base = kv;
    }
    const gunichar u = gdk_keyval_to_unicode(gdk_keyval_to_upper(base));
    if ((u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9')) return u;
    static const char kRow1[] = "QWERTYUIOP", kRow2[] = "ASDFGHJKL", kRow3[] = "ZXCVBNM", kDigits[] = "1234567890";
    if (keycode >= 10 && keycode <= 19) return static_cast<UINT>(kDigits[keycode - 10]);
    if (keycode >= 24 && keycode <= 33) return static_cast<UINT>(kRow1[keycode - 24]);
    if (keycode >= 38 && keycode <= 46) return static_cast<UINT>(kRow2[keycode - 38]);
    if (keycode >= 52 && keycode <= 58) return static_cast<UINT>(kRow3[keycode - 52]);
    return 0;
}

const char* cursorName(LPCWSTR id) {
    switch (reinterpret_cast<uintptr_t>(id)) {
    case 32513: return "text";
    case 32514: return "wait";
    case 32515: return "crosshair";
    case 32642: return "nwse-resize";
    case 32643: return "nesw-resize";
    case 32644: return "ew-resize";
    case 32645: return "ns-resize";
    case 32646: return "move";
    case 32648: return "not-allowed";
    case 32649: return "pointer";
    case 32650: return "progress";
    case 32651: return "help";
    default: return "default";
    }
}

const char* edgeCursor(GdkSurfaceEdge e) {
    switch (e) {
    case GDK_SURFACE_EDGE_NORTH_WEST: return "nw-resize";
    case GDK_SURFACE_EDGE_NORTH: return "n-resize";
    case GDK_SURFACE_EDGE_NORTH_EAST: return "ne-resize";
    case GDK_SURFACE_EDGE_WEST: return "w-resize";
    case GDK_SURFACE_EDGE_EAST: return "e-resize";
    case GDK_SURFACE_EDGE_SOUTH_WEST: return "sw-resize";
    case GDK_SURFACE_EDGE_SOUTH: return "s-resize";
    default: return "se-resize";
    }
}

MouseButton buttonFor(guint button) {
    switch (button) {
    case 2: return MouseButton::Middle;
    case 3: return MouseButton::Right;
    case 8: return MouseButton::Back;
    case 9: return MouseButton::Forward;
    default: return MouseButton::Left;
    }
}

uintptr_t keysFor(GdkModifierType m) {
    uintptr_t k = 0;
    if (m & GDK_SHIFT_MASK) k |= kMkShift;
    if (m & GDK_CONTROL_MASK) k |= kMkControl;
    return k;
}

} // namespace

// ---- the GTK side of a Window ----------------------------------------------------------------------------------------

struct Window::Gtk {
    GtkWidget* window = nullptr;        // GtkWindow (a reference of ours)
    GtkWidget* area = nullptr;          // GtkDrawingArea: the whole client area
    GtkIMContext* im = nullptr;
    GtkCssProvider* css = nullptr;
    GdkSurface* surface = nullptr;      // the toplevel's, once realized
    cairo_surface_t* image = nullptr;   // the last frame, device pixels
    // The image before it, painted over by the next frame: GTK's render node of the frame on screen holds a copy-on-
    // write snapshot of `image` until the next frame replaces it, so painting into `image` again would copy it first.
    cairo_surface_t* spare = nullptr;
    int imageW = 0, imageH = 0;
    // Partial frames (Window::invalidateAfterShown(ms, area)): what the last frame changed in `image` (device pixels;
    // `lastFull` = everything), so the next one painted into `spare` repaints that too; the next draw may be partial.
    bool lastFull = true;
    std::vector<Rect> lastAreas;
    bool partialWanted = false;
    bool drawQueued = false;
    double queuedAt = 0;
    bool destroyed = false;             // GTK destroyed the window (close without onCloseRequested)
    bool firstShow = true;
    GdkToplevelState state = static_cast<GdkToplevelState>(0);
    guint holdTimer = 0;
    guint hoverIdle = 0;
    bool pointerInside = false;
    double px = 0, py = 0;              // the pointer in area coordinates (logical pixels)
    bool captured = false;              // a widget took a press: the implicit grab stands in for SetCapture
    guint lastButton = 0;
    double lastPressAt = -1e9, lastPressX = 0, lastPressY = 0;
    bool lastWasDouble = false;
    std::set<UINT> keysDown;            // for KeyEvent::repeat
    bool preediting = false;
    std::string cursor;                 // the cursor name set on the area
    // Frame timing (onFramePainted, SHADETUBE_FRAME_STATS): the frame clock's phases around our draw.
    GdkFrameClock* clock = nullptr;
    double cpuAtBefore = -1;            // thread CPU at the clock's before-paint
    double paintCpu = 0;                // our paint of this clock frame (draw: paintNow), 0 when the old image was shown
    bool drew = false;                  // draw ran in this clock frame
    struct Stats {
        double since = 0, lastAt = 0;   // the current 5 s window's first and latest frame (realNow)
        std::vector<double> cpu, paint;
        int chained = 0, late = 0;      // frames right after an animating one / those that came late
        int partial = 0;                // frames that painted only an area (invalidateAfterShown(ms, area))
        int clips = 0;                  // the separately clipped areas those frames painted
        double longest = 0;             // the longest such gap (ms)
        int64_t lastFrameUs = 0;        // the clock's frame time of the previous drawn frame
        bool lastAnimating = false;     // it asked for the next frame
    } stats;
};

struct WindowGtkAccess {
    using Gtk = Window::Gtk;

    static double surfaceScale(const Window& w) {
        const auto& g = *w.gtk_;
        if (g.surface) return std::max(0.5, gdk_surface_get_scale(g.surface));
        if (g.area) return std::max(1, gtk_widget_get_scale_factor(g.area));
        return 1.0;
    }

    // Area coordinates (logical pixels) of a pointer event (whose position is in surface coordinates).
    static bool areaPoint(const Window& w, GdkEvent* ev, double* x, double* y) {
        const auto& g = *w.gtk_;
        double sx = 0, sy = 0;
        if (!g.area || !gdk_event_get_position(ev, &sx, &sy)) return false;
        GtkNative* native = gtk_widget_get_native(g.area);
        if (!native) return false;
        double tx = 0, ty = 0;
        gtk_native_get_surface_transform(native, &tx, &ty);
        const graphene_point_t in = GRAPHENE_POINT_INIT(static_cast<float>(sx - tx), static_cast<float>(sy - ty));
        graphene_point_t out;
        if (!gtk_widget_compute_point(GTK_WIDGET(native), g.area, &in, &out)) return false;
        *x = out.x;
        *y = out.y;
        return true;
    }

    // The resize edge under area point (x, y), if the window can be resized there.
    static bool edgeAt(const Window& w, double x, double y, GdkSurfaceEdge* edge) {
        const auto& g = *w.gtk_;
        if (!w.options_.resizable || w.fullscreen_ || w.isMaximized() || !g.area) return false;
        const double aw = gtk_widget_get_width(g.area), ah = gtk_widget_get_height(g.area);
        const bool l = x < kEdgePx, r = x >= aw - kEdgePx, t = y < kEdgePx, b = y >= ah - kEdgePx;
        if (!(l || r || t || b)) return false;
        *edge = t && l ? GDK_SURFACE_EDGE_NORTH_WEST : t && r ? GDK_SURFACE_EDGE_NORTH_EAST
              : b && l ? GDK_SURFACE_EDGE_SOUTH_WEST : b && r ? GDK_SURFACE_EDGE_SOUTH_EAST
              : l ? GDK_SURFACE_EDGE_WEST : r ? GDK_SURFACE_EDGE_EAST : t ? GDK_SURFACE_EDGE_NORTH : GDK_SURFACE_EDGE_SOUTH;
        return true;
    }

    static void setCursor(Window& w, const char* name) {
        auto& g = *w.gtk_;
        if (!g.area || g.cursor == name) return;
        g.cursor = name;
        gtk_widget_set_cursor_from_name(g.area, name);
    }

    static void updateCursor(Window& w) {
        auto& g = *w.gtk_;
        GdkSurfaceEdge edge;
        if (!w.capture_ && g.pointerInside && w.options_.customChrome && edgeAt(w, g.px, g.py, &edge)) {
            setCursor(w, edgeCursor(edge));
            return;
        }
        Widget* t = w.capture_ ? w.capture_ : w.hover_;
        setCursor(w, cursorName(t ? t->cursor() : IDC_ARROW));
    }

    // ---- frames

    static void draw(GtkDrawingArea*, cairo_t* cr, int width, int height, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.drawQueued = false;
        g.drew = true;
        const double ss = surfaceScale(w);
        const int pw = std::max(1, static_cast<int>(std::lround(width * ss)));
        const int ph = std::max(1, static_cast<int>(std::lround(height * ss)));
        const bool stale = !g.image || g.imageW != pw || g.imageH != ph;
        const double now = frame::realNow();
        const bool full = stale || w.dirty_ || w.animating_ || w.layoutDirty_ || now >= w.wakeAt_;
        if (stale || ((full || now >= w.areaWakeAt_) && now >= w.retryAt_)) {
            const double cpu0 = threadCpuMs();
            g.partialWanted = !full;   // only areas asked for (invalidateAfterShown(ms, area)) are due
            w.paintNow();
            g.paintCpu += threadCpuMs() - cpu0;
        }
        if (!g.image) return;
        cairo_save(cr);
        cairo_scale(cr, 1.0 / ss, 1.0 / ss);
        cairo_set_source_surface(cr, g.image, 0, 0);
        // Our pixels are the window's (the image is the area's size at the surface's scale): picked one to one, never
        // resampled, so a fractional scale (1.25, 1.5) that puts the area's origin between two device pixels (the
        // client-side shadow's width times the scale) stays sharp. A stale size (a resize in progress) is scaled.
        if (g.imageW == pw && g.imageH == ph) cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_paint(cr);
        cairo_restore(cr);
    }

    static void resize(GtkDrawingArea*, int, int, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        w.resized();
        w.invalidate();
    }

    static void scaleChanged(GObject*, GParamSpec*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        gfx::Icons::clear();   // masks rasterised for the old pixel sizes
        w.resized();
        w.invalidate();
    }

    static void stateChanged(GObject*, GParamSpec*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        if (!g.surface) return;
        const GdkToplevelState s = gdk_toplevel_get_state(GDK_TOPLEVEL(g.surface));
        const GdkToplevelState changed = static_cast<GdkToplevelState>(s ^ g.state);
        g.state = s;
        if ((changed & GDK_TOPLEVEL_STATE_MINIMIZED) && w.onMinimizeChanged)
            w.onMinimizeChanged((s & GDK_TOPLEVEL_STATE_MINIMIZED) != 0);
#if GTK_CHECK_VERSION(4, 12, 0)
        if (changed & GDK_TOPLEVEL_STATE_SUSPENDED) w.setCloaked((s & GDK_TOPLEVEL_STATE_SUSPENDED) != 0);
#endif
        if (changed & (GDK_TOPLEVEL_STATE_MAXIMIZED | GDK_TOPLEVEL_STATE_FULLSCREEN)) {
            w.scheduleLayout();
            w.invalidate();
        }
    }

    static void realize(GtkWidget* widget, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.surface = gtk_native_get_surface(GTK_NATIVE(widget));
        if (!g.surface) return;
#ifdef __APPLE__
        // macOS: the system's traffic lights instead of the title bar's caption buttons (not on tool windows: the mini
        // player keeps its own).
        if (w.options_.customChrome && !w.options_.toolWindow) w.macTrafficLights_ = mac::showTrafficLights(g.surface);
#endif
        g_signal_connect(g.surface, "notify::state", G_CALLBACK(stateChanged), &w);
        g_signal_connect(g.surface, "notify::scale", G_CALLBACK(scaleChanged), &w);
        g_signal_connect(g.surface, "notify::scale-factor", G_CALLBACK(scaleChanged), &w);
        if ((g.clock = gdk_surface_get_frame_clock(g.surface))) {
            g_object_ref(g.clock);
            g_signal_connect(g.clock, "before-paint", G_CALLBACK(beforePaint), &w);
            g_signal_connect(g.clock, "after-paint", G_CALLBACK(afterPaint), &w);
        }
        if (frameStatsOn()) {
            GskRenderer* renderer = gtk_native_get_renderer(GTK_NATIVE(widget));
            ST_LOG_INFO("ui", "frames \"{}\": GTK renders with {} at scale {}", gtk_window_get_title(GTK_WINDOW(widget)),
                        renderer ? G_OBJECT_TYPE_NAME(renderer) : "nothing", gdk_surface_get_scale(g.surface));
        }
    }

    static void unrealize(GtkWidget*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        if (g.surface) g_signal_handlers_disconnect_by_data(g.surface, &w);
        g.surface = nullptr;
        if (g.clock) {
            g_signal_handlers_disconnect_by_data(g.clock, &w);
            g_object_unref(g.clock);
            g.clock = nullptr;
        }
    }

    // ---- frame timing (onFramePainted, SHADETUBE_FRAME_STATS)

    static void beforePaint(GdkFrameClock*, gpointer data) {
        auto& g = *static_cast<Window*>(data)->gtk_;
        g.cpuAtBefore = threadCpuMs();
        g.paintCpu = 0;
        g.drew = false;
    }

    static void afterPaint(GdkFrameClock* clock, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        if (!g.drew || g.cpuAtBefore < 0) return;
        g.drew = false;
        const double cpu = threadCpuMs() - g.cpuAtBefore;
        if (w.onFramePainted) w.onFramePainted(cpu);
        if (frameStatsOn()) noteFrameStats(w, clock, cpu);
    }

    static void noteFrameStats(Window& w, GdkFrameClock* clock, double cpu) {
        auto& g = *w.gtk_;
        auto& s = g.stats;
        const double now = frame::realNow();
        const int64_t frameUs = gdk_frame_clock_get_frame_time(clock);
        gint64 interval = 0, presentation = 0;
        gdk_frame_clock_get_refresh_info(clock, frameUs, &interval, &presentation);
        // A pause of over a second ends the current window (its line says how long it really drew).
        if (!s.cpu.empty() && now - s.lastAt > 1000) logFrameStats(w, interval);
        if (s.cpu.empty()) s.since = now;
        s.cpu.push_back(cpu);
        s.paint.push_back(g.paintCpu);
        s.lastAt = now;
        if (s.lastAnimating && s.lastFrameUs > 0 && interval > 0) {
            const double gap = static_cast<double>(frameUs - s.lastFrameUs) / 1000.0;
            ++s.chained;
            if (gap > 1.5 * static_cast<double>(interval) / 1000.0) ++s.late;
            s.longest = std::max(s.longest, gap);
        }
        s.lastFrameUs = frameUs;
        s.lastAnimating = w.animating_;
        if (now - s.since >= 5000) logFrameStats(w, interval);
    }

    static void logFrameStats(Window& w, gint64 interval) {
        auto& g = *w.gtk_;
        auto& s = g.stats;
        std::vector<double> c = s.cpu;
        std::sort(c.begin(), c.end());
        double sum = 0, paintSum = 0;
        for (double v : c) sum += v;
        for (double v : s.paint) paintSum += v;
        const double n = static_cast<double>(c.size());
        ST_LOG_INFO("ui",
                    "frames \"{}\": {} in {:.1f} s ({} partial, {} clips), frame CPU mean {:.2f} p95 {:.2f} max {:.2f} ms "
                    "(our paint {:.2f}), {} of {} animation frames late (> 1.5 x {:.1f} ms), longest gap {:.1f} ms, {}x{} px",
                    g.window ? gtk_window_get_title(GTK_WINDOW(g.window)) : "", c.size(), (s.lastAt - s.since) / 1000.0,
                    s.partial, s.clips, sum / n, c[std::min(c.size() - 1, c.size() * 95 / 100)], c.back(), paintSum / n, s.late,
                    s.chained,
                    static_cast<double>(interval) / 1000.0, s.longest, g.imageW, g.imageH);
        const int64_t lastFrameUs = s.lastFrameUs;
        const bool lastAnimating = s.lastAnimating;
        s = Gtk::Stats{};
        s.lastFrameUs = lastFrameUs;
        s.lastAnimating = lastAnimating;
    }

    static void activeChanged(GObject*, GParamSpec*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        w.active_ = g.window && gtk_window_is_active(GTK_WINDOW(g.window));
        if (w.active_) {
            w.setOccluded(false);
            if (g.im) gtk_im_context_focus_in(g.im);
        } else {
            w.consumedVk_ = 0;   // its key-up goes to another window
            g.keysDown.clear();
            if (g.im) gtk_im_context_focus_out(g.im);
            if (g.captured) captureLost(w);
        }
        w.invalidate();
    }

    static gboolean closeRequest(GtkWindow*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        if (w.onCloseRequested) {
            w.onCloseRequested();
            return TRUE;   // the app decides (hide to the tray, quit)
        }
        return FALSE;      // GTK destroys the window
    }

    static void destroyed(GtkWidget*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.destroyed = true;
        if (w.onDestroyed) w.onDestroyed();
    }

    // ---- input

    static void noteModifiers(GdkModifierType m) { g_mods = commandAsCtrl(m); }

    static void motion(GtkEventControllerMotion* c, double x, double y, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        noteModifiers(gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(c)));
        const bool entered = !g.pointerInside;
        g.pointerInside = true;
        g.px = x;
        g.py = y;
        if (entered && w.onPointerInside) w.onPointerInside(true);
        try {
            pointerMoved(w, keysFor(g_mods));
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "mouse move handler failed: {}", e.what());
        }
        updateCursor(w);
    }

    // WM_MOUSEMOVE
    static void pointerMoved(Window& w, uintptr_t keys) {
        auto& g = *w.gtk_;
        const Point p{static_cast<float>(g.px / w.zoom_), static_cast<float>(g.py / w.zoom_)};
        w.setOccluded(false);
        w.simulatedHover_ = false;
        if (w.hold_.owned()) return;   // a press and hold took the gesture: its widget sees no more moves
        if (w.hold_.pending() && !w.hold_.move(p)) {   // moved past the slop: a click / drag after all
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        if (w.capture_) {
            w.capture_->onMouseMove(w.makeEvent(w.capture_, p, MouseButton::Left, keys));
            Widget* hit = w.hitTest(p);
            if (w.capture_) w.capture_->hovered_ = (hit == w.capture_);
        } else {
            Widget* hit = w.hitTest(p);
            w.updateHover(hit);
            if (w.hover_) w.hover_->onMouseMove(w.makeEvent(w.hover_, p, MouseButton::Left, keys));
        }
    }

    static void leave(GtkEventControllerMotion*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.pointerInside = false;
        if (!w.capture_ && !w.simulatedHover_) w.updateHover(nullptr);
        if (w.onPointerInside) w.onPointerInside(false);
    }

    static gboolean legacyEvent(GtkEventControllerLegacy*, GdkEvent* ev, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        try {
            switch (gdk_event_get_event_type(ev)) {
            case GDK_BUTTON_PRESS: return buttonPress(w, ev);
            case GDK_BUTTON_RELEASE: return buttonRelease(w, ev);
            case GDK_SCROLL: return scroll(w, ev);
            case GDK_GRAB_BROKEN:
                captureLost(w);
                return FALSE;
            default: return FALSE;
            }
        } catch (const std::exception& e) {   // a handler must never unwind through GTK
            ST_LOG_ERROR("ui", "input handler failed: {}", e.what());
            return TRUE;
        }
    }

    static gboolean buttonPress(Window& w, GdkEvent* ev) {
        auto& g = *w.gtk_;
        const guint button = gdk_button_event_get_button(ev);
        noteModifiers(gdk_event_get_modifier_state(ev));
        g_buttons |= 1u << std::min(button, 31u);
        double x = g.px, y = g.py;
        areaPoint(w, ev, &x, &y);
        g.px = x;
        g.py = y;
        g.pointerInside = true;
        const Point p{static_cast<float>(x / w.zoom_), static_cast<float>(y / w.zoom_)};
        w.setOccluded(false);

        // Double click: the same button again within the desktop's time and distance (a third press is a single one).
        int doubleMs = 400, doubleDist = 5;
        if (GtkSettings* s = gtk_settings_get_default())
            g_object_get(s, "gtk-double-click-time", &doubleMs, "gtk-double-click-distance", &doubleDist, nullptr);
        const double now = frame::realNow();
        const bool dbl = !g.lastWasDouble && button == g.lastButton && now - g.lastPressAt <= doubleMs &&
                         std::abs(x - g.lastPressX) <= doubleDist && std::abs(y - g.lastPressY) <= doubleDist;
        g.lastWasDouble = dbl;
        g.lastButton = button;
        g.lastPressAt = now;
        g.lastPressX = x;
        g.lastPressY = y;

        // The frame: the resize band, then the title bar's drag regions (as Windows' WM_NCHITTEST before the client).
        if (w.options_.customChrome && !w.fullscreen_ && g.surface && !w.capture_) {
            double sx = 0, sy = 0;
            gdk_event_get_position(ev, &sx, &sy);
            GdkSurfaceEdge edge;
            if (button == GDK_BUTTON_PRIMARY && edgeAt(w, x, y, &edge)) {
                gdk_toplevel_begin_resize(GDK_TOPLEVEL(g.surface), edge, gdk_event_get_device(ev), static_cast<int>(button),
                                          sx, sy, gdk_event_get_time(ev));
                return TRUE;
            }
            Widget* hit = w.hitTest(p);
            if (hit && hit->isDragRegion) {
                if (button == GDK_BUTTON_PRIMARY) {
                    if (dbl) {
                        if (w.onDragRegionDoubleClick) w.onDragRegionDoubleClick();
                        else if (w.options_.resizable) w.toggleMaximize();
                    } else {
                        gdk_toplevel_begin_move(GDK_TOPLEVEL(g.surface), gdk_event_get_device(ev), static_cast<int>(button),
                                                sx, sy, gdk_event_get_time(ev));
                    }
                    return TRUE;
                }
                if (button == GDK_BUTTON_SECONDARY) {
                    if (w.onDragRegionMenu) w.onDragRegionMenu(p);
                    else gdk_toplevel_show_window_menu(GDK_TOPLEVEL(g.surface), ev);
                    return TRUE;
                }
            }
        }
        if (g.area && !gtk_widget_has_focus(g.area)) gtk_widget_grab_focus(g.area);

        // WM_xBUTTONDOWN / WM_xBUTTONDBLCLK
        const MouseButton b = buttonFor(button);
        if (w.hold_.owned()) return TRUE;   // another button while a press and hold runs: ignored
        if (w.hold_.pending()) {
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        const uintptr_t keys = keysFor(g_mods);
        Widget* hit = w.hitTest(p);
        w.updateHover(hit);
        w.tipWidget_ = nullptr;
        w.focusVisible_ = false;
        w.navStart_ = hit;
        w.lost_ = {};
        if (w.focus_ && hit != w.focus_) w.setFocus(nullptr);
        bool handled = false;
        for (Widget* t = hit; t && !handled; t = t->parent_) {
            if (!t->enabled_) continue;
            MouseEvent e = w.makeEvent(t, p, b, keys);
            e.clicks = dbl && (b == MouseButton::Left || b == MouseButton::Right || b == MouseButton::Middle) ? 2 : 1;
            w.pressing_ = t;
            const bool took = t->onMouseDown(e);
            const bool gone = !w.pressing_;
            w.pressing_ = nullptr;
            if (gone) {
                handled = true;
                break;
            }
            if (took) {
                handled = true;
                w.capture_ = t;
                t->pressed_ = true;
                g.captured = true;
                if (t->focusable && t->window() == &w) w.setFocus(t);
            }
        }
        if (!handled && (b == MouseButton::Back || b == MouseButton::Forward) && w.onNavButton) w.onNavButton(b);
        if (button == GDK_BUTTON_PRIMARY && !dbl && w.onHold && w.capture_ && !(keys & (kMkControl | kMkShift)) &&
            !(g_mods & GDK_ALT_MASK)) {
            w.hold_.delayMs = w.holdDelayMs;
            w.hold_.slop = w.holdSlop;
            w.hold_.press(p, frame::realNow());
            w.holdWidget_ = w.capture_;
            w.startHoldTimer(w.holdDelayMs);
        }
        w.invalidate();
        updateCursor(w);
        return TRUE;
    }

    static gboolean buttonRelease(Window& w, GdkEvent* ev) {
        auto& g = *w.gtk_;
        const guint button = gdk_button_event_get_button(ev);
        noteModifiers(gdk_event_get_modifier_state(ev));
        g_buttons &= ~(1u << std::min(button, 31u));
        double x = g.px, y = g.py;
        areaPoint(w, ev, &x, &y);
        g.px = x;
        g.py = y;
        const Point p{static_cast<float>(x / w.zoom_), static_cast<float>(y / w.zoom_)};
        if (w.hold_.owned()) {
            if (button != GDK_BUTTON_PRIMARY) return TRUE;   // another button's release
            const bool ended = w.hold_.taken();
            w.hold_.release();
            w.releasePressed();
            g.captured = false;
            w.updateHover(w.hitTest(p));
            if (ended && w.onHoldEnd) {
                const auto fn = w.onHoldEnd;
                fn();
            }
            w.invalidate();
            updateCursor(w);
            return TRUE;
        }
        if (w.hold_.pending()) {
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        if (Widget* t = w.capture_) {
            w.capture_ = nullptr;
            t->pressed_ = false;
            g.captured = false;
            t->onMouseUp(w.makeEvent(t, p, buttonFor(button), keysFor(g_mods)));
            w.updateHover(w.hitTest(p));
        }
        w.invalidate();
        updateCursor(w);
        return TRUE;
    }

    // WM_CAPTURECHANGED to another window: a hold ends, the pressed widget sees its release outside.
    static void captureLost(Window& w) {
        auto& g = *w.gtk_;
        g.captured = false;
        if (w.hold_.state() != HoldGesture::State::Idle) {
            const bool ended = w.hold_.taken(), owned = w.hold_.owned();
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
            if (Widget* t = owned ? w.capture_ : nullptr) {
                w.capture_ = nullptr;
                t->pressed_ = false;
                t->onMouseUp(w.makeEvent(t, {-1e6f, -1e6f}, MouseButton::Left, 0));
            }
            if (ended && w.onHoldEnd) {
                const auto fn = w.onHoldEnd;
                fn();
            }
        }
        if (w.capture_) {
            w.capture_->pressed_ = false;
            w.capture_ = nullptr;
            w.invalidate();
        }
    }

    static gboolean scroll(Window& w, GdkEvent* ev) {
        auto& g = *w.gtk_;
        noteModifiers(gdk_event_get_modifier_state(ev));
        double dx = 0, dy = 0;
        const GdkScrollDirection dir = gdk_scroll_event_get_direction(ev);
        switch (dir) {
        case GDK_SCROLL_UP: dy = -1; break;
        case GDK_SCROLL_DOWN: dy = 1; break;
        case GDK_SCROLL_LEFT: dx = -1; break;
        case GDK_SCROLL_RIGHT: dx = 1; break;
        case GDK_SCROLL_SMOOTH:
            gdk_scroll_event_get_deltas(ev, &dx, &dy);
            if (gdk_scroll_event_get_unit(ev) == GDK_SCROLL_UNIT_SURFACE) {   // a touchpad: pixels
                dx /= kPxPerNotch;
                dy /= kPxPerNotch;
            }
            break;
        }
        if (dx == 0 && dy == 0) return TRUE;
        // Windows' sign: + = away from the user (up / left... right for the horizontal wheel).
        const float wy = static_cast<float>(-dy), wx = static_cast<float>(dx);
        if (wy != 0 && (g_mods & GDK_CONTROL_MASK) && w.onCtrlWheel && w.onCtrlWheel(wy)) return TRUE;
        double x = g.px, y = g.py;
        areaPoint(w, ev, &x, &y);
        wheel(w, {static_cast<float>(x / w.zoom_), static_cast<float>(y / w.zoom_)}, wy, wx, keysFor(g_mods));
        return TRUE;
    }

    // A wheel turn at window point p (DIPs) for the widgets under it, innermost first (WM_MOUSEWHEEL's walk).
    static void wheel(Window& w, Point p, float wy, float wx, uintptr_t keys) {
        for (Widget* t = w.hitTest(p); t; t = t->parent_) {
            if (t->enabled_ && t->onWheel(wy, wx, w.makeEvent(t, p, MouseButton::Middle, keys))) break;
        }
        w.invalidate();
    }

    static gboolean holdFired(gpointer data) {
        auto& w = *static_cast<Window*>(data);
        w.gtk_->holdTimer = 0;
        try {
            w.holdTimer();
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "hold handler failed: {}", e.what());
        }
        return G_SOURCE_REMOVE;
    }

    static gboolean hoverIdle(gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.hoverIdle = 0;
        if (g.pointerInside) {
            try {
                pointerMoved(w, keysFor(g_mods));
            } catch (const std::exception& e) {
                ST_LOG_ERROR("ui", "mouse move handler failed: {}", e.what());
            }
            updateCursor(w);
        }
        return G_SOURCE_REMOVE;
    }

    // ---- keys

    // WM_CHAR: a typed character for the focused widget of the focus scope.
    static void typeChar(Window& w, uint32_t ch) {
        Widget* f = w.inScope(w.focus_) && shown(w.focus_) ? w.focus_ : nullptr;
        if (!f) return;
        if (ch >= 32 || ch == 8 || ch == 13 || ch == 27 || ch == 1 || ch == 3 || ch == 22 || ch == 24 || ch == 26) {
            f->onChar(static_cast<wchar_t>(ch));
            w.invalidate();
        }
    }

    static gboolean keyPressed(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
        noteModifiers(state);
        // While the input method composes, its keys are its own.
        if (g.preediting && g.im && ev && gtk_im_context_filter_keypress(g.im, ev)) return TRUE;
#ifdef __APPLE__
        // macOS: GTK takes the key events before AppKit, so the menu bar's shortcuts (⌘Q, ⌘,, ⌘H, ⌘M) are asked here.
        if ((state & GDK_META_MASK) && mac::performMenuKeyEquivalent(keyval, state)) return TRUE;
        state = commandAsCtrl(state);
#endif
        GdkDisplay* display = g.window ? gtk_widget_get_display(g.window) : gdk_display_get_default();
        const guint layout = ev ? gdk_key_event_get_layout(ev) : 0;
        g_layout = layout;
        KeyEvent e;
        e.vk = vkFor(keyval, keycode, display, layout);
        e.ctrl = (state & GDK_CONTROL_MASK) != 0;
        e.shift = (state & GDK_SHIFT_MASK) != 0;
        e.alt = (state & GDK_ALT_MASK) != 0;
        e.ch = gdk_keyval_to_unicode(keyval);
        e.repeat = e.vk && !g.keysDown.insert(e.vk).second;
        // The modifier keys themselves: the state after them (GetKeyState inside the handlers).
        if (e.vk == VK_CONTROL) g_mods = static_cast<GdkModifierType>(g_mods | GDK_CONTROL_MASK);
        if (e.vk == VK_SHIFT) g_mods = static_cast<GdkModifierType>(g_mods | GDK_SHIFT_MASK);
        if (e.vk == VK_MENU) g_mods = static_cast<GdkModifierType>(g_mods | GDK_ALT_MASK);
        w.setOccluded(false);
        if (e.vk == VK_ESCAPE && w.hold_.taken()) {
            w.endHold();
            return TRUE;
        }
        const bool activationKey = e.vk == VK_RETURN || e.vk == VK_SPACE;
        bool handled = false;
        if (e.repeat && activationKey && e.vk == w.consumedVk_) {
            handled = true;
        } else if (e.vk) {
            try {
                handled = w.dispatchKey(e);
            } catch (const std::exception& ex) {
                ST_LOG_ERROR("ui", "key handler failed: {}", ex.what());
                handled = true;
            }
            if (activationKey && !e.repeat) w.consumedVk_ = handled ? e.vk : 0;
        }
        w.invalidate();
        if (handled) return TRUE;
        // Not taken as a key: the input method types it (its commit), or it is one of WM_CHAR's control characters.
        if (g.im && ev && gtk_im_context_filter_keypress(g.im, ev)) return TRUE;
        uint32_t ctl = 0;
        if (e.vk == VK_BACK) ctl = e.ctrl ? 127 : 8;
        else if (e.vk == VK_RETURN) ctl = 13;
        else if (e.vk == VK_ESCAPE) ctl = 27;
        else if (e.ctrl && !e.alt && e.vk >= 'A' && e.vk <= 'Z') ctl = e.vk - 'A' + 1;
        if (ctl) {
            try {
                typeChar(w, ctl);
            } catch (const std::exception& ex) {
                ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
            }
            return TRUE;
        }
        // Printable without an input method (none loaded): type the key's character.
        if (e.ch >= 32 && e.ch != 127 && !e.ctrl && !e.alt) {
            try {
                typeChar(w, e.ch);
            } catch (const std::exception& ex) {
                ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
            }
            return TRUE;
        }
        return e.vk == VK_TAB || e.vk == VK_F10;   // never GTK's focus moves / menu bar
    }

    static void keyReleased(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        GdkEvent* ev = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
        GdkDisplay* display = g.window ? gtk_widget_get_display(g.window) : gdk_display_get_default();
        const UINT vk = vkFor(keyval, keycode, display, ev ? gdk_key_event_get_layout(ev) : 0);
        g.keysDown.erase(vk);
        GdkModifierType m = state;
#ifdef __APPLE__
        if (vk == VK_CONTROL) m = static_cast<GdkModifierType>(m & ~(GDK_CONTROL_MASK | GDK_META_MASK));
#else
        if (vk == VK_CONTROL) m = static_cast<GdkModifierType>(m & ~GDK_CONTROL_MASK);
#endif
        if (vk == VK_SHIFT) m = static_cast<GdkModifierType>(m & ~GDK_SHIFT_MASK);
        if (vk == VK_MENU) m = static_cast<GdkModifierType>(m & ~GDK_ALT_MASK);
        noteModifiers(m);
        if (vk == w.consumedVk_) w.consumedVk_ = 0;
        if (g.im && ev) gtk_im_context_filter_keypress(g.im, ev);
    }

    static void imCommit(GtkIMContext*, const char* str, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        const std::wstring text = toWide(str ? str : "");
        try {
            for (wchar_t ch : text) typeChar(w, static_cast<uint32_t>(ch));
        } catch (const std::exception& ex) {
            ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
        }
    }

    static void imPreeditStart(GtkIMContext*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        w.gtk_->preediting = true;
        w.placeImeWindows();
    }

    static void imPreeditEnd(GtkIMContext*, gpointer data) { static_cast<Window*>(data)->gtk_->preediting = false; }

    // ---- files dropped from a file manager

    static std::vector<std::wstring> dropPaths(const GValue* value) {
        std::vector<std::wstring> paths;
        if (!value || !G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return paths;
        for (GSList* l = static_cast<GSList*>(g_value_get_boxed(value)); l; l = l->next) {
            if (char* path = g_file_get_path(G_FILE(l->data))) {
                paths.push_back(toWide(path));
                g_free(path);
            }
        }
        return paths;
    }

    static GdkDragAction dropMotion(GtkDropTarget* target, double x, double y, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        if (!w.onFilesDropped) return static_cast<GdkDragAction>(0);
        // The files are preloaded (gtk_drop_target_set_preload): empty until they have arrived.
        if (w.onFilesDragOver)
            w.onFilesDragOver(dropPaths(gtk_drop_target_get_value(target)),
                              {static_cast<float>(x / w.zoom_), static_cast<float>(y / w.zoom_)}, true);
        w.invalidate();
        return GDK_ACTION_COPY;
    }

    static void dropLeave(GtkDropTarget*, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        if (w.onFilesDragOver) w.onFilesDragOver({}, {}, false);
        w.invalidate();
    }

    static gboolean drop(GtkDropTarget*, const GValue* value, double x, double y, gpointer data) {
        auto& w = *static_cast<Window*>(data);
        if (!w.onFilesDropped || !G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST)) return FALSE;
        const std::vector<std::wstring> paths = dropPaths(value);
        if (paths.empty()) {
            if (w.onFilesDragOver) w.onFilesDragOver({}, {}, false);
            return FALSE;
        }
        try {
            w.onFilesDropped(paths, {static_cast<float>(x / w.zoom_), static_cast<float>(y / w.zoom_)});
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "drop handler failed: {}", e.what());
        }
        if (w.onFilesDragOver) w.onFilesDragOver({}, {}, false);   // the highlight goes, whatever the handler did
        w.invalidate();
        return TRUE;
    }

    // ---- the frame pump: a GLib source that renders every window that needs a frame before the loop sleeps

    static bool anyReady(int* timeoutMs) {
        double wake = 1e300;
        bool ready = false;
        for (Window* w : allWindows()) {
            if (w->needsFrame()) ready = true;
            else wake = std::min(wake, w->nextWakeMs());
        }
        if (timeoutMs) {
            const double now = frame::realNow();
            *timeoutMs = ready ? 0 : wake >= 1e299 ? -1 : static_cast<int>(std::clamp(std::ceil(wake - now), 0.0, 1e9));
        }
        return ready;
    }

    static gboolean pumpPrepare(GSource*, gint* timeout) { return anyReady(timeout); }
    static gboolean pumpCheck(GSource*) { return anyReady(nullptr); }
    static gboolean pumpDispatch(GSource*, GSourceFunc, gpointer) {
        const std::vector<Window*> windows = allWindows();
        for (Window* w : windows)
            if (std::find(allWindows().begin(), allWindows().end(), w) != allWindows().end() && w->needsFrame())
                w->render();
        return G_SOURCE_CONTINUE;
    }

    static void ensurePump() {
        static GSource* pump = nullptr;
        if (pump) return;
        static GSourceFuncs funcs = {pumpPrepare, pumpCheck, pumpDispatch, nullptr, nullptr, nullptr};
        pump = g_source_new(&funcs, sizeof(GSource));
        g_source_set_priority(pump, G_PRIORITY_DEFAULT_IDLE);
        g_source_set_name(pump, "ShadeTube frame pump");
        g_source_attach(pump, nullptr);
    }
};

// ---- Window ----------------------------------------------------------------------------------------------------------

void Window::setClassName(std::wstring name) {
    if (!name.empty()) classNameStorage() = std::move(name);
}

const std::wstring& Window::className() { return classNameStorage(); }

const std::vector<Window*>& Window::all() { return allWindows(); }

void* Window::gtkWindow() const { return gtk_ ? gtk_->window : nullptr; }

Window::Window(const WindowOptions& options) : gtk_(std::make_unique<Gtk>()), options_(options) {
    using A = WindowGtkAccess;
    zoom_ = std::clamp(options.zoom, 0.5f, 3.f);
    tipMaterial_ = std::make_unique<Acrylic>();
    allWindows().push_back(this);
    auto& g = *gtk_;
    if (!gtkReady()) {
        // Headless: no display. Laid out and painted at the asked size (renderToPng), never shown.
        scale_ = zoom_;
        widthDip_ = options.width / zoom_;
        heightDip_ = options.height / zoom_;
        noteChange(clientRect());
        scheduleLayout();
        return;
    }
    g.window = gtk_window_new();
    g_object_ref_sink(g.window);
    if (GApplication* app = g_application_get_default(); app && GTK_IS_APPLICATION(app))
        gtk_window_set_application(GTK_WINDOW(g.window), GTK_APPLICATION(app));
    gtk_window_set_title(GTK_WINDOW(g.window), toUtf8(options.title).c_str());
    gtk_widget_set_name(g.window, toUtf8(classNameStorage()).c_str());
    gtk_widget_add_css_class(g.window, "shadetube");
    themeCorners_ = options.themeCorners;
    if (themeCorners_) gtk_widget_add_css_class(g.window, "shadetube-corners");   // applyCorners()
    gtk_window_set_resizable(GTK_WINDOW(g.window), options.resizable);
    if (options.customChrome) {
        // Client-side decorations without a title bar: GTK keeps the shadow and the resize edges outside the content.
        // The stand-in title bar is hidden: shown, the theme's .titlebar min-height (46 px in GTK's default theme) put
        // an empty strip above the content and took it from the window's size.
        GtkWidget* none = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_visible(none, FALSE);
        gtk_window_set_titlebar(GTK_WINDOW(g.window), none);
    }
    // The size in logical pixels (GTK's DIPs; the window keeps it whatever the zoom). Too large for the screen: 92 %
    // of the monitor, never less than the minimum that fits (as on Windows).
    int w = options.width, h = options.height;
    int monW = 0, monH = 0;
    if (GdkDisplay* d = gdk_display_get_default()) {
        GListModel* monitors = gdk_display_get_monitors(d);
        if (g_list_model_get_n_items(monitors) > 0) {
            auto* m = static_cast<GdkMonitor*>(g_list_model_get_item(monitors, 0));
            GdkRectangle geo{};
            gdk_monitor_get_geometry(m, &geo);
            monW = geo.width;
            monH = geo.height;
            g_object_unref(m);
        }
    }
    if (monW > 0 && (w > monW * 95 / 100 || h > monH * 95 / 100)) {
        w = std::max(std::min(w, monW * 92 / 100), std::min(options.minWidth, monW));
        h = std::max(std::min(h, monH * 92 / 100), std::min(options.minHeight, monH));
    }
    gtk_window_set_default_size(GTK_WINDOW(g.window), w, h);

    g.area = gtk_drawing_area_new();
    gtk_widget_set_focusable(g.area, TRUE);
    gtk_widget_set_hexpand(g.area, TRUE);
    gtk_widget_set_vexpand(g.area, TRUE);
    {
        int minW = static_cast<int>(options.minWidth * zoom_), minH = static_cast<int>(options.minHeight * zoom_);
        if (monW > 0) {
            minW = std::min(minW, std::max(options.minWidth, monW));
            minH = std::min(minH, std::max(options.minHeight, monH));
        }
        if (options.resizable) gtk_widget_set_size_request(g.area, minW, minH);
        else gtk_widget_set_size_request(g.area, w, h);   // no resizing: the window is its content's size
    }
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(g.area), &A::draw, this, nullptr);
    g_signal_connect(g.area, "resize", G_CALLBACK(A::resize), this);
    gtk_window_set_child(GTK_WINDOW(g.window), g.area);

    auto* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(A::motion), this);
    g_signal_connect(motion, "leave", G_CALLBACK(A::leave), this);
    gtk_widget_add_controller(g.area, motion);
    auto* legacy = gtk_event_controller_legacy_new();
    g_signal_connect(legacy, "event", G_CALLBACK(A::legacyEvent), this);
    gtk_widget_add_controller(g.area, legacy);
    auto* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(A::keyPressed), this);
    g_signal_connect(keys, "key-released", G_CALLBACK(A::keyReleased), this);
    gtk_widget_add_controller(g.window, keys);
    auto* dropTarget = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    gtk_drop_target_set_preload(dropTarget, TRUE);   // the paths while hovering (what the drop would do)
    g_signal_connect(dropTarget, "motion", G_CALLBACK(A::dropMotion), this);
    g_signal_connect(dropTarget, "enter", G_CALLBACK(A::dropMotion), this);
    g_signal_connect(dropTarget, "leave", G_CALLBACK(A::dropLeave), this);
    g_signal_connect(dropTarget, "drop", G_CALLBACK(A::drop), this);
    gtk_widget_add_controller(g.area, GTK_EVENT_CONTROLLER(dropTarget));

    g.im = gtk_im_multicontext_new();
    gtk_im_context_set_client_widget(g.im, g.area);
    gtk_im_context_set_use_preedit(g.im, FALSE);   // the input method shows its own composition window
    g_signal_connect(g.im, "commit", G_CALLBACK(A::imCommit), this);
    g_signal_connect(g.im, "preedit-start", G_CALLBACK(A::imPreeditStart), this);
    g_signal_connect(g.im, "preedit-end", G_CALLBACK(A::imPreeditEnd), this);

    g_signal_connect(g.window, "realize", G_CALLBACK(A::realize), this);
    g_signal_connect(g.window, "unrealize", G_CALLBACK(A::unrealize), this);
    g_signal_connect(g.window, "notify::is-active", G_CALLBACK(A::activeChanged), this);
    g_signal_connect(g.window, "close-request", G_CALLBACK(A::closeRequest), this);
    g_signal_connect(g.window, "destroy", G_CALLBACK(A::destroyed), this);

    g.css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(g.window), GTK_STYLE_PROVIDER(g.css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    applyTheme();
    if (options.backdrop) setBackdrop(true);
    scale_ = static_cast<float>(gtk_widget_get_scale_factor(g.window)) * zoom_;
    widthDip_ = w / zoom_;
    heightDip_ = h / zoom_;
    noteChange(clientRect());
    scheduleLayout();
    A::ensurePump();
}

Window::~Window() {
    onHoldEnd = nullptr;
    hold_.cancel();
    overlays_.clear();
    exiting_.clear();
    root_.reset();
    graveyard_.clear();
    std::erase(allWindows(), this);
    auto& g = *gtk_;
    if (g.holdTimer) g_source_remove(g.holdTimer);
    if (g.hoverIdle) g_source_remove(g.hoverIdle);
    if (g.im) {
        g_signal_handlers_disconnect_by_data(g.im, this);
        gtk_im_context_set_client_widget(g.im, nullptr);
        g_object_unref(g.im);
    }
    if (g.surface) g_signal_handlers_disconnect_by_data(g.surface, this);
    if (g.clock) {
        g_signal_handlers_disconnect_by_data(g.clock, this);
        g_object_unref(g.clock);
        g.clock = nullptr;
    }
    if (g.window) {
        onDestroyed = nullptr;
        g_signal_handlers_disconnect_by_data(g.window, this);
        if (g.area) {
            g_signal_handlers_disconnect_by_data(g.area, this);
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(g.area), nullptr, nullptr, nullptr);
            // The controllers hold `this` as their signals' data.
            GListModel* ctrls = gtk_widget_observe_controllers(g.area);
            for (guint i = 0, n = g_list_model_get_n_items(ctrls); i < n; ++i) {
                GObject* c = static_cast<GObject*>(g_list_model_get_item(ctrls, i));
                g_signal_handlers_disconnect_by_data(c, this);
                g_object_unref(c);
            }
            g_object_unref(ctrls);
        }
        GListModel* ctrls = gtk_widget_observe_controllers(g.window);
        for (guint i = 0, n = g_list_model_get_n_items(ctrls); i < n; ++i) {
            GObject* c = static_cast<GObject*>(g_list_model_get_item(ctrls, i));
            g_signal_handlers_disconnect_by_data(c, this);
            g_object_unref(c);
        }
        g_object_unref(ctrls);
        if (g.css) gtk_style_context_remove_provider_for_display(gtk_widget_get_display(g.window), GTK_STYLE_PROVIDER(g.css));
        if (!g.destroyed) gtk_window_destroy(GTK_WINDOW(g.window));
        g_object_unref(g.window);
    }
    if (g.css) g_object_unref(g.css);
    if (g.image) cairo_surface_destroy(g.image);
    if (g.spare) cairo_surface_destroy(g.spare);
}

void Window::setCloaked(bool on) {
    if (on == cloaked_) return;
    cloaked_ = on;
    ST_LOG_INFO("ui", "window {}", on ? "suspended (minimized / another workspace): frames paused" : "visible again");
    if (!on) invalidate();
}

void Window::setOccluded(bool on) {
    if (on == occluded_) return;
    occluded_ = on;
    if (!on) invalidate();
}

void Window::visibilityChanged() {
    for (Window* w : allWindows()) {
        w->occluded_ = false;
        w->invalidate();
    }
}

// The compositor stops a window's frame clock while nothing of it shows (Wayland frame callbacks): no z-order walk.
bool Window::coveredByOthers() const { return false; }

bool Window::userCanSee() const { return isShown() && !cloaked_ && !occluded_; }

void Window::frameNow() {
    setOccluded(false);
    dirty_ = true;
    render();
}

void Window::placeImeWindows() {
    auto& g = *gtk_;
    Widget* f = inScope(focus_) ? focus_ : nullptr;
    Rect r;
    if (!g.im || !f || !f->caretRect(r)) return;
    const GdkRectangle area{static_cast<int>(std::lround(r.x * zoom_)), static_cast<int>(std::lround(r.y * zoom_)),
                            std::max(1, static_cast<int>(std::lround(r.w * zoom_))),
                            std::max(1, static_cast<int>(std::lround(r.h * zoom_)))};
    gtk_im_context_set_cursor_location(g.im, &area);
}

void Window::show(int cmd) {
    auto& g = *gtk_;
    if (!g.window || g.destroyed) return;
    GtkWindow* win = GTK_WINDOW(g.window);
    switch (cmd) {
    case SW_HIDE:
        gtk_widget_set_visible(g.window, FALSE);
        // Hidden (the tray, the main window behind the mini player): its frame images go (2 x 4 bytes a pixel); the
        // next frame after showing it again paints a new one.
        if (g.spare) cairo_surface_destroy(std::exchange(g.spare, nullptr));
        if (g.image) cairo_surface_destroy(std::exchange(g.image, nullptr));
        g.imageW = g.imageH = 0;
        g.lastFull = true;
        return;
    case SW_MINIMIZE:
    case SW_SHOWMINIMIZED:
    case SW_SHOWMINNOACTIVE:
        gtk_widget_set_visible(g.window, TRUE);
        gtk_window_minimize(win);
        return;
    case SW_SHOWMAXIMIZED:
        gtk_window_maximize(win);
        gtk_window_present(win);
        return;
    case SW_RESTORE:
        if (isMaximized() && !isMinimized()) gtk_window_unmaximize(win);
        gtk_window_present(win);
        return;
    case SW_SHOWNA:
    case SW_SHOWNOACTIVATE:
        gtk_widget_set_visible(g.window, TRUE);
        break;
    default:
        if (g.firstShow && options_.maximized) gtk_window_maximize(win);
        gtk_window_present(win);
        break;
    }
    g.firstShow = false;
    if (g.area) gtk_widget_grab_focus(g.area);
    frameNow();
}

void Window::close() {
    auto& g = *gtk_;
    if (g.window && !g.destroyed) gtk_window_close(GTK_WINDOW(g.window));
}

void Window::applyTheme() {
    const bool light = gfx::Theme::get().isLight();
    if (GtkSettings* s = gtk_settings_get_default())
        g_object_set(s, "gtk-application-prefer-dark-theme", light ? FALSE : TRUE, nullptr);
    loadCss();
    noteChange(clientRect());
    scheduleLayout();
    invalidate();
}

// The window's style sheet (a provider for the display: every window's holds the same rules).
// - The window's own background (what shows while a resize waits for its frame) is the base surface.
// - "Köşe yuvarlaklığı" on a themeCorners window (class shadetube-corners): GTK's client-side window is rounded by the
//   CSS border-radius of window.csd and clips its content to it, so the value itself, in logical px, on all four
//   corners (GTK's own theme rounds only the top two, by 8 px); square where GTK's are too (maximized, full screen,
//   tiled, solid-csd: no compositor). The rules are ours (application priority), so they say the square states too.
void Window::loadCss() {
    auto& g = *gtk_;
    if (!g.css) return;
    const auto bg = gfx::colors().bgBase;
    char css[1024];
    std::snprintf(css, sizeof css,
                  "window.shadetube { background-color: rgb(%d,%d,%d); }\n"
                  "window.shadetube-corners.csd { border-radius: %dpx; }\n"
                  "window.shadetube-corners.csd.maximized, window.shadetube-corners.csd.fullscreen, "
                  "window.shadetube-corners.csd.tiled, window.shadetube-corners.csd.tiled-top, "
                  "window.shadetube-corners.csd.tiled-right, window.shadetube-corners.csd.tiled-bottom, "
                  "window.shadetube-corners.csd.tiled-left, window.shadetube-corners.solid-csd { border-radius: 0; }\n",
                  static_cast<int>(bg.r * 255), static_cast<int>(bg.g * 255), static_cast<int>(bg.b * 255),
                  gfx::Theme::get().cornerRadius());
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(g.css, css);
#else
    gtk_css_provider_load_from_data(g.css, css, -1);
#endif
}

void Window::applyCorners() {
    if (!themeCorners_) return;
    loadCss();
    invalidate();
}

void Window::cornersChanged() {
    for (Window* w : allWindows()) w->applyCorners();
}

// No system backdrop on Linux (Mica is Windows 11's): the setting is offered only on Windows.
Window::BackdropAvailability Window::backdropAvailability() { return BackdropAvailability::NeedsWindows11; }

void Window::setBackdrop(bool on) {
    backdropWanted_ = on;
    updateBackdrop();
}

bool Window::backdropLive() const { return false; }

void Window::updateBackdrop() { backdropOn_ = false; }

bool Window::isShown() const {
    const auto& g = *gtk_;
    return g.window && !g.destroyed && gtk_widget_get_visible(g.window) && !isMinimized();
}

bool Window::needsFrame() const {
    if (!isShown() || cloaked_) return false;
    const double now = frame::realNow();
    // A draw is queued: GTK's frame clock paints it at the next refresh (looked at again if none came for a while).
    if (gtk_->drawQueued && now - gtk_->queuedAt < 500) return false;
    if (now < retryAt_) return false;
    return dirty_ || animating_ || now >= wakeAt_ || now >= areaWakeAt_;
}

double Window::nextWakeMs() const {
    if (!isShown() || cloaked_) return 1e300;
    const double now = frame::realNow();
    if (gtk_->drawQueued) return gtk_->queuedAt + 500;
    if (now < retryAt_) return retryAt_;
    return std::min(wakeAt_, areaWakeAt_);
}

bool Window::isMaximized() const {
    const auto& g = *gtk_;
    return g.window && gtk_window_is_maximized(GTK_WINDOW(g.window));
}

bool Window::isMinimized() const { return (gtk_->state & GDK_TOPLEVEL_STATE_MINIMIZED) != 0; }

void Window::minimize() {
    if (gtk_->window) gtk_window_minimize(GTK_WINDOW(gtk_->window));
}

void Window::toggleMaximize() {
    auto& g = *gtk_;
    if (!g.window) return;
    if (isMaximized()) gtk_window_unmaximize(GTK_WINDOW(g.window));
    else gtk_window_maximize(GTK_WINDOW(g.window));
}

void Window::setFullscreen(bool on) {
    auto& g = *gtk_;
    if (on == fullscreen_ || !g.window) return;
    fullscreen_ = on;
    if (on) gtk_window_fullscreen(GTK_WINDOW(g.window));
    else gtk_window_unfullscreen(GTK_WINDOW(g.window));
    ST_LOG_INFO("ui", "window {} full screen", on ? "enters" : "leaves");
    invalidate();
}

// GTK rounds a client-side window (window.csd's border-radius: ours on a themeCorners window, loadCss; else GTK's own
// theme's, 8px 8px 0 0, which a desktop theme may change) and clips the content to it; the window's style classes say
// when it is square: maximized, full screen, tiled, or solid-csd (no compositor: no rounding, no shadow).
float Window::cornerRadius() const {
    const auto& g = *gtk_;
    if (!g.window || fullscreen_ || isMaximized() || !gtk_widget_has_css_class(g.window, "csd")) return 0.f;
    for (const char* square :
         {"solid-csd", "maximized", "fullscreen", "tiled", "tiled-top", "tiled-right", "tiled-bottom", "tiled-left"})
        if (gtk_widget_has_css_class(g.window, square)) return 0.f;
    return (themeCorners_ ? static_cast<float>(gfx::Theme::get().cornerRadius()) : 8.f) / zoom_;
}

// Animation time of the frame about to be drawn: when GTK's frame clock expects it on screen (its refresh grid), so a
// glide advances by the same amount per refresh; the plain clock outside a frame clock tick.
double Window::frameTime() {
    const double now = frame::realNow();
    auto& g = *gtk_;
    GdkFrameClock* clock = g.area ? gtk_widget_get_frame_clock(g.area) : nullptr;
    if (!clock) return lastFrameAt_ = now;
    gint64 interval = 0, presentation = 0;
    gdk_frame_clock_get_refresh_info(clock, gdk_frame_clock_get_frame_time(clock), &interval, &presentation);
    const double period = static_cast<double>(interval) / 1000.0;
    if (period < 2 || period > 60) return lastFrameAt_ = now;
    period_ = period;
    double t = presentation > 0 ? static_cast<double>(presentation) / 1000.0 : now;
    if (t < now || t > now + 3 * period) t = now;
    if (t < lastFrameAt_ + period * 0.5) t = std::min(lastFrameAt_ + period, t + period);
    return lastFrameAt_ = t;
}

void Window::render() {
    graveyard_.clear();
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    auto& g = *gtk_;
    if (!g.area || !isShown()) return;
    g.drawQueued = true;
    g.queuedAt = frame::realNow();
    gtk_widget_queue_draw(g.area);
}

void Window::paintNow() {
    graveyard_.clear();
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    try {
        paintFrame();
        if (failedFrames_ > 0) ST_LOG_INFO("ui", "frames drawn again after {} failed", failedFrames_);
        failedFrames_ = 0;
        retryAt_ = 0;
    } catch (const std::exception& e) {
        ++failedFrames_;
        const double delay = std::min(2000.0, 50.0 * static_cast<double>(1 << std::min(failedFrames_ - 1, 6)));
        retryAt_ = frame::realNow() + delay;
        dirty_ = true;
        if (failedFrames_ <= 3 || failedFrames_ % 50 == 0)
            ST_LOG_ERROR("ui", "frame failed ({} in a row, next try in {:.0f} ms): {}", failedFrames_, delay, e.what());
    }
}

void Window::paintFrame() {
    auto& g = *gtk_;
    const bool partialWanted = std::exchange(g.partialWanted, false);
    frame::begin(frameTime());
    const double dueWake = wakeAt_, dueAreaWake = areaWakeAt_;
    const std::vector<Rect> dueAreas = wakeAreas_;
    if (frame::realNow() >= wakeAt_) wakeAt_ = 1e300;
    if (frame::realNow() >= areaWakeAt_) {
        areaWakeAt_ = 1e300;
        wakeAreas_.clear();
    }
    runLayout();
    const int pw = std::max(1, static_cast<int>(std::lround(widthDip_ * scale_)));
    const int ph = std::max(1, static_cast<int>(std::lround(heightDip_ * scale_)));
    // A partial frame: only the areas asked through invalidateAfterShown(ms, area) changed since the last frame (no
    // overlay, whose acrylic shows what is below it). Device pixels, grown to whole ones plus a margin for antialiasing.
    bool partial = false;
    std::vector<Rect> areas;   // this frame's (device pixels, whole numbers)
    if (partialWanted && !dueAreas.empty() && !dirty_ && !layoutDirty_ && overlays_.empty() && exiting_.empty() &&
        g.image && g.spare && g.imageW == pw && g.imageH == ph && cairo_image_surface_get_width(g.spare) == pw &&
        cairo_image_surface_get_height(g.spare) == ph) {
        for (const Rect& a : dueAreas) {
            const int x0 = std::clamp(static_cast<int>(std::floor((a.x - 2) * scale_)), 0, pw);
            const int y0 = std::clamp(static_cast<int>(std::floor((a.y - 2) * scale_)), 0, ph);
            const int x1 = std::clamp(static_cast<int>(std::ceil((a.right() + 2) * scale_)), 0, pw);
            const int y1 = std::clamp(static_cast<int>(std::ceil((a.bottom() + 2) * scale_)), 0, ph);
            if (x1 > x0 && y1 > y0)
                addDirtyArea(areas, {static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0),
                                     static_cast<float>(y1 - y0)});
        }
        partial = !areas.empty();
    }
    // Every frame paints into the image the frame before last was in (Gtk::spare). A partial one brings it up to date
    // first: the last frame's own areas painted again, or, after a whole frame, a copy of it. Each clip is painted on
    // its own (widgets outside it are skipped), so areas far apart cost what they cover, not their bounding box.
    std::vector<Rect> clips;
    if (partial) {
        if (g.lastFull) {
            cairo_surface_flush(g.image);
            cairo_surface_flush(g.spare);
            const int stride = cairo_image_surface_get_stride(g.image);
            if (stride == cairo_image_surface_get_stride(g.spare)) {
                std::memcpy(cairo_image_surface_get_data(g.spare), cairo_image_surface_get_data(g.image),
                            static_cast<size_t>(stride) * ph);
                cairo_surface_mark_dirty(g.spare);
                clips = areas;
            } else {
                partial = false;
            }
        } else {
            clips = areas;
            for (const Rect& a : g.lastAreas) addDirtyArea(clips, a);
        }
    }
    std::swap(g.image, g.spare);
    if (!g.image || cairo_image_surface_get_width(g.image) != pw || cairo_image_surface_get_height(g.image) != ph) {
        partial = false;
        if (g.image) cairo_surface_destroy(g.image);
        g.image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
        if (cairo_surface_status(g.image) != CAIRO_STATUS_SUCCESS) {
            cairo_surface_destroy(g.image);
            g.image = nullptr;
            g.imageW = g.imageH = 0;
            g.lastFull = true;
            wakeAt_ = std::min(wakeAt_, dueWake);
            areaWakeAt_ = std::min(areaWakeAt_, dueAreaWake);
            throw std::runtime_error("frame image could not be created");
        }
    }
    g.imageW = pw;
    g.imageH = ph;
    // Until it is painted, the frame's image counts as changed everywhere (a failed frame is painted whole again).
    g.lastFull = true;
    gfx::ImageCache::get().beginFrame();
    const bool accentAnimating = gfx::Theme::get().tick(frame::now());
    cairo_t* cr = cairo_create(g.image);
    if (!partial) clips.assign(1, Rect{0, 0, static_cast<float>(pw), static_cast<float>(ph)});
    for (const Rect& clip : clips) {
        if (partial) {
            cairo_save(cr);
            cairo_rectangle(cr, clip.x, clip.y, clip.w, clip.h);
            cairo_clip(cr);
        }
        {
            Canvas c(cr, scale_, {pw / scale_, ph / scale_});
            c.setTranslucent(false);
            if (partial) c.pushClip({clip.x / scale_, clip.y / scale_, clip.w / scale_, clip.h / scale_});   // widgets outside are skipped
            c.clear(c.surface());
            paintLayers(c);
            paintFocusRing(c);
            paintTooltip(c);
            if (partial) c.popClip();
        }
        if (partial) cairo_restore(cr);
    }
    const cairo_status_t status = cairo_status(cr);
    cairo_destroy(cr);
    cairo_surface_flush(g.image);
    if (status == CAIRO_STATUS_SUCCESS) {
        g.lastFull = !partial;
        g.lastAreas = partial ? std::move(areas) : std::vector<Rect>{};
        if (partial) {
            ++g.stats.partial;
            g.stats.clips += static_cast<int>(clips.size());
        }
    }
    const bool more = frame::consumeRequest() || accentAnimating;
    dirty_ = false;
    animating_ = more;
    if (layoutDirty_) dirty_ = true;
    if (status != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(status));
}

bool Window::renderToPng(const std::wstring& path) {
    const float s = scale();
    const int w = static_cast<int>(widthDip_ * s), h = static_cast<int>(heightDip_ * s);
    ST_LOG_INFO("ui", "renderToPng {}x{} px", w, h);
    if (w <= 0 || h <= 0) return false;
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        ST_LOG_ERROR("ui", "renderToPng: target surface");
        return false;
    }
    frame::begin();
    runLayout();
    cairo_t* cr = cairo_create(surface);
    {
        Canvas c(cr, s, {w / s, h / s});
        c.setTranslucent(false);
        c.clear(c.surface());
        paintLayers(c);
        paintFocusRing(c);
        paintTooltip(c);
    }
    const bool drawn = cairo_status(cr) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    bool ok = false;
    if (drawn) {
        gfx::Pixels px;
        px.width = w;
        px.height = h;
        px.stride = w * 4;
        px.bgra.resize(static_cast<size_t>(w) * h * 4);
        const uint8_t* src = cairo_image_surface_get_data(surface);
        const int stride = cairo_image_surface_get_stride(surface);
        for (int y = 0; y < h; ++y)
            std::copy_n(src + static_cast<size_t>(y) * stride, static_cast<size_t>(w) * 4,
                        px.bgra.data() + static_cast<size_t>(y) * px.stride);
        ok = gfx::savePng(px, path);
    }
    cairo_surface_destroy(surface);
    if (!ok) ST_LOG_ERROR("ui", "renderToPng: {}", drawn ? "PNG write failed" : "drawing failed");
    return ok;
}

float Window::dpiScale() const {
    return gtk_->window ? static_cast<float>(WindowGtkAccess::surfaceScale(*this)) : 1.f;
}

void Window::setZoom(float zoom) {
    zoom = std::clamp(zoom, 0.5f, 3.f);
    if (zoom == zoom_) return;
    zoom_ = zoom;
    gfx::Icons::clear();
    tipWidget_ = nullptr;
    tipText_.clear();
    tip_.shown = false;
    auto& g = *gtk_;
    if (g.area && options_.resizable)
        gtk_widget_set_size_request(g.area, static_cast<int>(options_.minWidth * zoom_),
                                    static_cast<int>(options_.minHeight * zoom_));
    resized();
    invalidate();
}

void Window::simulateKey(const KeyEvent& e) {
    const GdkModifierType saved = g_mods;
    g_mods = static_cast<GdkModifierType>((g_mods & ~(GDK_CONTROL_MASK | GDK_SHIFT_MASK | GDK_ALT_MASK)) |
                                          (e.ctrl ? GDK_CONTROL_MASK : 0) | (e.shift ? GDK_SHIFT_MASK : 0) |
                                          (e.alt ? GDK_ALT_MASK : 0));
    bool handled = false;
    try {
        handled = dispatchKey(e);
        uint32_t ch = 0;
        if (handled) ch = 0;
        else if (e.vk == VK_BACK) ch = e.ctrl ? 127 : 8;
        else if (e.vk == VK_RETURN) ch = 13;
        else if (e.vk == VK_ESCAPE) ch = 27;
        else if (e.ctrl && !e.alt && e.vk >= 'A' && e.vk <= 'Z') ch = e.vk - 'A' + 1;
        else if (e.ch >= 32 && e.ch != 127 && !e.ctrl && !e.alt) ch = e.ch;
        if (ch) WindowGtkAccess::typeChar(*this, ch);
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "key handler failed: {}", ex.what());
    }
    g_mods = saved;
    invalidate();
}

void Window::simulateWheel(Point windowPos, float dy, float dx) {
    try {
        WindowGtkAccess::wheel(*this, windowPos, dy, dx, 0);
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "wheel handler failed: {}", ex.what());
    }
}

void Window::simulateText(std::wstring_view text) {
    try {
        for (const wchar_t ch : text) WindowGtkAccess::typeChar(*this, static_cast<uint32_t>(ch));
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
    }
    invalidate();
}

void Window::resizeClient(float widthDip, float heightDip) {
    auto& g = *gtk_;
    if (!g.window) return;
    const int lw = std::max(1, static_cast<int>(std::lround(widthDip * zoom_)));
    const int lh = std::max(1, static_cast<int>(std::lround(heightDip * zoom_)));
    if (!options_.resizable && g.area) gtk_widget_set_size_request(g.area, lw, lh);
    gtk_window_set_default_size(GTK_WINDOW(g.window), lw, lh);
}

void Window::resized() {
    auto& g = *gtk_;
    if (g.area && gtk_widget_get_width(g.area) > 0) {
        const double ss = WindowGtkAccess::surfaceScale(*this);
        const int lw = gtk_widget_get_width(g.area), lh = gtk_widget_get_height(g.area);
        scale_ = static_cast<float>(ss) * zoom_;
        widthDip_ = lw / zoom_;
        heightDip_ = lh / zoom_;
        ST_LOG_DEBUG("ui", "resized: {}x{} logical px @ scale {}", lw, lh, ss);
    } else if (!g.window) {
        scale_ = zoom_;
        widthDip_ = options_.width / zoom_;
        heightDip_ = options_.height / zoom_;
    }
    noteChange(clientRect());
    scheduleLayout();
}

void Window::refreshHover() {
    auto& g = *gtk_;
    if (!g.pointerInside || g.hoverIdle) return;
    g.hoverIdle = g_idle_add(&WindowGtkAccess::hoverIdle, this);
}

MouseEvent Window::makeEvent(Widget* target, Point windowPos, MouseButton b, uintptr_t keys) const {
    MouseEvent e;
    e.windowPos = windowPos;
    e.pos = target ? target->fromWindow(windowPos) : windowPos;
    e.button = b;
    e.ctrl = (keys & kMkControl) != 0;
    e.shift = (keys & kMkShift) != 0;
    e.alt = (g_mods & GDK_ALT_MASK) != 0;
    return e;
}

// The implicit grab of the press ends with its release; giving the "capture" up early is WM_CAPTURECHANGED.
void Window::releaseMouseCapture() {
    if (gtk_->captured) WindowGtkAccess::captureLost(*this);
}

void Window::startHoldTimer(double ms) {
    auto& g = *gtk_;
    if (g.holdTimer) g_source_remove(g.holdTimer);
    g.holdTimer = g_timeout_add(static_cast<guint>(std::max(1.0, ms)), &WindowGtkAccess::holdFired, this);
}

void Window::stopHoldTimer() {
    auto& g = *gtk_;
    if (g.holdTimer) g_source_remove(g.holdTimer);
    g.holdTimer = 0;
}

namespace sys {

bool keyDown(UINT vk) {
    switch (vk) {
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return (g_mods & GDK_CONTROL_MASK) != 0;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return (g_mods & GDK_SHIFT_MASK) != 0;
    case VK_MENU: case VK_LMENU: case VK_RMENU: return (g_mods & GDK_ALT_MASK) != 0;
    case VK_LWIN: case VK_RWIN: return (g_mods & GDK_SUPER_MASK) != 0;
    case VK_LBUTTON: return (g_buttons & (1u << 1)) != 0;
    case VK_MBUTTON: return (g_buttons & (1u << 2)) != 0;
    case VK_RBUTTON: return (g_buttons & (1u << 3)) != 0;
    case VK_XBUTTON1: return (g_buttons & (1u << 8)) != 0;
    case VK_XBUTTON2: return (g_buttons & (1u << 9)) != 0;
    default: return false;
    }
}

wchar_t keyChar(UINT vk, bool shift) {
    if (!shift && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))) return static_cast<wchar_t>(vk);
    // The key's X keycode (evdev code + 8): vkFor's positions backwards.
    guint keycode = 0;
    switch (vk) {
    case VK_OEM_MINUS: keycode = 20; break;
    case VK_OEM_PLUS: keycode = 21; break;
    case VK_OEM_4: keycode = 34; break;
    case VK_OEM_6: keycode = 35; break;
    case VK_OEM_1: keycode = 47; break;
    case VK_OEM_7: keycode = 48; break;
    case VK_OEM_3: keycode = 49; break;
    case VK_OEM_5: keycode = 51; break;
    case VK_OEM_COMMA: keycode = 59; break;
    case VK_OEM_PERIOD: keycode = 60; break;
    case VK_OEM_2: keycode = 61; break;
    case VK_OEM_102: keycode = 94; break;
    default: {
        static const char kRow1[] = "QWERTYUIOP", kRow2[] = "ASDFGHJKL", kRow3[] = "ZXCVBNM", kDigits[] = "1234567890";
        for (guint i = 0; i < 10; ++i)
            if (vk == static_cast<UINT>(kDigits[i])) keycode = 10 + i;
        for (guint i = 0; i < 10 && !keycode; ++i)
            if (vk == static_cast<UINT>(kRow1[i])) keycode = 24 + i;
        for (guint i = 0; i < 9 && !keycode; ++i)
            if (vk == static_cast<UINT>(kRow2[i])) keycode = 38 + i;
        for (guint i = 0; i < 7 && !keycode; ++i)
            if (vk == static_cast<UINT>(kRow3[i])) keycode = 52 + i;
        break;
    }
    }
    GdkDisplay* display = gtkReady() ? gdk_display_get_default() : nullptr;
    if (!keycode || !display) return 0;
    guint kv = 0;
    if (!gdk_display_translate_key(display, keycode, shift ? GDK_SHIFT_MASK : static_cast<GdkModifierType>(0),
                                   static_cast<int>(g_layout), &kv, nullptr, nullptr, nullptr))
        return 0;
    const gunichar u = gdk_keyval_to_unicode(kv);   // 0 for a dead key
    return u > L' ' ? static_cast<wchar_t>(u) : 0;
}

} // namespace sys

} // namespace st::ui
