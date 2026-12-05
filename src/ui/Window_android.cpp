#include "ui/AndroidWindow.h"
#include "ui/Window.h"

// ui::Window on Android: frames are drawn by Skia on the GPU (gfx/Canvas_skia.cpp, on the activity's SurfaceView
// through EGL / OpenGL ES) into a render target kept between frames, so a frame of nothing but invalidateAfterShown
// areas repaints only those; a blit shows it. cairo on the CPU cost most of a phone's core for the playing wave alone.
// Where EGL does not start, Skia draws on the CPU into the window's own image, copied onto the surface (RGBA: the copy
// swaps red and blue). The widgets, layout and painting are the same code as everywhere (Window.cpp).
//
// - One surface (ui/AndroidWindow.h): the first shown window draws on it, full screen inside the system bars (the
//   activity pads the SurfaceView by the bars' insets). One DIP is one Android dp (DisplayMetrics.density).
// - Frames on demand: the same GLib frame pump as on Linux renders a window that needsFrame() before the loop sleeps;
//   eglSwapBuffers (the fallback: ANativeWindow_unlockAndPost) paces frames to the display.
// - Touch is turned into the mouse input the widgets know:
//     tap                      left press + release where the finger was, both on the lift (two quick taps: a double
//                              click)
//     drag, mostly vertical    scrolling: wheel deltas in DIPs (ScrollView: notchDip 120 per notch) that follow the
//                              finger, then a fling that slows down after release; no press at all
//     drag, mostly horizontal  a horizontal scroller under the finger takes it as horizontal wheel deltas; otherwise
//                              a left press where the finger came down, then the drag (sliders, the seek bar)
//     long press               a right click (the context menu), with a haptic tick
//   The left press waits until the gesture is known: the widgets act on mouse down, as a desktop's do, and a finger
//   that comes down to scroll must not play a row or flip a switch. ponytail: no pressed look while the finger rests.
//   There is no hover: the hovered widget is cleared after every touch.
// - Keys of a hardware keyboard arrive as Android key codes (mapped to Windows' virtual-key codes, as Window_gtk.cpp
//   maps GDK's); the soft keyboard's text arrives as committed text. The soft keyboard is shown while a text field has
//   the focus (a widget with a caret).

#include "core/Android.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Bitmap.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Acrylic.h"
#include "ui/Anim.h"
#include "ui/Layout.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkSurface.h"
#include "include/gpu/ganesh/GrBackendSurface.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/gl/GrGLBackendSurface.h"
#include "include/gpu/ganesh/gl/GrGLDirectContext.h"
#include "include/gpu/ganesh/gl/GrGLInterface.h"
#include <android/native_window.h>
#include <cairo.h>
#include <glib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace st::ui {

namespace {

constexpr uintptr_t kMkShift = 0x0004, kMkControl = 0x0008;   // MK_SHIFT / MK_CONTROL (winuser.h)
constexpr float kNotchDip = 120;        // DIPs one wheel notch scrolls (ScrollView::notchDip)
constexpr float kSlopDip = 8;           // a finger that moved less is still a tap
constexpr double kLongPressMs = 450;
constexpr double kDoubleTapMs = 300;
constexpr float kDoubleTapDip = 24;
constexpr double kFlingDecayMs = 325;   // velocity e-folding time of a fling
constexpr float kFlingMin = 0.05f;      // DIP/ms: slower releases don't fling, slower flings stop

// Android's MotionEvent actions and KeyEvent meta bits.
constexpr int kActionDown = 0, kActionUp = 1, kActionMove = 2, kActionCancel = 3;
constexpr int kMetaShift = 0x1, kMetaAlt = 0x2, kMetaCtrl = 0x1000;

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

// The surface and the window drawing on it (UI thread).
ANativeWindow* g_surface = nullptr;
int g_surfW = 0, g_surfH = 0;
bool g_foreground = true;
Window* g_bound = nullptr;

// ---- OpenGL ES (UI thread): Skia draws the frames on the GPU (gfx/Canvas_skia.cpp) straight into the window's buffer.
// A buffer comes back with what it showed `age` frames ago (EGL_KHR_partial_update), so a frame repaints only what
// changed since then (a frame of nothing but invalidateAfterShown areas: those, plus the ones of the frames this buffer
// missed) and names it as the damage: the driver loads only those tiles, the compositor updates only those pixels.
namespace gl {

EGLDisplay g_display = EGL_NO_DISPLAY;
EGLConfig g_config = nullptr;
EGLContext g_context = EGL_NO_CONTEXT;
EGLSurface g_eglSurface = EGL_NO_SURFACE;
ANativeWindow* g_window = nullptr;   // the surface g_eglSurface draws on
bool g_failed = false;               // no GPU drawing here: Skia on the CPU and a copy instead (for this process)
sk_sp<GrDirectContext> g_gr;
sk_sp<SkSurface> g_target;           // the window's buffer (framebuffer 0) as Skia's surface
PFNEGLSETDAMAGEREGIONKHRPROC g_setDamage = nullptr;
PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC g_swapWithDamage = nullptr;
std::vector<EGLint> g_damage;        // this frame's damage (x, y, w, h from the bottom left); empty: all of it

void releaseSurface() {
    if (g_eglSurface == EGL_NO_SURFACE) return;
    g_target.reset();
    eglMakeCurrent(g_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(g_display, g_eglSurface);
    g_eglSurface = EGL_NO_SURFACE;
    g_window = nullptr;
}

void fail(const char* what) {
    ST_LOG_WARN("ui", "{} ({:#x}): frames are drawn by the CPU", what, eglGetError());
    releaseSurface();
    g_gr.reset();
    g_failed = true;
}

// The context current on `window`, Skia's GPU context on it. False: no GPU drawing (the CPU path).
bool begin(ANativeWindow* window) {
    if (g_failed || !window) return false;
    if (g_context == EGL_NO_CONTEXT) {
        g_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8,
                                EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_STENCIL_SIZE, 8, EGL_NONE};
        EGLint n = 0;
        const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        if (g_display == EGL_NO_DISPLAY || !eglInitialize(g_display, nullptr, nullptr) ||
            !eglChooseConfig(g_display, attrs, &g_config, 1, &n) || n < 1 ||
            (g_context = eglCreateContext(g_display, g_config, EGL_NO_CONTEXT, ctxAttrs)) == EGL_NO_CONTEXT) {
            fail("EGL did not start");
            return false;
        }
        const char* ext = eglQueryString(g_display, EGL_EXTENSIONS);
        if (ext && std::strstr(ext, "EGL_KHR_partial_update"))
            g_setDamage = reinterpret_cast<PFNEGLSETDAMAGEREGIONKHRPROC>(eglGetProcAddress("eglSetDamageRegionKHR"));
        if (ext && std::strstr(ext, "EGL_KHR_swap_buffers_with_damage"))
            g_swapWithDamage = reinterpret_cast<PFNEGLSWAPBUFFERSWITHDAMAGEKHRPROC>(eglGetProcAddress("eglSwapBuffersWithDamageKHR"));
    }
    if (g_window != window) {
        releaseSurface();
        g_eglSurface = eglCreateWindowSurface(g_display, g_config, window, nullptr);
        if (g_eglSurface == EGL_NO_SURFACE) {
            fail("EGL surface");
            return false;
        }
        g_window = window;
    }
    if (eglGetCurrentSurface(EGL_DRAW) != g_eglSurface &&
        !eglMakeCurrent(g_display, g_eglSurface, g_eglSurface, g_context)) {
        fail("eglMakeCurrent");
        return false;
    }
    eglSwapInterval(g_display, 1);
    if (!g_gr) {
        g_gr = GrDirectContexts::MakeGL(GrGLMakeNativeInterface());
        if (!g_gr) {
            fail("Skia's GPU context");
            return false;
        }
        g_gr->setResourceCacheLimit(96u << 20);   // covers, glyphs, layers
    }
    return true;
}

// How many frames ago the buffer about to be drawn showed (0: unknown, all of it to paint).
int age() {
    EGLint a = 0;
    const bool q = g_setDamage && eglQuerySurface(g_display, g_eglSurface, EGL_BUFFER_AGE_KHR, &a);
    if (!q) return 0;
    return a;
}

// The window's buffer as Skia's canvas.
SkCanvas* frame(int w, int h) {   // the surface's size (setSurface's)
    if (!g_target || g_target->width() != w || g_target->height() != h) {
        GrGLFramebufferInfo fb{0, GL_RGBA8};
        g_target = SkSurfaces::WrapBackendRenderTarget(g_gr.get(), GrBackendRenderTargets::MakeGL(w, h, 0, 8, fb),
                                                       kBottomLeft_GrSurfaceOrigin, kRGBA_8888_SkColorType, nullptr, nullptr);
        if (!g_target) {
            fail("the window's render target");
            return nullptr;
        }
    }
    return g_target->getCanvas();
}

// What this frame paints (device pixels from the top left; empty: all of it): set before drawing, given at the swap.
void damage(const std::vector<Rect>& areas) {
    g_damage.clear();
    if (areas.empty() || !g_target) return;
    const int h = g_target->height();
    for (const Rect& a : areas) {
        g_damage.insert(g_damage.end(), {static_cast<EGLint>(a.x), static_cast<EGLint>(h - a.bottom()),
                                         static_cast<EGLint>(a.w), static_cast<EGLint>(a.h)});
    }
    if (g_setDamage) g_setDamage(g_display, g_eglSurface, g_damage.data(), static_cast<EGLint>(g_damage.size() / 4));
}

// Draws what the frame recorded and swaps (paced by the display).
void show() {
    if (!g_target || g_eglSurface == EGL_NO_SURFACE) return;
    g_gr->flushAndSubmit(g_target.get(), GrSyncCpu::kNo);
    const bool ok = g_swapWithDamage && !g_damage.empty()
                        ? g_swapWithDamage(g_display, g_eglSurface, g_damage.data(), static_cast<EGLint>(g_damage.size() / 4))
                        : eglSwapBuffers(g_display, g_eglSurface);
    if (!ok) {
        ST_LOG_WARN("ui", "eglSwapBuffers ({:#x}): the surface again next frame", eglGetError());
        releaseSurface();
    }
}

} // namespace gl

int g_meta = 0;            // the meta state of the latest key event (sys::keyDown)
bool g_fingerDown = false; // VK_LBUTTON

uintptr_t keysFor(int meta) {
    uintptr_t k = 0;
    if (meta & kMetaShift) k |= kMkShift;
    if (meta & kMetaCtrl) k |= kMkControl;
    return k;
}

UINT vkFor(int keyCode) {
    if (keyCode >= 29 && keyCode <= 54) return 'A' + (keyCode - 29);          // KEYCODE_A..Z
    if (keyCode >= 7 && keyCode <= 16) return '0' + (keyCode - 7);            // KEYCODE_0..9
    if (keyCode >= 131 && keyCode <= 142) return VK_F1 + (keyCode - 131);     // KEYCODE_F1..F12
    if (keyCode >= 144 && keyCode <= 153) return VK_NUMPAD0 + (keyCode - 144);
    switch (keyCode) {
    case 67: return VK_BACK;           // DEL
    case 112: return VK_DELETE;        // FORWARD_DEL
    case 66: case 160: return VK_RETURN;
    case 61: return VK_TAB;
    case 111: return VK_ESCAPE;
    case 62: return VK_SPACE;
    case 19: return VK_UP;
    case 20: return VK_DOWN;
    case 21: return VK_LEFT;
    case 22: return VK_RIGHT;
    case 122: return VK_HOME;
    case 123: return VK_END;
    case 92: return VK_PRIOR;
    case 93: return VK_NEXT;
    case 124: return VK_INSERT;
    case 59: case 60: return VK_SHIFT;
    case 113: case 114: return VK_CONTROL;
    case 57: case 58: return VK_MENU;
    case 85: return VK_MEDIA_PLAY_PAUSE;
    case 126: case 127: return VK_MEDIA_PLAY_PAUSE;   // MEDIA_PLAY / MEDIA_PAUSE
    case 87: return VK_MEDIA_NEXT_TRACK;
    case 88: return VK_MEDIA_PREV_TRACK;
    case 86: return VK_MEDIA_STOP;
    case 69: return VK_OEM_MINUS;
    case 70: return VK_OEM_PLUS;
    case 55: return VK_OEM_COMMA;
    case 56: return VK_OEM_PERIOD;
    case 76: return VK_OEM_2;
    case 74: return VK_OEM_1;
    case 75: return VK_OEM_7;
    case 68: return VK_OEM_3;
    case 71: return VK_OEM_4;
    case 72: return VK_OEM_6;
    case 73: return VK_OEM_5;
    default: return 0;
    }
}

} // namespace

// ---- the Android side of a Window (Window.h names it Gtk: the platform half) -------------------------------------------

struct Window::Gtk {
    bool gpu = false;                   // the last frame was drawn on the GPU (gl::g_target), not into `image`
    std::deque<std::vector<Rect>> painted;   // GPU: what the last frames painted, newest first (empty: all of it)
    cairo_surface_t* image = nullptr;   // without the GPU: the last frame, device pixels
    sk_sp<SkSurface> raster;            // Skia on the CPU, drawing into `image`
    int imageW = 0, imageH = 0;         // the last frame's size (0: none to draw only some areas over)
    bool shown = false;
    guint holdTimer = 0;
    std::set<UINT> keysDown;            // for KeyEvent::repeat
    bool keyboardShown = false;
    bool revealFocus = false;
    bool partial = false;   // the last frame painted only `clips` (device pixels; `areas`: their bounds)
    Rect areas{};
    std::vector<Rect> clips;   // the keyboard resized the window: the focused field back in view after the layout
    // Touch (see the top of the file).
    enum class Touch { None, Pending, Drag, Scroll, HScroll, LongPressed } touch = Touch::None;
    Point down{}, last{};
    guint longPress = 0;
    struct Sample {
        double t;
        Point p;
    };
    std::deque<Sample> samples;         // the last ~100 ms of a scroll (its release velocity)
    guint fling = 0;
    Point flingAt{};
    float vx = 0, vy = 0;               // DIP/ms
    double flingLast = 0;
    double lastTapAt = -1e9;
    Point lastTap{};
};

struct WindowGtkAccess {
    using Gtk = Window::Gtk;

    static void captureLost(Window& w) {
        if (w.hold_.state() != HoldGesture::State::Idle) {
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        if (w.capture_) {
            w.capture_->pressed_ = false;
            w.capture_ = nullptr;
            w.invalidate();
        }
    }

    // WM_xBUTTONDOWN at window point p (DIPs).
    static void press(Window& w, Point p, MouseButton b, int clicks) {
        w.setOccluded(false);
        Widget* hit = w.hitTest(p);
        w.updateHover(hit);
        w.tipWidget_ = nullptr;
        w.focusVisible_ = false;
        w.navStart_ = hit;
        w.lost_ = {};
        if (w.focus_ && hit != w.focus_) w.setFocus(nullptr);
        for (Widget* t = hit; t; t = t->parent_) {
            if (!t->enabled_) continue;
            MouseEvent e = w.makeEvent(t, p, b, keysFor(g_meta));
            e.clicks = clicks;
            w.pressing_ = t;
            const bool took = t->onMouseDown(e);
            const bool gone = !w.pressing_;
            w.pressing_ = nullptr;
            if (gone) break;
            if (took) {
                w.capture_ = t;
                t->pressed_ = true;
                if (t->focusable && t->window() == &w) w.setFocus(t);
                break;
            }
        }
        w.invalidate();
    }

    static void release(Window& w, Point p, MouseButton b) {
        if (Widget* t = w.capture_) {
            w.capture_ = nullptr;
            t->pressed_ = false;
            t->onMouseUp(w.makeEvent(t, p, b, keysFor(g_meta)));
        }
        w.updateHover(nullptr);   // no hover on a touch screen
        w.invalidate();
    }

    static void move(Window& w, Point p) {
        if (w.capture_) {
            w.capture_->onMouseMove(w.makeEvent(w.capture_, p, MouseButton::Left, keysFor(g_meta)));
            Widget* hit = w.hitTest(p);
            if (w.capture_) w.capture_->hovered_ = (hit == w.capture_);
        }
        w.invalidate();
    }

    // A wheel turn at window point p for the widgets under it, innermost first. True = one took it.
    static bool wheel(Window& w, Point p, float wy, float wx, uintptr_t keys) {
        bool taken = false;
        for (Widget* t = w.hitTest(p); t; t = t->parent_) {
            if (t->enabled_ && t->onWheel(wy, wx, w.makeEvent(t, p, MouseButton::Middle, keys))) {
                taken = true;
                break;
            }
        }
        w.invalidate();
        return taken;
    }

    // WM_CHAR: a typed character for the focused widget of the focus scope.
    static void typeChar(Window& w, uint32_t ch) {
        Widget* f = w.inScope(w.focus_) && shown(w.focus_) ? w.focus_ : nullptr;
        if (!f) return;
        if (ch >= 32 || ch == 8 || ch == 13 || ch == 27 || ch == 1 || ch == 3 || ch == 22 || ch == 24 || ch == 26) {
            f->onChar(static_cast<wchar_t>(ch));
            w.invalidate();
        }
    }

    // The soft keyboard follows the focus: up while a text field (a widget with a caret) has it.
    static void syncKeyboard(Window& w) {
        auto& g = *w.gtk_;
        Rect r;
        const bool want = &w == g_bound && w.isShown() && w.focus_ && w.inScope(w.focus_) && shown(w.focus_) &&
                          w.focus_->caretRect(r);
        if (want == g.keyboardShown) return;
        g.keyboardShown = want;
        android::callVoid("showKeyboard", "(Z)V", static_cast<jboolean>(want));
    }

    // ---- touch

    static Point dip(const Window& w, float xPx, float yPx) { return {xPx / w.scale_, yPx / w.scale_}; }

    static void stopFling(Window& w) {
        auto& g = *w.gtk_;
        if (g.fling) g_source_remove(g.fling);
        g.fling = 0;
    }

    static void stopLongPress(Window& w) {
        auto& g = *w.gtk_;
        if (g.longPress) g_source_remove(g.longPress);
        g.longPress = 0;
    }

    static void touch(Window& w, int action, Point p) {
        auto& g = *w.gtk_;
        const double now = frame::realNow();
        switch (action) {
        case kActionDown: {
            const bool wasFlinging = g.fling != 0;
            stopFling(w);
            stopLongPress(w);
            g_fingerDown = true;
            g.down = g.last = p;
            g.samples.clear();
            g.samples.push_back({now, p});
            if (wasFlinging) {   // a touch that stops a fling is not a tap
                g.touch = Gtk::Touch::Scroll;
                return;
            }
            g.touch = Gtk::Touch::Pending;   // the left press waits for the gesture (the top of the file)
            g.longPress = g_timeout_add(static_cast<guint>(kLongPressMs), &WindowGtkAccess::longPressFired, &w);
            return;
        }
        case kActionMove: {
            if (g.touch == Gtk::Touch::Pending) {
                const float dx = p.x - g.down.x, dy = p.y - g.down.y;
                if (std::hypot(dx, dy) < kSlopDip) return;
                stopLongPress(w);
                g.lastTapAt = -1e9;
                if (std::abs(dy) >= std::abs(dx)) {
                    g.touch = Gtk::Touch::Scroll;
                } else if (wheel(w, g.down, 0, -dx / kNotchDip, 0)) {
                    g.touch = Gtk::Touch::HScroll;
                    g.last = p;
                    return;
                } else {
                    press(w, g.down, MouseButton::Left, 1);   // a slider / the seek bar: pressed where the finger came down
                    g.touch = Gtk::Touch::Drag;
                }
            }
            if (g.touch == Gtk::Touch::Scroll || g.touch == Gtk::Touch::HScroll) {
                const float dy = p.y - g.last.y, dx = p.x - g.last.x;
                if (g.touch == Gtk::Touch::Scroll && dy != 0) wheel(w, g.down, dy / kNotchDip, 0, 0);
                if (g.touch == Gtk::Touch::HScroll && dx != 0) wheel(w, g.down, 0, -dx / kNotchDip, 0);
                g.samples.push_back({now, p});
                while (g.samples.size() > 2 && now - g.samples.front().t > 100) g.samples.pop_front();
            } else if (g.touch == Gtk::Touch::Drag) {
                move(w, p);
            }
            g.last = p;
            return;
        }
        case kActionUp: {
            g_fingerDown = false;
            stopLongPress(w);
            const auto kind = g.touch;
            g.touch = Gtk::Touch::None;
            if (kind == Gtk::Touch::Pending) {   // a tap: the press now, where the finger came down
                const bool dbl = now - g.lastTapAt <= kDoubleTapMs && std::abs(g.down.x - g.lastTap.x) <= kDoubleTapDip &&
                                 std::abs(g.down.y - g.lastTap.y) <= kDoubleTapDip;
                press(w, g.down, MouseButton::Left, dbl ? 2 : 1);
                g.lastTapAt = dbl ? -1e9 : now;
                g.lastTap = g.down;
            }
            if (kind == Gtk::Touch::Pending || kind == Gtk::Touch::Drag) {
                release(w, kind == Gtk::Touch::Pending ? g.down : p, MouseButton::Left);
                w.updateHover(nullptr);   // no pointer stays behind a lifted finger
            } else if (kind == Gtk::Touch::Scroll || kind == Gtk::Touch::HScroll) {
                g.samples.push_back({now, p});
                const auto& a = g.samples.front();
                const double dt = now - a.t;
                if (dt > 5) {
                    g.vy = kind == Gtk::Touch::Scroll ? static_cast<float>((p.y - a.p.y) / dt) : 0.f;
                    g.vx = kind == Gtk::Touch::HScroll ? static_cast<float>((p.x - a.p.x) / dt) : 0.f;
                    if (std::abs(g.vy) >= kFlingMin || std::abs(g.vx) >= kFlingMin) {
                        g.flingAt = g.down;
                        g.flingLast = now;
                        g.fling = g_timeout_add(8, &WindowGtkAccess::flingTick, &w);
                    }
                }
                w.updateHover(nullptr);
            }
            syncKeyboard(w);
            return;
        }
        case kActionCancel:
        default:
            g_fingerDown = false;
            stopLongPress(w);
            g.touch = Gtk::Touch::None;
            captureLost(w);
            w.updateHover(nullptr);
            return;
        }
    }

    static gboolean longPressFired(gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        g.longPress = 0;
        if (g.touch != Gtk::Touch::Pending) return G_SOURCE_REMOVE;
        g.touch = Gtk::Touch::LongPressed;
        g.lastTapAt = -1e9;
        try {
            press(w, g.down, MouseButton::Right, 1);
            release(w, g.down, MouseButton::Right);
            android::callVoid("haptic", "()V");
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "long press handler failed: {}", e.what());
        }
        return G_SOURCE_REMOVE;
    }

    static gboolean flingTick(gpointer data) {
        auto& w = *static_cast<Window*>(data);
        auto& g = *w.gtk_;
        const double now = frame::realNow();
        const double dt = std::min(50.0, now - g.flingLast);
        g.flingLast = now;
        bool taken = false;
        try {
            if (g.vy != 0) taken = wheel(w, g.flingAt, static_cast<float>(g.vy * dt / kNotchDip), 0, 0);
            if (g.vx != 0) taken = wheel(w, g.flingAt, 0, static_cast<float>(-g.vx * dt / kNotchDip), 0);
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "fling handler failed: {}", e.what());
        }
        const float decay = static_cast<float>(std::exp(-dt / kFlingDecayMs));
        g.vy *= decay;
        g.vx *= decay;
        if (!taken || (std::abs(g.vy) < kFlingMin && std::abs(g.vx) < kFlingMin)) {
            g.fling = 0;
            return G_SOURCE_REMOVE;
        }
        return G_SOURCE_CONTINUE;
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

    // ---- keys

    static void key(Window& w, int keyCode, int unicodeChar, int meta, bool down) {
        auto& g = *w.gtk_;
        g_meta = meta;
        KeyEvent e;
        e.vk = vkFor(keyCode);
        e.ctrl = (meta & kMetaCtrl) != 0;
        e.shift = (meta & kMetaShift) != 0;
        e.alt = (meta & kMetaAlt) != 0;
        e.ch = static_cast<uint32_t>(unicodeChar);
        if (!down) {
            g.keysDown.erase(e.vk);
            if (e.vk == w.consumedVk_) w.consumedVk_ = 0;
            return;
        }
        e.repeat = e.vk && !g.keysDown.insert(e.vk).second;
        w.setOccluded(false);
        const bool activationKey = e.vk == VK_RETURN || e.vk == VK_SPACE;
        bool handled = false;
        if (e.repeat && activationKey && e.vk == w.consumedVk_) {
            handled = true;
        } else if (e.vk) {
            handled = w.dispatchKey(e);
            if (activationKey && !e.repeat) w.consumedVk_ = handled ? e.vk : 0;
        }
        w.invalidate();
        if (!handled) {
            uint32_t ctl = 0;
            if (e.vk == VK_BACK) ctl = e.ctrl ? 127 : 8;
            else if (e.vk == VK_RETURN) ctl = 13;
            else if (e.vk == VK_ESCAPE) ctl = 27;
            else if (e.ctrl && !e.alt && e.vk >= 'A' && e.vk <= 'Z') ctl = e.vk - 'A' + 1;
            if (ctl) typeChar(w, ctl);
            else if (e.ch >= 32 && e.ch != 127 && !e.ctrl && !e.alt) typeChar(w, e.ch);
        }
        syncKeyboard(w);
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

    // The surface's window: the bound one if it is still shown, else the first shown one.
    static void rebind() {
        Window* next = g_bound && g_bound->gtk_->shown ? g_bound : nullptr;
        for (Window* w : allWindows())
            if (!next && w->gtk_->shown) next = w;
        if (next == g_bound) return;
        if (g_bound && g_bound->gtk_->keyboardShown) {
            g_bound->gtk_->keyboardShown = false;
            android::callVoid("showKeyboard", "(Z)V", JNI_FALSE);
        }
        g_bound = next;
        if (g_bound) {
            g_bound->resized();
            g_bound->invalidate();
        }
    }

    static void surfaceChanged(Window& w) {
        w.resized();
        w.invalidate();
    }

    static void foreground(Window& w, bool on) {
        if (on) {
            w.gtk_->keyboardShown = false;   // the system hid it meanwhile
            syncKeyboard(w);
            w.invalidate();
        }
        if (w.onMinimizeChanged) w.onMinimizeChanged(!on);
    }

    static void back(Window& w) {
        if (!w.overlays_.empty()) {
            androidwin::key(111, 0, 0, true);   // Esc closes the topmost overlay
            androidwin::key(111, 0, 0, false);
        } else if (w.onNavButton) {
            w.onNavButton(MouseButton::Back);
        }
        w.invalidate();
    }

    // Shows the frame: the GPU's by a blit, else the image copied onto the surface (cairo's ARGB32, which is B, G, R,
    // A in memory, into RGBA_8888).
    static void present(Window& w) {
        auto& g = *w.gtk_;
        if (&w != g_bound || !g_surface) return;
        if (g.gpu) return gl::show();
        if (!g.image) return;
        ANativeWindow_Buffer buf{};
        // After a partial frame only its bounds: the surface keeps the rest of the last buffer (it may widen the
        // bounds, up to the whole buffer, when it cannot; the image has the whole frame either way).
        ARect dirty{0, 0, g.imageW, g.imageH};
        if (g.partial)
            dirty = {static_cast<int32_t>(g.areas.x), static_cast<int32_t>(g.areas.y), static_cast<int32_t>(g.areas.right()),
                     static_cast<int32_t>(g.areas.bottom())};
        if (ANativeWindow_lock(g_surface, &buf, &dirty) != 0) {
            ST_LOG_WARN("ui", "the surface could not be locked");
            return;
        }
        const int h = std::min(buf.height, g.imageH), wd = std::min(buf.width, g.imageW);
        const int x0 = std::clamp(dirty.left, 0, wd), x1 = std::clamp(dirty.right, x0, wd);
        const int y0 = std::clamp(dirty.top, 0, h), y1 = std::clamp(dirty.bottom, y0, h);
        const int srcStride = cairo_image_surface_get_stride(g.image);
        const auto* src = cairo_image_surface_get_data(g.image);
        auto* dst = static_cast<uint8_t*>(buf.bits);
        for (int y = y0; y < y1; ++y) {
            const auto* s = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * srcStride);
            auto* d = reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(y) * buf.stride * 4);
            for (int x = x0; x < x1; ++x) {
                const uint32_t v = s[x];
                d[x] = (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu);
            }
        }
        ANativeWindow_unlockAndPost(g_surface);
    }
};


// ---- the activity's events (ui/AndroidWindow.h) ------------------------------------------------------------------------

namespace androidwin {

void setSurface(ANativeWindow* surface, int widthPx, int heightPx) {
    if (gl::g_window && gl::g_window != surface) gl::releaseSurface();   // before the surface itself goes
    if (g_surface && g_surface != surface) ANativeWindow_release(g_surface);
    if (surface && surface != g_surface) ANativeWindow_acquire(surface);
    g_surface = surface;
    g_surfW = widthPx;
    g_surfH = heightPx;
    if (surface) ANativeWindow_setBuffersGeometry(surface, widthPx, heightPx, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM);
    ST_LOG_INFO("ui", "surface {}x{} px{}", widthPx, heightPx, surface ? "" : " (gone)");
    if (g_bound) WindowGtkAccess::surfaceChanged(*g_bound);
}

void setForeground(bool on) {
    g_foreground = on;
    if (g_bound) WindowGtkAccess::foreground(*g_bound, on);
}

void touch(int action, float xPx, float yPx) {
    if (!g_bound) return;
    try {
        WindowGtkAccess::touch(*g_bound, action, WindowGtkAccess::dip(*g_bound, xPx, yPx));
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "touch handler failed: {}", e.what());
    }
}

void key(int keyCode, int unicodeChar, int metaState, bool down) {
    if (!g_bound) return;
    try {
        WindowGtkAccess::key(*g_bound, keyCode, unicodeChar, metaState, down);
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "key handler failed: {}", e.what());
    }
}

void commitText(std::string_view utf8) {
    if (!g_bound) return;
    try {
        for (const wchar_t ch : toWide(std::string(utf8))) {
            if (ch == L'\n') WindowGtkAccess::key(*g_bound, 66, 0, 0, true), WindowGtkAccess::key(*g_bound, 66, 0, 0, false);
            else WindowGtkAccess::typeChar(*g_bound, static_cast<uint32_t>(ch));
        }
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "text handler failed: {}", e.what());
    }
}

void deleteBefore(int before) {
    for (int i = 0; i < std::clamp(before, 0, 256); ++i) {
        key(67, 0, 0, true);
        key(67, 0, 0, false);
    }
}

void back() {
    if (!g_bound) return;
    try {
        WindowGtkAccess::back(*g_bound);
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "back handler failed: {}", e.what());
    }
}

} // namespace androidwin

// ---- Window ----------------------------------------------------------------------------------------------------------

void Window::setClassName(std::wstring name) {
    if (!name.empty()) classNameStorage() = std::move(name);
}

const std::wstring& Window::className() { return classNameStorage(); }

const std::vector<Window*>& Window::all() { return allWindows(); }

void* Window::gtkWindow() const { return nullptr; }

Window::Window(const WindowOptions& options) : gtk_(std::make_unique<Gtk>()), options_(options) {
    zoom_ = std::clamp(options.zoom, 0.5f, 3.f);
    tipMaterial_ = std::make_unique<Acrylic>();
    allWindows().push_back(this);
    resized();
    WindowGtkAccess::ensurePump();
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
    if (g.longPress) g_source_remove(g.longPress);
    if (g.fling) g_source_remove(g.fling);
    if (g_bound == this) {
        g_bound = nullptr;
        g.shown = false;
        WindowGtkAccess::rebind();
    }
    g.raster.reset();
    if (g.image) cairo_surface_destroy(g.image);
}

void Window::setCloaked(bool on) {
    if (on == cloaked_) return;
    cloaked_ = on;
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

bool Window::coveredByOthers() const { return false; }

bool Window::userCanSee() const { return isShown() && !cloaked_ && !occluded_; }

void Window::frameNow() {
    setOccluded(false);
    dirty_ = true;
    if (needsFrame()) render();
}

void Window::placeImeWindows() { WindowGtkAccess::syncKeyboard(*this); }

void Window::show(int cmd) {
    auto& g = *gtk_;
    if (cmd == SW_HIDE) {
        g.shown = false;
        g.raster.reset();
        if (g.image) cairo_surface_destroy(std::exchange(g.image, nullptr));
        g.imageW = g.imageH = 0;
        WindowGtkAccess::rebind();
        return;
    }
    g.shown = true;
    WindowGtkAccess::rebind();
    frameNow();
}

void Window::close() {
    if (onCloseRequested) {
        onCloseRequested();
        return;
    }
    if (onDestroyed) onDestroyed();
}

void Window::applyTheme() {
    // The system bars around the surface take the base surface's color (the activity pads the view by them).
    if (this == g_bound || !g_bound) {
        const auto bg = gfx::colors().bgBase;
        const auto argb = 0xFF000000u | static_cast<uint32_t>(bg.r * 255) << 16 | static_cast<uint32_t>(bg.g * 255) << 8 |
                          static_cast<uint32_t>(bg.b * 255);
        android::callVoid("setBarColor", "(IZ)V", static_cast<jint>(argb),
                          static_cast<jboolean>(gfx::Theme::get().isLight()));
    }
    noteChange(clientRect());
    scheduleLayout();
    invalidate();
}

Window::BackdropAvailability Window::backdropAvailability() { return BackdropAvailability::NeedsWindows11; }

void Window::setBackdrop(bool on) {
    backdropWanted_ = on;
    updateBackdrop();
}

bool Window::backdropLive() const { return false; }

void Window::updateBackdrop() { backdropOn_ = false; }

bool Window::isShown() const { return gtk_->shown && this == g_bound && g_foreground; }

bool Window::needsFrame() const {
    if (!isShown() || cloaked_ || !g_surface) return false;
    const double now = frame::realNow();
    if (now < retryAt_) return false;
    return dirty_ || animating_ || now >= wakeAt_ || now >= areaWakeAt_;
}

double Window::nextWakeMs() const {
    if (!isShown() || cloaked_ || !g_surface) return 1e300;
    const double now = frame::realNow();
    if (now < retryAt_) return retryAt_;
    return std::min(wakeAt_, areaWakeAt_);
}

bool Window::isMaximized() const { return true; }
bool Window::isMinimized() const { return !g_foreground; }
void Window::minimize() { android::callVoid("moveToBack", "()V"); }
void Window::toggleMaximize() {}

void Window::setFullscreen(bool on) {
    if (on == fullscreen_) return;
    fullscreen_ = on;
    android::callVoid("setImmersive", "(Z)V", static_cast<jboolean>(on));
    invalidate();
}

double Window::frameTime() { return lastFrameAt_ = frame::realNow(); }

void Window::render() {
    graveyard_.clear();
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    if (!isShown() || !g_surface) return;
    paintNow();
    WindowGtkAccess::present(*this);
}

void Window::paintNow() {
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

// A frame for nothing but the areas of invalidateAfterShown(ms, area) (the playing wave, the time, the playing bars)
// repaints just those into the image, which keeps the rest of the last frame, and present copies just their bounds:
// a whole frame is a full-screen software paint, a few percent of the screen is most of what plays.
void Window::paintFrame() {
    auto& g = *gtk_;
    const double now = frame::realNow();
    const bool areasOnly = !dirty_ && !animating_ && !layoutDirty_ && now < wakeAt_ && now >= areaWakeAt_;
    const std::vector<Rect> dueAreas = now >= areaWakeAt_ ? wakeAreas_ : std::vector<Rect>{};
    frame::begin(frameTime());
    if (now >= wakeAt_) wakeAt_ = 1e300;
    if (now >= areaWakeAt_) {
        areaWakeAt_ = 1e300;
        wakeAreas_.clear();
    }
    runLayout();
    if (std::exchange(g.revealFocus, false) && focus_ && inScope(focus_)) {
        focus_->scrollIntoView();
        runLayout();
    }
    const int pw = std::max(1, static_cast<int>(std::lround(widthDip_ * scale_)));
    const int ph = std::max(1, static_cast<int>(std::lround(heightDip_ * scale_)));
    // Partial: only areas are due and nothing else changed (no layout, no overlay whose acrylic shows what is below it,
    // the image the last frame's). Device pixels, grown to whole ones plus a margin for antialiasing.
    // The GPU's frame (Skia on the activity's EGL context), else Skia on the CPU into the image.
    bool fresh = false;   // nothing of the last frame in the target
    SkCanvas* canvas = nullptr;
    int age = 0;          // GPU: the buffer's age (gl::age)
    g.gpu = gl::begin(g_surface);
    if (g.gpu) {
        age = gl::age();
        canvas = gl::frame(g_surfW, g_surfH);
        g.gpu = canvas != nullptr;
        if (age <= 0) fresh = true;
    }
    if (!g.gpu) {
        if (!g.image || cairo_image_surface_get_width(g.image) != pw || cairo_image_surface_get_height(g.image) != ph) {
            g.raster.reset();
            if (g.image) cairo_surface_destroy(g.image);
            g.image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
            if (cairo_surface_status(g.image) != CAIRO_STATUS_SUCCESS) {
                cairo_surface_destroy(g.image);
                g.image = nullptr;
                g.imageW = g.imageH = 0;
                throw std::runtime_error("frame image could not be created");
            }
            g.raster = SkSurfaces::WrapPixels(SkImageInfo::Make(pw, ph, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
                                              cairo_image_surface_get_data(g.image),
                                              static_cast<size_t>(cairo_image_surface_get_stride(g.image)));
            fresh = true;
        }
        if (!g.raster) throw std::runtime_error("frame surface could not be created");
        canvas = g.raster->getCanvas();
    }
    if (fresh) g.imageW = g.imageH = 0;
    std::vector<Rect> clips;
    if (areasOnly && !dirty_ && !layoutDirty_ && overlays_.empty() && exiting_.empty() && g.imageW == pw &&
        g.imageH == ph) {
        for (const Rect& a : dueAreas) {
            const int x0 = std::clamp(static_cast<int>(std::floor((a.x - 2) * scale_)), 0, pw);
            const int y0 = std::clamp(static_cast<int>(std::floor((a.y - 2) * scale_)), 0, ph);
            const int x1 = std::clamp(static_cast<int>(std::ceil((a.right() + 2) * scale_)), 0, pw);
            const int y1 = std::clamp(static_cast<int>(std::ceil((a.bottom() + 2) * scale_)), 0, ph);
            if (x1 > x0 && y1 > y0)
                addDirtyArea(clips, {static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0),
                                     static_cast<float>(y1 - y0)});
        }
    }
    // The GPU's buffer also misses what the frames since it last showed painted.
    std::vector<Rect> changed = clips;   // what changed since the last frame (empty: all of it)
    if (g.gpu && !clips.empty()) {
        if (age - 1 > static_cast<int>(g.painted.size())) clips.clear();
        for (int i = 0; i < age - 1 && !clips.empty(); ++i) {
            if (g.painted[static_cast<size_t>(i)].empty()) clips.clear();
            else for (const Rect& r : g.painted[static_cast<size_t>(i)]) addDirtyArea(clips, r);
        }
    }
    const bool partial = !clips.empty();
    // (a frame painted whole only because its buffer missed more keeps what really changed: else none after it could
    // be partial again)
    if (g.gpu) {
        g.painted.push_front(changed);
        if (g.painted.size() > 4) g.painted.pop_back();
        gl::damage(clips);
    }
    g.partial = false;   // until this frame is painted: present copies it all
    gfx::ImageCache::get().beginFrame();
    const bool accentAnimating = gfx::Theme::get().tick(frame::now());
    if (!partial) clips.assign(1, Rect{0, 0, static_cast<float>(pw), static_cast<float>(ph)});
    Rect bounds = clips.front();
    for (const Rect& clip : clips) {
        const float l = std::min(bounds.x, clip.x), t = std::min(bounds.y, clip.y);
        bounds = {l, t, std::max(bounds.right(), clip.right()) - l, std::max(bounds.bottom(), clip.bottom()) - t};
        canvas->save();
        if (partial) canvas->clipRect(SkRect::MakeXYWH(clip.x, clip.y, clip.w, clip.h));
        {
            Canvas c(canvas, scale_, {pw / scale_, ph / scale_});
            c.setTranslucent(false);
            if (partial) c.pushClip({clip.x / scale_, clip.y / scale_, clip.w / scale_, clip.h / scale_});   // widgets outside are skipped
            c.clear(c.surface());
            paintLayers(c);
            paintFocusRing(c);
            paintTooltip(c);
            if (partial) c.popClip();
        }
        canvas->restore();
    }
    if (!g.gpu) cairo_surface_mark_dirty(g.image);
    g.imageW = pw;
    g.imageH = ph;
    g.partial = partial;
    g.areas = bounds;
    g.clips = partial ? clips : std::vector<Rect>{};
    const bool more = frame::consumeRequest() || accentAnimating;
    dirty_ = false;
    animating_ = more;
    if (layoutDirty_) dirty_ = true;
    WindowGtkAccess::syncKeyboard(*this);
}

bool Window::renderToPng(const std::wstring& path) {
    const float s = scale();
    const int w = static_cast<int>(widthDip_ * s), h = static_cast<int>(heightDip_ * s);
    if (w <= 0 || h <= 0) return false;
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return false;
    }
    frame::begin();
    runLayout();
    sk_sp<SkSurface> target =
        SkSurfaces::WrapPixels(SkImageInfo::Make(w, h, kBGRA_8888_SkColorType, kPremul_SkAlphaType),
                               cairo_image_surface_get_data(surface), static_cast<size_t>(cairo_image_surface_get_stride(surface)));
    const bool drawn = target != nullptr;
    if (drawn) {
        Canvas c(target->getCanvas(), s, {w / s, h / s});
        c.setTranslucent(false);
        c.clear(c.surface());
        paintLayers(c);
        paintFocusRing(c);
        paintTooltip(c);
    }
    target.reset();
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

float Window::dpiScale() const { return android::density(); }

void Window::setZoom(float zoom) {
    zoom = std::clamp(zoom, 0.5f, 3.f);
    if (zoom == zoom_) return;
    zoom_ = zoom;
    gfx::Icons::clear();
    tipWidget_ = nullptr;
    tipText_.clear();
    tip_.shown = false;
    resized();
    invalidate();
}

void Window::simulateKey(const KeyEvent& e) {
    const int saved = g_meta;
    g_meta = (e.ctrl ? kMetaCtrl : 0) | (e.shift ? kMetaShift : 0) | (e.alt ? kMetaAlt : 0);
    try {
        const bool handled = dispatchKey(e);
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
    g_meta = saved;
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

// The surface's size is the screen's: nothing to resize.
void Window::resizeClient(float, float) {}

void Window::resized() {
    scale_ = android::density() * zoom_;
    if (this == g_bound && g_surfW > 0) {
        widthDip_ = g_surfW / scale_;
        heightDip_ = g_surfH / scale_;
    } else {
        widthDip_ = options_.width / zoom_;
        heightDip_ = options_.height / zoom_;
    }
    noteChange(clientRect());
    scheduleLayout();
    if (gtk_ && gtk_->keyboardShown) gtk_->revealFocus = true;
}

void Window::refreshHover() {}

// The app fills the screen: its corners are the display's, never the window's own (Köşe yuvarlaklığı rounds the UI).
float Window::cornerRadius() const { return 0.f; }
void Window::applyCorners() {}
void Window::cornersChanged() {}

MouseEvent Window::makeEvent(Widget* target, Point windowPos, MouseButton b, uintptr_t keys) const {
    MouseEvent e;
    e.windowPos = windowPos;
    e.pos = target ? target->fromWindow(windowPos) : windowPos;
    e.button = b;
    e.ctrl = (keys & kMkControl) != 0;
    e.shift = (keys & kMkShift) != 0;
    e.alt = (g_meta & kMetaAlt) != 0;
    return e;
}

void Window::releaseMouseCapture() { WindowGtkAccess::captureLost(*this); }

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
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return (g_meta & kMetaCtrl) != 0;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return (g_meta & kMetaShift) != 0;
    case VK_MENU: case VK_LMENU: case VK_RMENU: return (g_meta & kMetaAlt) != 0;
    case VK_LBUTTON: return g_fingerDown;
    default: return false;
    }
}

// The US layout's characters (a hardware keyboard's layout is not known here).
wchar_t keyChar(UINT vk, bool shift) {
    if ((vk >= 'A' && vk <= 'Z')) return static_cast<wchar_t>(shift ? vk : vk - 'A' + 'a');
    if (vk >= '0' && vk <= '9') return shift ? L")!@#$%^&*("[vk - '0'] : static_cast<wchar_t>(vk);
    switch (vk) {
    case VK_OEM_MINUS: return shift ? L'_' : L'-';
    case VK_OEM_PLUS: return shift ? L'+' : L'=';
    case VK_OEM_4: return shift ? L'{' : L'[';
    case VK_OEM_6: return shift ? L'}' : L']';
    case VK_OEM_1: return shift ? L':' : L';';
    case VK_OEM_7: return shift ? L'"' : L'\'';
    case VK_OEM_3: return shift ? L'~' : L'`';
    case VK_OEM_5: return shift ? L'|' : L'\\';
    case VK_OEM_COMMA: return shift ? L'<' : L',';
    case VK_OEM_PERIOD: return shift ? L'>' : L'.';
    case VK_OEM_2: return shift ? L'?' : L'/';
    default: return 0;
    }
}

// Android's defaults: the caret blinks at 500 ms, animations unless the system's animator scale is 0 (not read yet).
double caretBlinkMs() { return 500; }
double caretTimeoutMs() { return 10000; }
int wheelScrollLines() { return 3; }
bool clientAnimations() { return true; }
bool highContrast() { return false; }
bool transparencyEffects() { return true; }

} // namespace sys

} // namespace st::ui
