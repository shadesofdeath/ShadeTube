#include "ui/Window.h"

#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Acrylic.h"
#include "ui/Anim.h"
#include "ui/Layout.h"
#include "ui/Micro.h"

#include <dwmapi.h>
#include <imm.h>
#include <windowsx.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <typeinfo>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace st::ui {

using gfx::ComPtr;

namespace {
constexpr double kTooltipDelay = 400;
// Moving from one tooltip to the next within this time shows the next one after kTooltipReshow instead of the full
// delay (as Windows' own tooltips do); fade in / out (motion-spec "Tooltip": in 120 ms).
constexpr double kTooltipReshowWindow = 300, kTooltipReshow = 60, kTooltipIn = 120, kTooltipOut = 90;

// DWM system backdrop (dwmapi.h of the Windows 11 SDKs; spelled out so older SDKs build too).
constexpr DWORD kDwmSystemBackdropType = 38;   // DWMWA_SYSTEMBACKDROP_TYPE, Windows 11 22H2 (build 22621)+
constexpr DWORD kFirstBackdropBuild = 22621;
constexpr int kBackdropNone = 1;               // DWMSBT_NONE
constexpr int kBackdropMica = 2;               // DWMSBT_MAINWINDOW: Mica behind the entire window

DWORD windowsBuild() {
    static const DWORD build = [] {
        // RtlGetVersion: the real version, whatever the manifest says.
        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        RTL_OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof vi;
        auto fn = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")));
        return fn && fn(&vi) == 0 ? vi.dwBuildNumber : DWORD{0};
    }();
    return build;
}

// Settings › Personalization › Colors › Transparency effects (missing value: on, the Windows default).
bool transparencyEffectsOn() {
    DWORD value = 1, size = sizeof value;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        return true;
    return value != 0;
}

bool highContrastOn() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof hc;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
}

std::wstring& classNameStorage() {
    static std::wstring name = L"ShadeTube.Window";
    return name;
}

void registerClass() {
    static bool done = false;
    if (done) return;
    done = true;
    WNDCLASSEXW wc{sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (m == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        if (auto* self = Window::fromHwnd(h)) return self->handleMessageThunk(h, m, w, l);
        return DefWindowProcW(h, m, w, l);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = classNameStorage().c_str();
    RegisterClassExW(&wc);
}

constexpr UINT_PTR kHoldTimerId = 0x486F6C64;   // press and hold (onHold)

// Who can see the windows at all, process-wide: the session's lock and the console display. Every Window registers for
// both notifications (any of them updates these) and is listed for visibilityChanged() and the cloak hook.
bool g_sessionLocked = false, g_displayOff = false;
std::vector<Window*>& allWindows() {
    static std::vector<Window*> list;
    return list;
}
HWINEVENTHOOK g_cloakHook = nullptr;
// GUID_CONSOLE_DISPLAY_STATE (spelled out: the SDK's needs initguid / powrprof).
constexpr GUID kConsoleDisplayState = {0x6FE69556, 0x704A, 0x47A0, {0x8F, 0x24, 0xC2, 0x8D, 0x93, 0x6F, 0xDA, 0x47}};

bool cloakedNow(HWND hwnd) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked != 0;
}

MouseButton buttonFor(UINT msg, WPARAM wp) {
    switch (msg) {
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: return MouseButton::Right;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: return MouseButton::Middle;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
        return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? MouseButton::Back : MouseButton::Forward;
    default: return MouseButton::Left;
    }
}
} // namespace

Window* Window::fromHwnd(HWND hwnd) {
    return reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

void Window::setClassName(std::wstring name) {
    if (!name.empty()) classNameStorage() = std::move(name);
}

const std::wstring& Window::className() { return classNameStorage(); }

// `r` (screen pixels) moved and, if needed, shrunk into the work area of the monitor it is mostly on (the nearest one
// when it is on none, e.g. a saved position on a monitor that was unplugged).
RECT Window::fitToWorkArea(const RECT& r) {
    MONITORINFO mi{sizeof mi};
    if (!GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) return r;
    const RECT& wa = mi.rcWork;
    const LONG w = std::min(r.right - r.left, wa.right - wa.left), h = std::min(r.bottom - r.top, wa.bottom - wa.top);
    const LONG x = std::clamp(r.left, wa.left, wa.right - w), y = std::clamp(r.top, wa.top, wa.bottom - h);
    return {x, y, x + w, y + h};
}

Window::Window(const WindowOptions& options) : options_(options) {
    registerClass();
    DWORD style = WS_OVERLAPPEDWINDOW;
    if (!options.resizable) style &= ~(WS_THICKFRAME | WS_MAXIMIZEBOX);
    if (options.toolWindow) style &= ~(WS_MINIMIZEBOX | WS_MAXIMIZEBOX);   // a minimized tool window has no taskbar home
    DWORD exStyle = WS_EX_NOREDIRECTIONBITMAP;   // flip-model swap chain draws everything
    if (options.topmost) exStyle |= WS_EX_TOPMOST;
    if (options.toolWindow) exStyle |= WS_EX_TOOLWINDOW;

    hwnd_ = CreateWindowExW(exStyle, classNameStorage().c_str(), options.title.c_str(), style, CW_USEDEFAULT,
                            CW_USEDEFAULT, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), this);
    const UINT dpi = GetDpiForWindow(hwnd_);
    const float s = static_cast<float>(dpi) / 96.f;
    int w = static_cast<int>(options.width * s), h = static_cast<int>(options.height * s);
    int x = options.x, y = options.y;
    if (x == CW_USEDEFAULT || y == CW_USEDEFAULT) {   // center on the primary work area
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int ww = work.right - work.left, wh = work.bottom - work.top;
        // The default size (1440 x 900 DIPs) is more than a small or highly scaled screen has (1920 x 1080 at 150 % is
        // 1280 x 688 DIPs of work area): take 92 % of the work area then, never less than the minimum size that fits.
        if (w > ww * 95 / 100 || h > wh * 95 / 100) {
            const int minW = std::min(static_cast<int>(options.minWidth * s), ww);
            const int minH = std::min(static_cast<int>(options.minHeight * s), wh);
            w = std::max(std::min(w, ww * 92 / 100), minW);
            h = std::max(std::min(h, wh * 92 / 100), minH);
        }
        x = work.left + (ww - w) / 2;
        y = work.top + (wh - h) / 2;
    }
    // Never off screen: a size larger than the work area or a saved position on a monitor that is gone would leave
    // the title bar (the only way to move the window) out of reach.
    RECT fit = fitToWorkArea({x, y, x + w, y + h});
    SetWindowPos(hwnd_, nullptr, fit.left, fit.top, fit.right - fit.left, fit.bottom - fit.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    // On a monitor with another DPI, WM_DPICHANGED has rescaled the window: check it fits there too.
    if (GetDpiForWindow(hwnd_) != dpi) {
        RECT now{};
        GetWindowRect(hwnd_, &now);
        fit = fitToWorkArea(now);
        if (!EqualRect(&fit, &now))
            SetWindowPos(hwnd_, nullptr, fit.left, fit.top, fit.right - fit.left, fit.bottom - fit.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
    }

    applyTheme();

    zoom_ = std::clamp(options.zoom, 0.5f, 3.f);
    tipMaterial_ = std::make_unique<Acrylic>();
    target_ = std::make_unique<gfx::WindowTarget>(hwnd_);
    // Nobody can see it (userCanSee): the session locked, the display off (sent at once with the current state), the
    // window cloaked on another virtual desktop.
    allWindows().push_back(this);
    sessionNotify_ = WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    displayNotify_ = RegisterPowerSettingNotification(hwnd_, &kConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!g_cloakHook)
        g_cloakHook = SetWinEventHook(EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, nullptr, &Window::cloakEvent, 0, 0,
                                      WINEVENT_OUTOFCONTEXT);
    resized();
    if (options.backdrop) {
        // Before the first frame: the composition swap chain stays for the window's lifetime, so Mica can then go
        // off and on again live (transparency effects, the setting) by painting opaque or translucent.
        if (backdropAvailability() != BackdropAvailability::NeedsWindows11) target_->useComposition();
        setBackdrop(true);
    }
}

Window::~Window() {
    onHoldEnd = nullptr;   // the capture released while the tree goes must not reach the app any more
    hold_.cancel();
    overlays_.clear();
    exiting_.clear();
    root_.reset();
    graveyard_.clear();
    target_.reset();
    std::erase(allWindows(), this);
    if (allWindows().empty() && g_cloakHook) {
        UnhookWinEvent(g_cloakHook);
        g_cloakHook = nullptr;
    }
    if (displayNotify_) UnregisterPowerSettingNotification(displayNotify_);
    if (hwnd_) {
        if (sessionNotify_) WTSUnRegisterSessionNotification(hwnd_);
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
        DestroyWindow(hwnd_);
    }
}

void CALLBACK Window::cloakEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;
    for (Window* w : allWindows())
        if (w->hwnd_ == hwnd) w->setCloaked(event == EVENT_OBJECT_CLOAKED);
}

void Window::setCloaked(bool on) {
    if (on == cloaked_) return;
    cloaked_ = on;
    ST_LOG_INFO("ui", "window {}", on ? "cloaked (another virtual desktop): frames paused" : "uncloaked");
    if (!on) invalidate();
}

void Window::setOccluded(bool on) {
    if (on == occluded_) return;
    occluded_ = on;
    ST_LOG_INFO("ui", "window {}", on ? "covered completely: frames paused" : "visible again");
    coverCheckAt_ = frame::realNow() + (on ? kUncoverCheckMs : kCoverCheckMs);
    if (!on) invalidate();
}

void Window::visibilityChanged() {
    ST_LOG_INFO("ui", "session {}, display {}", g_sessionLocked ? "locked" : "unlocked", g_displayOff ? "off" : "on");
    if (g_sessionLocked || g_displayOff) return;
    for (Window* w : allWindows()) {
        w->occluded_ = false;   // its first frame looks again
        w->coverCheckAt_ = 0;
        w->invalidate();
    }
}

namespace {

// Whether `h` hides what is below it (the filters of Chromium's occlusion tracker, which has run them on every
// Windows PC for years): shown, not minimized or cloaked, not click-through, not a tool window or a popup (transient,
// and often larger than what they draw: overlays, menus) except the taskbar, a layered window only with constant full
// alpha and no color key, a plain rectangular region.
bool hidesBelow(HWND h) {
    if (!IsWindowVisible(h) || IsIconic(h)) return false;
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE), style = GetWindowLongPtrW(h, GWL_STYLE);
    if (ex & WS_EX_TRANSPARENT) return false;
    if ((ex & WS_EX_TOOLWINDOW) || (style & WS_POPUP)) {
        wchar_t cls[32]{};
        GetClassNameW(h, cls, 32);
        if (wcscmp(cls, L"Shell_TrayWnd") != 0) return false;
    }
    if (ex & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (!GetLayeredWindowAttributes(h, nullptr, &alpha, &flags)) return false;   // UpdateLayeredWindow: per-pixel alpha
        if (((flags & LWA_ALPHA) && alpha < 255) || (flags & LWA_COLORKEY)) return false;
    }
    if (cloakedNow(h)) return false;
    HRGN rgn = CreateRectRgn(0, 0, 0, 0);
    const int kind = GetWindowRgn(h, rgn);
    DeleteObject(rgn);
    return kind != COMPLEXREGION;
}

// What DWM draws of a window (without the invisible resize borders a maximized window also has off screen).
bool visibleBounds(HWND h, RECT& r) {
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) || GetWindowRect(h, &r);
}

BOOL CALLBACK addMonitor(HMONITOR, HDC, LPRECT r, LPARAM screens) {
    HRGN m = CreateRectRgnIndirect(r);
    CombineRgn(reinterpret_cast<HRGN>(screens), reinterpret_cast<HRGN>(screens), m, RGN_OR);
    DeleteObject(m);
    return TRUE;
}

} // namespace

bool Window::coveredByOthers() const {
    RECT mine{};
    if (!visibleBounds(hwnd_, mine)) return false;
    HRGN left = CreateRectRgnIndirect(&mine);
    HRGN screens = CreateRectRgn(0, 0, 0, 0);   // only what is on a monitor can be seen
    EnumDisplayMonitors(nullptr, nullptr, &addMonitor, reinterpret_cast<LPARAM>(screens));
    int kind = CombineRgn(left, left, screens, RGN_AND);
    DeleteObject(screens);
    // The windows above it, nearest first (bounded: GetWindow loops can meet windows that go away meanwhile).
    int n = 0;
    for (HWND h = GetWindow(hwnd_, GW_HWNDPREV); h && kind != NULLREGION && kind != ERROR && n < 4096;
         h = GetWindow(h, GW_HWNDPREV), ++n) {
        RECT r{};
        if (!hidesBelow(h) || !visibleBounds(h, r) || IsRectEmpty(&r)) continue;
        HRGN o = CreateRectRgnIndirect(&r);
        kind = CombineRgn(left, left, o, RGN_DIFF);
        DeleteObject(o);
    }
    DeleteObject(left);
    return kind == NULLREGION;
}

bool Window::userCanSee() const { return isShown() && !g_sessionLocked && !g_displayOff && !cloaked_ && !occluded_; }

void Window::frameNow() {
    setOccluded(false);
    dirty_ = true;
    render();
}

void Window::placeImeWindows() {
    Widget* f = inScope(focus_) ? focus_ : nullptr;
    Rect r;
    if (!f || !f->caretRect(r)) return;
    HIMC imc = ImmGetContext(hwnd_);
    if (!imc) return;
    const float s = scale();
    const LONG x = std::lround(r.x * s), top = std::lround(r.y * s), bottom = std::lround(r.bottom() * s);
    // The composition string over the caret (its line's top) and the candidate list below the line (or above it: the
    // excluded rect keeps the line itself free), in about the field's text size.
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = {x, top};
    ImmSetCompositionWindow(imc, &cf);
    CANDIDATEFORM cand{};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_EXCLUDE;
    cand.ptCurrentPos = {x, bottom};
    cand.rcArea = {x, top, x + 1, bottom};
    ImmSetCandidateWindow(imc, &cand);
    LOGFONTW lf{};
    lf.lfHeight = -std::max(8L, std::lround(r.h * s * 0.72f));
    lf.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    ImmSetCompositionFontW(imc, &lf);
    ImmReleaseContext(hwnd_, imc);
}

LRESULT Window::handleMessageThunk(HWND hwnd, UINT m, WPARAM w, LPARAM l) {
    if (!hwnd_) hwnd_ = hwnd;   // messages arrive (WM_NCCREATE...) before CreateWindowEx returns
    return handleMessage(m, w, l);
}

void Window::show(int cmd) {
    ShowWindow(hwnd_, options_.maximized && cmd == SW_SHOW ? SW_SHOWMAXIMIZED : cmd);
    UpdateWindow(hwnd_);
}

void Window::close() { PostMessageW(hwnd_, WM_CLOSE, 0, 0); }

void Window::applyTheme() {
    // Dark mode also picks dark or light Mica.
    const BOOL dark = gfx::Theme::get().isLight() ? FALSE : TRUE;
    DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    applyFrameColors();
    noteChange(clientRect());
    scheduleLayout();
    invalidate();
}

void Window::applyFrameColors() {
    const auto bg = gfx::colors().bgBase;
    const COLORREF border = RGB(static_cast<int>(bg.r * 255), static_cast<int>(bg.g * 255), static_cast<int>(bg.b * 255));
    DwmSetWindowAttribute(hwnd_, DWMWA_BORDER_COLOR, &border, sizeof border);
    // A caption color is a solid fill DWM puts behind the title bar area: with Mica it would cover the backdrop there.
    const COLORREF caption = backdropOn_ ? DWMWA_COLOR_DEFAULT : border;
    DwmSetWindowAttribute(hwnd_, DWMWA_CAPTION_COLOR, &caption, sizeof caption);
}

Window::BackdropAvailability Window::backdropAvailability() {
    // 21H2 only had an undocumented Mica switch that needs the frame extended into the client area, where DWM then
    // also draws its own caption buttons: not supported.
    if (windowsBuild() < kFirstBackdropBuild) return BackdropAvailability::NeedsWindows11;
    // Dev (SHADETUBE_BACKDROP=force): skip the two checks below, e.g. on a test machine with transparency effects
    // off (DWM then draws Mica's solid fallback color, which still shows the translucent rendering).
    static const bool force = [] {
        wchar_t v[16]{};
        return GetEnvironmentVariableW(L"SHADETUBE_BACKDROP", v, 16) > 0 && std::wstring_view(v) == L"force";
    }();
    if (force) return BackdropAvailability::Available;
    if (highContrastOn()) return BackdropAvailability::HighContrast;   // DWM draws no backdrop then
    if (!transparencyEffectsOn()) return BackdropAvailability::TransparencyOff;   // Mica would be a flat color
    return BackdropAvailability::Available;
}

void Window::setBackdrop(bool on) {
    backdropWanted_ = on;
    updateBackdrop();
}

bool Window::backdropLive() const { return target_ && target_->composition(); }

void Window::updateBackdrop() {
    const bool on = backdropWanted_ && backdropLive() && backdropAvailability() == BackdropAvailability::Available;
    if (on == backdropOn_) return;
    backdropOn_ = on;
    ST_LOG_INFO("ui", "system backdrop {}", on ? "on" : "off");
    // On: Mica goes on behind the still opaque frame, the next frame is translucent. Off: the next frame is opaque and
    // only then Mica goes (render()), so a translucent frame never shows the desktop through.
    dwmOffPending_ = false;
    if (on || !target_->hasSwapChain()) setDwmBackdrop(on);
    else dwmOffPending_ = true;
    invalidate();
}

void Window::setDwmBackdrop(bool on) {
    // DWMSBT_MAINWINDOW draws Mica behind the entire window bounds. The window has no redirection surface, so the
    // composition swap chain's translucent pixels show it directly: no DwmExtendFrameIntoClientArea, which would also
    // make DWM draw its own caption buttons under the title bar. Dark / light Mica follows DWMWA_USE_IMMERSIVE_DARK_MODE.
    const int type = on ? kBackdropMica : kBackdropNone;
    if (FAILED(DwmSetWindowAttribute(hwnd_, kDwmSystemBackdropType, &type, sizeof type)))
        ST_LOG_WARN("ui", "DWMWA_SYSTEMBACKDROP_TYPE refused");
    applyFrameColors();
}

void Window::setRoot(std::unique_ptr<Widget> root) {
    root_ = std::move(root);
    root_->window_ = this;
    scheduleLayout();
}

Widget* Window::pushOverlay(std::unique_ptr<Widget> overlay, bool modal) {
    overlay->window_ = this;
    auto* layer = dynamic_cast<OverlayLayer*>(overlay.get());
    overlays_.push_back({std::move(overlay), modal, layer});
    auto* raw = overlays_.back().widget.get();
    raw->setRect(clientRect());
    if (modal) {
        if (capture_) {
            capture_->pressed_ = false;
            capture_ = nullptr;
            ReleaseCapture();
        }
        // Trap keyboard focus: remember who had it, take it off the layer below and give the overlay's first tab
        // stop focus after the next layout (a Dialog's content is added after open() returns). A widget the
        // opener focuses itself (box->focus()) wins over that.
        savedFocus_.push_back({raw, focus_});
        pendingOverlayFocus_ = raw;
        if (focus_) setFocus(nullptr);
        scheduleLayout();
        // A keyboard-focus tooltip (not cleared by a click here) would be painted over the menu / dialog.
        tipWidget_ = nullptr;
        tipText_.clear();
    }
    updateHover(nullptr);
    invalidate();
    return raw;
}

void Window::removeOverlay(Widget* overlay) {
    auto it = std::find_if(overlays_.begin(), overlays_.end(), [&](const auto& e) { return e.widget.get() == overlay; });
    if (it == overlays_.end()) return;
    // Focus to give back (kept valid by forget() while the overlay was open).
    Widget* previous = nullptr;
    bool restore = false;
    if (auto s = std::find_if(savedFocus_.begin(), savedFocus_.end(), [&](const SavedFocus& f) { return f.overlay == overlay; });
        s != savedFocus_.end()) {
        previous = s->previous;
        restore = true;
        savedFocus_.erase(s);
    }
    forget(overlay);
    auto owned = std::move(it->widget);
    OverlayLayer* layer = it->layer;
    overlays_.erase(it);
    owned->window_ = nullptr;
    // A close animation keeps it on screen a little longer (painted, nothing else); render() deletes it after.
    if (layer && layer->exiting()) exiting_.push_back(std::move(owned));
    else deferDelete(std::move(owned));
    // setFocus() hands it on again if another modal overlay still covers `previous`.
    if (restore && !focus_ && previous) setFocus(previous);
    invalidate();
}

bool Window::hasModal() const {
    return std::any_of(overlays_.begin(), overlays_.end(), [](const auto& e) { return e.modal; });
}

void Window::invalidate() { dirty_ = true; }

void Window::invalidateFrom(const Widget* source, const Widget* top) {
    dirty_ = true;
    if (!source || !top || top != root_.get()) return;
    // Where the source is, with room for what widgets paint around themselves (hover shadows, glows).
    constexpr float kSpill = 24;
    noteChange(source->toWindow(source->rect()).inset(-kSpill));
}

void Window::noteChange(const Rect& r) {
    ++contentGen_;
    // The same widget asking again (a ticking label): one entry, moved to the new generation.
    if (!changes_.empty()) {
        const Rect& last = changes_.back().r;
        if (last.x == r.x && last.y == r.y && last.w == r.w && last.h == r.h) {
            changes_.back().gen = contentGen_;
            return;
        }
    }
    changes_.push_back({contentGen_, r});
    constexpr size_t kKeep = 64;
    if (changes_.size() > kKeep) {
        droppedGen_ = changes_.front().gen;
        changes_.erase(changes_.begin());
    }
}

uint64_t Window::lastChangeIn(uint64_t since, const Rect& area) const {
    if (since < droppedGen_) return contentGen_;   // older than what is kept: count it as changed
    for (auto it = changes_.rbegin(); it != changes_.rend() && it->gen > since; ++it)
        if (it->r.intersects(area)) return it->gen;
    return 0;
}

void Window::invalidateAfter(double ms) { wakeAt_ = std::min(wakeAt_, frame::realNow() + ms); }

void Window::invalidateAfterShown(double ms) {
    // frame::now() is this frame's presentation time (later than now while painting); never earlier than a plain
    // invalidateAfter(ms) would wake.
    wakeAt_ = std::min(wakeAt_, std::max(frame::now(), frame::realNow()) + ms);
}

void Window::scheduleLayout() {
    layoutDirty_ = true;
    dirty_ = true;
}

bool Window::isShown() const { return IsWindowVisible(hwnd_) && !IsIconic(hwnd_); }

bool Window::needsFrame() const {
    if (!isShown() || g_sessionLocked || g_displayOff || cloaked_) return false;   // their notifications bring frames back
    const double now = frame::realNow();
    if (now < retryAt_) return false;   // the last frame failed: not before its retry time
    const bool wanted = dirty_ || animating_ || now >= wakeAt_;
    // Covered: render() first looks whether it still is (no frame drawn then), at most every kUncoverCheckMs.
    return wanted && (!occluded_ || now >= coverCheckAt_);
}

// A stale wake-up of a hidden/minimized window would otherwise make the loop spin (timeout 0) forever.
double Window::nextWakeMs() const {
    if (!isShown() || g_sessionLocked || g_displayOff || cloaked_) return 1e300;
    const double now = frame::realNow();
    if (now < retryAt_) return retryAt_;
    if (occluded_) return dirty_ || animating_ ? coverCheckAt_ : std::max(wakeAt_, coverCheckAt_);
    return wakeAt_;
}

bool Window::isMaximized() const { return IsZoomed(hwnd_) != FALSE; }
bool Window::isMinimized() const { return IsIconic(hwnd_) != FALSE; }
void Window::minimize() { ShowWindow(hwnd_, SW_MINIMIZE); }
void Window::toggleMaximize() { ShowWindow(hwnd_, isMaximized() ? SW_RESTORE : SW_MAXIMIZE); }

// As browsers do it: restore a maximized window first (its frame would stay pulled in), drop the caption and the
// sizing frame, cover the monitor; leaving puts back the style, the rect and the maximized state.
void Window::setFullscreen(bool on) {
    if (on == fullscreen_ || !hwnd_) return;
    if (on) {
        savedMaximized_ = isMaximized();
        if (savedMaximized_) SendMessageW(hwnd_, WM_SYSCOMMAND, SC_RESTORE, 0);
        savedStyle_ = GetWindowLongW(hwnd_, GWL_STYLE);
        GetWindowRect(hwnd_, &savedRect_);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
        fullscreen_ = true;
        SetWindowLongW(hwnd_, GWL_STYLE, savedStyle_ & ~(WS_CAPTION | WS_THICKFRAME));
        const DWORD square = 1;   // DWMWCP_DONOTROUND (Windows 11; ignored before)
        DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &square, sizeof square);
        const RECT& m = mi.rcMonitor;
        SetWindowPos(hwnd_, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    } else {
        fullscreen_ = false;
        SetWindowLongW(hwnd_, GWL_STYLE, savedStyle_);
        const DWORD standard = 0;   // DWMWCP_DEFAULT
        DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &standard, sizeof standard);
        SetWindowPos(hwnd_, nullptr, savedRect_.left, savedRect_.top, savedRect_.right - savedRect_.left,
                     savedRect_.bottom - savedRect_.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        if (savedMaximized_) SendMessageW(hwnd_, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
    }
    ST_LOG_INFO("ui", "window {} full screen", on ? "enters" : "leaves");
    invalidate();
}

void Window::setFocus(Widget* w) {
    if (w == focus_) return;
    if (Widget* scope = focusScope(); w && scope != root_.get() && !inScope(w)) {
        // Focus trap: a widget below the open modal overlay (a page behind a Dialog focusing its search box after a
        // global shortcut navigated) gets focus when that overlay closes, not now.
        for (auto it = savedFocus_.rbegin(); it != savedFocus_.rend(); ++it) {
            if (it->overlay == scope) {
                it->previous = w;
                break;
            }
        }
        return;
    }
    Widget* old = focus_;
    focus_ = w;
    if (w) {
        navStart_ = w;
        lost_ = {};
    }
    if (old) old->onFocusChanged(false);
    if (w) w->onFocusChanged(true);
    if (w && focusVisible_) restartRing();
    // Dev (SHADETUBE_FOCUS_LOG=1): every focus change with the widget's class, its window rect and tooltip, to check a
    // page's Tab order without a screen (e.g. SHADETUBE_OVERLAY_DEMO's key=Tab steps).
    static const bool logFocus = [] {
        wchar_t b[8]{};
        return GetEnvironmentVariableW(L"SHADETUBE_FOCUS_LOG", b, 8) > 0 && b[0] == L'1';
    }();
    if (logFocus && w) {
        const Rect r = w->toWindow(w->focusRect());
        ST_LOG_INFO("focus", "{} at {:.0f},{:.0f} {:.0f}x{:.0f}{}", typeid(*w).name(), r.x, r.y, r.w, r.h,
                    w->tooltip().empty() ? std::string() : " \"" + toUtf8(w->tooltip()) + "\"");
    }
    invalidate();
}

void Window::restartRing() {
    // motion-spec "Focus ring (keyboard)": opacity 0 -> 1, 120 ms standard (instant with reduce-motion).
    ringAlpha_.snap(0);
    ringAlpha_.to(1, motion::fast, Ease::Standard);
}

void Window::focusByKeyboard(Widget* w) {
    const bool wasVisible = focusVisible_;
    focusVisible_ = true;
    if (w != focus_) setFocus(w);            // restarts the ring
    else if (!wasVisible && w) restartRing();
    if (w && w != focus_) return;            // below an open modal overlay: deferred by setFocus()
    // An icon button's tooltip is its only label: show it after the usual hover delay (rapid Tabbing never flashes
    // tooltips). The next mouse move over something else replaces it, a click or an activation key hides it.
    tipText_.clear();
    tipWidget_ = nullptr;
    if (w && !w->tooltip().empty()) {
        tipWidget_ = w;
        tipHoverStart_ = frame::realNow();
        invalidateAfter(kTooltipDelay + 10);
    }
    if (w) w->scrollIntoView();              // last: scroll listeners may rebuild content (forget() then cleans up)
    invalidate();
}

Widget* Window::focusScope() const {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it)
        if (it->modal) return it->widget.get();
    return root_.get();
}

bool Window::inScope(const Widget* w) const {
    if (!w) return false;
    while (w->parent_) w = w->parent_;
    return w == focusScope();
}

namespace {
// `w` and all its ancestors are visible.
bool shown(const Widget* w) {
    for (; w; w = w->parent())
        if (!w->visible()) return false;
    return true;
}

// Window position of `p`'s content space origin (where a child at {0, 0} would be).
Point contentOrigin(const Widget* p) {
    const Rect r = p->toWindow(p->rect());
    const Point o = p->contentOffset();
    return {r.x + o.x, r.y + o.y};
}

// Pre-order walk collecting tab stops. Hidden / disabled subtrees are still walked (eligible = false) so that the
// position of an anchor inside them is known. anchorPos = number of stops that precede `anchor`.
void collectStops(Widget* node, bool eligible, const Widget* anchor, std::vector<Widget*>& stops, int& anchorPos) {
    eligible = eligible && node->visible() && node->enabled();
    const bool empty = node->rect().w <= 0 || node->rect().h <= 0;
    if (node == anchor) anchorPos = static_cast<int>(stops.size());
    if (eligible && node->focusable && !empty) stops.push_back(node);
    if (empty && node->clipsChildren) eligible = false;   // nothing inside can be seen
    for (const auto& c : node->children()) collectStops(c.get(), eligible, anchor, stops, anchorPos);
}
} // namespace

bool Window::moveFocus(bool forward) {
    Widget* scope = focusScope();
    if (!scope) return false;
    // Start from the focused widget, else from the last click / the parent of a destroyed focused widget.
    const Widget* anchor = inScope(focus_) ? focus_ : inScope(navStart_) ? navStart_ : nullptr;
    std::vector<Widget*> stops;
    int anchorPos = -1;
    collectStops(scope, true, anchor, stops, anchorPos);
    if (stops.empty()) return false;
    const int n = static_cast<int>(stops.size());
    int next = forward ? 0 : n - 1;
    if (anchorPos >= 0) {
        const bool anchorIsStop = anchorPos < n && stops[anchorPos] == anchor;
        next = forward ? (anchorIsStop ? anchorPos + 1 : anchorPos) : anchorPos - 1;
        next = (next % n + n) % n;   // wrap around
    }
    focusByKeyboard(stops[next]);
    return true;
}

void Window::applyPendingOverlayFocus() {
    Widget* overlay = pendingOverlayFocus_;
    if (!overlay) return;
    pendingOverlayFocus_ = nullptr;
    if (overlay != focusScope() || inScope(focus_)) return;   // closed meanwhile, or the opener focused a field
    std::vector<Widget*> stops;
    int unused = -1;
    collectStops(overlay, true, nullptr, stops, unused);
    if (stops.empty()) return;   // Menu: keys go to the overlay itself
    // Dialog: first field, else its default button (ring only in keyboard modality).
    Widget* first = stops.front();
    if (auto* layer = dynamic_cast<OverlayLayer*>(overlay)) first = layer->initialFocus(first);
    if (!first) first = stops.front();
    setFocus(first);
    if (focusVisible_) first->scrollIntoView();
}

void Window::applyFocusRestore() {
    if (!lost_.parent) return;
    if (focus_ || !focusVisible_ || frame::realNow() > lost_.until || !inScope(lost_.parent)) {
        lost_ = {};
        return;
    }
    std::vector<Widget*> stops;
    int unused = -1;
    collectStops(lost_.parent, true, nullptr, stops, unused);
    const Point o = contentOrigin(lost_.parent);
    for (Widget* s : stops) {
        if (typeid(*s) != *lost_.type) continue;
        const Rect r = s->toWindow(s->focusRect());
        const Rect& l = lost_.rect;
        if (std::abs(r.x - o.x - l.x) < 1.5f && std::abs(r.y - o.y - l.y) < 1.5f && std::abs(r.w - l.w) < 1.5f &&
            std::abs(r.h - l.h) < 1.5f) {
            lost_ = {};
            setFocus(s);
            ringAlpha_.snap(1);   // same spot as before: no fade
            return;
        }
    }
    // No match yet: the rebuild may still be queued (Dispatcher::post); retried after the next layout until `until`.
}

void Window::forget(Widget* w) {
    // Also forget descendants (they die with w).
    std::function<bool(const Widget*)> contains = [&](const Widget* node) {
        if (!node) return false;
        for (const Widget* p = node; p; p = p->parent_)
            if (p == w) return true;
        return false;
    };
    if (contains(hover_)) hover_ = nullptr;
    if (contains(capture_)) {
        capture_ = nullptr;
        ReleaseCapture();
    }
    // A destroyed focused widget (e.g. its page was replaced) leaves Tab starting at its surviving parent. In the
    // destructor path the parent is forgotten first, so navStart_ never points into a dying subtree.
    if (contains(focus_)) {
        if (focusVisible_ && w->parent_) {   // release path: everything is still attached and alive here
            const Point o = contentOrigin(w->parent_);
            const Rect fr = focus_->toWindow(focus_->focusRect());
            lost_ = {w->parent_, &typeid(*focus_), {fr.x - o.x, fr.y - o.y, fr.w, fr.h}, frame::realNow() + 1000};
        }
        focus_ = nullptr;
        navStart_ = w->parent_;
    }
    if (contains(navStart_)) navStart_ = w->parent_;
    if (contains(lost_.parent)) lost_ = {};
    for (auto& s : savedFocus_)
        if (contains(s.previous)) s.previous = nullptr;
    std::erase_if(savedFocus_, [&](const SavedFocus& s) { return s.overlay == w; });
    if (contains(pendingOverlayFocus_)) pendingOverlayFocus_ = nullptr;
    if (contains(pressing_)) pressing_ = nullptr;
    if (contains(holdWidget_)) {
        holdWidget_ = nullptr;
        if (hold_.pending()) hold_.cancel();
    }
    if (contains(tipWidget_)) {
        tipWidget_ = nullptr;
        tipText_.clear();
    }
}

void Window::widgetHidden(Widget* w) {
    for (const Widget* p = tipWidget_; p; p = p->parent_) {
        if (p != w) continue;
        tipWidget_ = nullptr;   // e.g. a keyboard-focus tooltip of a title-bar button hidden by Now Playing
        tipText_.clear();
        break;
    }
    for (const Widget* p = focus_; p; p = p->parent_) {
        if (p != w) continue;
        Widget* was = focus_;
        setFocus(nullptr);
        navStart_ = was;   // kept valid by forget()
        return;
    }
}

void Window::deferDelete(std::unique_ptr<Widget> w) {
    graveyard_.push_back(std::move(w));
    invalidate();
}

void Window::runLayout() {
    if (!layoutDirty_) return;
    layoutDirty_ = false;
    const Rect r = clientRect();
    if (root_) {
        if (root_->layoutPending_) noteChange(r);   // the tree itself asked for a layout (not only an overlay)
        root_->layoutPending_ = true;
        root_->setRect(r);
    }
    for (auto& o : overlays_) {
        o.widget->layoutPending_ = true;
        o.widget->setRect(r);
    }
    applyPendingOverlayFocus();
    applyFocusRestore();
}

// Animation time of the frame about to be drawn: the vblank it is shown at, on DWM's refresh grid. Frames start
// unevenly after the swap chain's wait (2.5 / 5.5 ms apart at 240 Hz), but they appear on whole refresh periods: with
// these times a glide advances by the same amount per refresh (smooth scrolling); with the start times it would wobble.
// Two frames in one period go a period apart; without DWM timing the plain clock is used.
double Window::frameTime() {
    const double now = frame::realNow();
    static const double ticksPerMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof ti;
    if (FAILED(DwmGetCompositionTimingInfo(nullptr, &ti)) || ti.qpcRefreshPeriod == 0) return lastFrameAt_ = now;
    const double period = static_cast<double>(ti.qpcRefreshPeriod) / ticksPerMs;
    const double vblank = static_cast<double>(ti.qpcVBlank) / ticksPerMs;
    if (period < 2 || period > 60 || vblank > now + period || now - vblank > 1000) return lastFrameAt_ = now;
    period_ = period;
    double t = vblank + std::ceil((now - vblank) / period) * period;   // the next vblank
    if (t < lastFrameAt_ + period * 0.5) t = std::min(lastFrameAt_ + period, t + period);
    return lastFrameAt_ = t;
}

void Window::render() {
    graveyard_.clear();
    // Overlays whose close animation has ended go now (with their backdrop bitmaps): no input reaches them.
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    if (!target_ || isMinimized()) return;
    // Covered (or maybe covered by now: a topmost window covers an active one too): look before drawing, and draw
    // nothing while it is. The last frame stays on screen for when a part of the window shows again; dirty_ is kept.
    if (const double now = frame::realNow(); isShown() && (occluded_ || now >= coverCheckAt_)) {
        const bool covered = coveredByOthers();
        setOccluded(covered);
        coverCheckAt_ = now + (covered ? kUncoverCheckMs : kCoverCheckMs);
        if (covered) return;
    }
    try {
        paintFrame();
        if (failedFrames_ > 0) ST_LOG_INFO("ui", "frames drawn again after {} failed", failedFrames_);
        failedFrames_ = 0;
        retryAt_ = 0;
    } catch (const std::exception& e) {
        // Never out of here (the window procedure and the app loop call this; the music plays on): rebuild the target
        // and try again, 50 ms later at first, then backing off to 2 s while it keeps failing.
        target_->abandon();
        ++failedFrames_;
        const double delay = std::min(2000.0, 50.0 * static_cast<double>(1 << std::min(failedFrames_ - 1, 6)));
        retryAt_ = frame::realNow() + delay;
        dirty_ = true;
        if (failedFrames_ <= 3 || failedFrames_ % 50 == 0)
            ST_LOG_ERROR("ui", "frame failed ({} in a row, next try in {:.0f} ms): {}", failedFrames_, delay, e.what());
    }
}

void Window::paintFrame() {
    frame::begin(frameTime());
    // This frame consumes a wake-up that is due. Clear it before layout and painting: a repaint asked for meanwhile
    // (invalidateAfter, e.g. a debounce or a caret blink) must be kept, not merged into the due one and dropped with it.
    const double dueWake = wakeAt_;
    if (frame::realNow() >= wakeAt_) wakeAt_ = 1e300;
    runLayout();
    // Widgets may request layout while painting (e.g. text measured late): run it before drawing.
    auto* dc = target_->begin();
    if (!dc) {
        wakeAt_ = std::min(wakeAt_, dueWake);   // nothing was drawn: the wake-up stays due
        return;
    }
    gfx::ImageCache::get().beginFrame();
    const bool accentAnimating = gfx::Theme::get().tick(frame::now());
    {
        Canvas c(dc, target_->scale());
        c.setTranslucent(backdropOn_ && target_->composition());   // Mica: the base surface lets the backdrop through
        c.clear(c.surface());
        paintLayers(c);
        paintFocusRing(c);
        paintTooltip(c);
    }
    const int interval = accentAnimating ? 1 : frame::presentInterval();
    const bool more = frame::consumeRequest() || accentAnimating;
    dirty_ = false;
    animating_ = more;
    if (!target_->end(static_cast<UINT>(interval))) dirty_ = true;   // device lost: redraw with recreated resources
    if (layoutDirty_) dirty_ = true;
    if (dwmOffPending_) {   // the opaque frame is up: Mica can go
        dwmOffPending_ = false;
        setDwmBackdrop(false);
    }
}

// The tree, the open overlays (each may first capture what is below it: prepareBackdrop) and, on top, the overlays
// playing their close animation, so no capture ever contains one that is going away.
void Window::paintLayers(Canvas& c) {
    // An open overlay that covers the whole window (coversWindow) hides everything below it: start there.
    size_t first = 0;
    for (size_t i = overlays_.size(); i-- > 0;)
        if (overlays_[i].layer && overlays_[i].layer->coversWindow()) {
            first = i + 1;
            break;
        }
    if (first == 0 && root_) root_->paint(c);
    for (size_t i = first > 0 ? first - 1 : 0; i < overlays_.size(); ++i) {
        if (overlays_[i].layer) overlays_[i].layer->prepareBackdrop(c, *this);
        overlays_[i].widget->paint(c);
    }
    for (auto& w : exiting_) w->paint(c);
    if (!exiting_.empty()) frame::requestNext();   // one more frame after the last one deletes them
}

bool Window::renderToPng(const std::wstring& path) {
    if (!target_) return false;
    auto& dev = gfx::Device::get();
    dev.ensure();
    auto* dc = dev.resourceContext();
    const float s = scale();
    const UINT w = static_cast<UINT>(widthDip_ * s), h = static_cast<UINT>(heightDip_ * s);
    ST_LOG_INFO("ui", "renderToPng {}x{} px", w, h);
    if (!w || !h) return false;
    ComPtr<ID2D1Bitmap1> target, cpu;
    const auto fmt = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const float dpi = 96.f * s;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, fmt, dpi, dpi), &target))) {
        ST_LOG_ERROR("ui", "renderToPng: target bitmap");
        return false;
    }
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0,
                                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt, dpi, dpi), &cpu))) {
        ST_LOG_ERROR("ui", "renderToPng: cpu bitmap");
        return false;
    }
    frame::begin();
    runLayout();
    dc->SetTarget(target.Get());
    dc->SetDpi(dpi, dpi);
    dc->BeginDraw();
    {
        Canvas c(dc, s);
        c.setTranslucent(backdropOn_ && target_->composition());   // as on screen (the PNG then has the alpha)
        c.clear(c.surface());
        paintLayers(c);
        paintFocusRing(c);
        paintTooltip(c);   // (SHADETUBE_HOVER_AT screenshots of tooltips)
    }
    if (HRESULT hr = dc->EndDraw(); FAILED(hr)) {
        ST_LOG_ERROR("ui", "renderToPng EndDraw 0x{:08X}", static_cast<unsigned>(hr));
        dc->SetTarget(nullptr);
        return false;
    }
    dc->SetTarget(nullptr);
    D2D1_POINT_2U origin{0, 0};
    D2D1_RECT_U src{0, 0, w, h};
    cpu->CopyFromBitmap(&origin, target.Get(), &src);
    D2D1_MAPPED_RECT mapped{};
    if (HRESULT hr = cpu->Map(D2D1_MAP_OPTIONS_READ, &mapped); FAILED(hr)) {
        ST_LOG_ERROR("ui", "renderToPng Map 0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    auto* wic = dev.wic();
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frameEnc;
    bool ok = SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
              SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&frameEnc, nullptr)) && SUCCEEDED(frameEnc->Initialize(nullptr)) &&
              SUCCEEDED(frameEnc->SetSize(w, h));
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppPBGRA;
    ok = ok && SUCCEEDED(frameEnc->SetPixelFormat(&pf)) &&
         SUCCEEDED(frameEnc->WritePixels(h, mapped.pitch, mapped.pitch * h, mapped.bits)) && SUCCEEDED(frameEnc->Commit()) &&
         SUCCEEDED(enc->Commit());
    cpu->Unmap();
    if (!ok) ST_LOG_ERROR("ui", "renderToPng: PNG encode failed");
    return ok;
}

float Window::dpiScale() const { return hwnd_ ? static_cast<float>(GetDpiForWindow(hwnd_)) / 96.f : 1.f; }

void Window::setZoom(float zoom) {
    zoom = std::clamp(zoom, 0.5f, 3.f);
    if (zoom == zoom_) return;
    zoom_ = zoom;
    gfx::Icons::clear();   // masks rasterised for the old pixel sizes
    tipWidget_ = nullptr;  // a tooltip placed in the old layout
    tipText_.clear();
    tip_.shown = false;
    if (target_) resized();
    invalidate();
}

void Window::relayoutAll() {
    const std::function<void(Widget*)> mark = [&](Widget* w) {
        w->layoutPending_ = true;
        for (auto& child : w->children_) mark(child.get());
    };
    if (root_) mark(root_.get());
    for (auto& o : overlays_) mark(o.widget.get());
    scheduleLayout();
}

void Window::resized() {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    // The target's DPI carries the zoom: Direct2D then draws every DIP at the effective scale.
    const float dpi = static_cast<float>(GetDpiForWindow(hwnd_)) * zoom_;
    target_->resize(static_cast<UINT>(rc.right - rc.left), static_cast<UINT>(rc.bottom - rc.top), dpi);
    widthDip_ = (rc.right - rc.left) * 96.f / dpi;
    heightDip_ = (rc.bottom - rc.top) * 96.f / dpi;
    noteChange(clientRect());
    ST_LOG_DEBUG("ui", "resized: {}x{} px @ {} dpi", rc.right - rc.left, rc.bottom - rc.top, dpi);
    scheduleLayout();
}

Point Window::toDip(LPARAM lp) const {
    const float s = scale();
    return {GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s};
}

Widget* Window::hitTest(Point p) {
    for (auto it = overlays_.rbegin(); it != overlays_.rend(); ++it) {
        if (Widget* hit = it->widget->hitTest(p)) return hit;
        if (it->modal) return nullptr;
    }
    return root_ ? root_->hitTest(p) : nullptr;
}

void Window::updateHover(Widget* hit) {
    if (hit && !hit->enabled_) hit = nullptr;
    if (hit == hover_) return;
    // Leave/enter along the ancestor chains (so a card stays "hovered" while over its play button).
    std::vector<Widget*> oldChain, newChain;
    for (Widget* w = hover_; w; w = w->parent_) oldChain.push_back(w);
    for (Widget* w = hit; w; w = w->parent_) newChain.push_back(w);
    for (Widget* w : oldChain) {
        if (std::find(newChain.begin(), newChain.end(), w) == newChain.end()) {
            w->hovered_ = false;
            w->onMouseLeave();
        }
    }
    for (auto it = newChain.rbegin(); it != newChain.rend(); ++it) {
        if (!(*it)->hovered_) {
            (*it)->hovered_ = true;
            (*it)->onMouseEnter();
        }
    }
    hover_ = hit;
    // Tooltip: restart the delay for the new widget.
    tipText_.clear();
    tipWidget_ = nullptr;
    for (Widget* w = hit; w; w = w->parent_) {
        if (!w->tooltip().empty()) {
            tipWidget_ = w;
            tipHoverStart_ = frame::realNow();
            // Gliding along a row of buttons: once one tooltip was up, the next follows almost at once.
            if (tipHoverStart_ - tip_.lastVisible < kTooltipReshowWindow) tipHoverStart_ -= kTooltipDelay - kTooltipReshow;
            invalidateAfter(tipHoverStart_ + kTooltipDelay + 10 - frame::realNow());
            break;
        }
    }
    invalidate();
}

void Window::simulatePointer(Point pos) {
    updateHover(hitTest(pos));
    if (hover_) hover_->onMouseMove(makeEvent(hover_, pos, MouseButton::Left, 0));
    invalidate();
}

void Window::showTooltipFor(Widget* w) {
    tipWidget_ = w;
    tipHoverStart_ = frame::realNow() - kTooltipDelay;
    invalidate();
}

namespace {
std::function<std::wstring(std::string_view)>& tooltipHintResolver() {
    static std::function<std::wstring(std::string_view)> resolver;
    return resolver;
}
} // namespace

void Window::setTooltipHintResolver(std::function<std::wstring(std::string_view id)> resolver) {
    tooltipHintResolver() = std::move(resolver);
}

void Window::paintTooltip(Canvas& c) {
    // Spec "Tooltip": h 28, padX 10, bg.elevated, hairline.strong, B 12 fg.primary, 8 from the anchor; motion-spec:
    // delay 400 ms, opacity 0 -> 1 and 4 DIP up in 120 ms (standard). It fades out (90 ms) when its widget loses the
    // hover, on the overlay family's surface (ui/Acrylic).
    const double now = frame::realNow();
    std::wstring text;
    float in = 1;
    if (tipWidget_ && !capture_ && now - tipHoverStart_ >= kTooltipDelay) {
        text = tipWidget_->tooltip();
        const double d = overlay::duration(kTooltipIn);
        in = d > 0 ? std::min(1.f, static_cast<float>((now - tipHoverStart_ - kTooltipDelay) / d)) : 1.f;
    }
    if (!text.empty()) {
        if (tip_.shown && tip_.outStart < 0 && text != tip_.text) in = 1.f;   // its text changed in place: no new fade
        tip_.shown = true;
        tip_.text = std::move(text);
        tip_.anchor = tipWidget_->toWindow(tipWidget_->rect());
        tip_.alpha = in;
        tip_.outStart = -1;
        tip_.lastVisible = now;
    } else if (tip_.shown) {
        if (tip_.outStart < 0) {
            tip_.outStart = now;
            tip_.outFrom = tip_.alpha;
        }
        const double d = overlay::duration(kTooltipOut);
        const float k = d > 0 ? static_cast<float>((now - tip_.outStart) / d) : 1.f;
        if (k >= 1.f) {
            tip_.shown = false;
            tipMaterial_->release();
            return;
        }
        tip_.alpha = tip_.outFrom * (1 - k);
        tip_.lastVisible = now;
    } else {
        return;
    }
    if (tip_.alpha < 1.f || tip_.outStart >= 0) frame::requestNext();
    const auto& col = gfx::colors();
    // "Label\tHint": the hint (a key combo) after the label, as menus show shortcuts.
    std::wstring_view label = tip_.text, hint;
    std::wstring resolved;
    if (const size_t tab = tip_.text.find(L'\t'); tab != std::wstring::npos) {
        label = std::wstring_view(tip_.text).substr(0, tab);
        hint = std::wstring_view(tip_.text).substr(tab + 1);
        if (!hint.empty() && hint.front() == L'@') {
            const std::wstring_view id = hint.substr(1);
            std::string key;   // action ids are ASCII
            for (const wchar_t ch : id) key += static_cast<char>(ch);
            resolved = tooltipHintResolver() ? tooltipHintResolver()(key) : std::wstring();
            hint = resolved;
        }
    }
    auto layout = gfx::makeLayout(label, gfx::type::caption, 320);
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    gfx::ComPtr<IDWriteTextLayout4> hintLayout;
    DWRITE_TEXT_METRICS hm{};
    constexpr float kHintGap = 12;
    if (!hint.empty()) {
        hintLayout = gfx::makeLayout(hint, gfx::type::monoMeta, 160);
        hintLayout->GetMetrics(&hm);
    }
    const float w = std::ceil(m.width) + (hintLayout ? kHintGap + std::ceil(hm.width) : 0.f) + 20, h = 28;
    const float x = std::clamp(tip_.anchor.cx() - w * 0.5f, 8.f, widthDip_ - w - 8);
    float y = tip_.anchor.bottom() + 8;
    if (y + h > heightDip_ - 8) y = tip_.anchor.y - 8 - h;
    const Rect box{std::round(x), std::round(y), w, h};
    tipMaterial_->capture(c, *this, box, overlay::surfaceColor(overlay::Elevation::Tooltip));
    const float e = ease(Ease::Standard, tip_.alpha);
    const float rise = tip_.outStart < 0 ? (1 - e) * 4 : 0;   // rises in, fades out in place
    c.pushOpacity(e);
    c.pushTransform(D2D1::Matrix3x2F::Translation(0, rise));
    paintOverlaySurface(c, box, overlay::Elevation::Tooltip, tipMaterial_.get());
    c.text(layout.Get(), box.x + 10, box.y + (h - m.height) * 0.5f, col.fgPrimary);
    if (hintLayout)
        c.text(hintLayout.Get(), box.x + 10 + std::ceil(m.width) + kHintGap, box.y + (h - hm.height) * 0.5f, col.fgTertiary);
    c.popTransform();
    c.popLayer();
}

void Window::paintFocusRing(Canvas& c) {
    Widget* f = focus_;
    if (!f || !focusVisible_ || !inScope(f)) return;
    const FocusShape shape = f->focusShape();
    if (shape == FocusShape::None) return;
    for (const Widget* w = f; w; w = w->parent_)
        if (!w->visible_ || !w->enabled_) return;
    const Rect fr = f->toWindow(f->focusRect());
    if (fr.empty()) return;
    // Clip like the tree does (a row scrolled half out of its ScrollView shows only the visible part)...
    Rect clip = clientRect();
    for (const Widget* p = f->parent_; p; p = p->parent_)
        if (p->clipsChildren) clip = clip.intersect(p->toWindow(p->rect_));
    if (!fr.intersects(clip)) return;
    // ...but on a side where the widget itself is not cut, the ring may pass the clip edge by its own extent, so a
    // row flush with its list's edge still gets a complete ring.
    constexpr float kOffset = 2, kWidth = 2, kExtent = kOffset + kWidth + 1;
    const float l = fr.x >= clip.x ? fr.x - kExtent : clip.x;
    const float t = fr.y >= clip.y ? fr.y - kExtent : clip.y;
    const float r = fr.right() <= clip.right() ? fr.right() + kExtent : clip.right();
    const float b = fr.bottom() <= clip.bottom() ? fr.bottom() + kExtent : clip.bottom();
    const Rect allowed = Rect{l, t, r - l, b - t}.intersect(clientRect());
    if (allowed.empty()) return;
    const Color col = gfx::accent().base.mulAlpha(ringAlpha_.value());
    const float mid = kOffset + kWidth * 0.5f;   // the stroke is centered on its path
    c.pushClip(allowed);
    switch (shape) {
    case FocusShape::Circle: {
        const float d = std::min(fr.w, fr.h);
        c.strokeCircle({fr.cx(), fr.cy()}, d * 0.5f + mid, col, kWidth);
        break;
    }
    case FocusShape::Pill: c.strokePill(fr.inset(-mid), col, kWidth); break;
    default: {   // concentric with the widget's corner (gfx::radii().surface) once that is rounder than 2
        const float rr = gfx::radii().surface;
        c.strokeRounded(fr.inset(-mid), rr > 2 ? rr + mid : rr, col, kWidth);
        break;
    }
    }
    c.popClip();
}

bool Window::dispatchKey(const KeyEvent& e) {
    // Tab always belongs to the Window (text fields never swallow it).
    if (e.vk == VK_TAB && !e.ctrl && !e.alt) {
        if (!moveFocus(!e.shift)) {
            // A modal scope without tab stops (Menu) gets the key itself: Tab / Shift+Tab walk its items.
            if (Widget* scope = focusScope(); scope && scope != root_.get()) scope->onKeyDown(e);
        }
        return true;
    }
    const bool activation = (e.vk == VK_RETURN || e.vk == VK_SPACE) && !e.ctrl && !e.alt;
    const bool navigation = e.vk == VK_LEFT || e.vk == VK_RIGHT || e.vk == VK_UP || e.vk == VK_DOWN || e.vk == VK_HOME ||
                            e.vk == VK_END || e.vk == VK_PRIOR || e.vk == VK_NEXT;
    Widget* f = inScope(focus_) && shown(focus_) ? focus_ : nullptr;
    // A control focused by a mouse click takes no keys: Space still reaches the global play/pause etc.
    if (f && f->activatable() && !focusVisible_) f = nullptr;
    bool handled = false;
    const Widget* chainTop = nullptr;
    for (Widget* w = f; w && !handled; w = w->parent_) {
        handled = w->onKeyDown(e);
        if (!handled && w == f && activation && focusVisible_)
            handled = e.repeat ? f->activatable() : f->onActivate();   // holding Enter/Space never re-fires
        if (handled && w == f && navigation) {
            // Arrow keys inside a focused list / control are keyboard interaction: show the ring, follow it.
            if (!focusVisible_) {
                focusVisible_ = true;
                restartRing();
            }
            if (focus_) focus_->scrollIntoView();
        }
        chainTop = w;
    }
    if (handled && activation) {   // like a click: the keyboard-focus tooltip goes away
        tipWidget_ = nullptr;
        tipText_.clear();
    }
    if (!handled) {
        // The open modal overlay (Menu / Dialog), else the topmost overlay, unless it already saw the key above.
        Widget* scope = focusScope();
        Widget* target = scope != root_.get() ? scope : (!overlays_.empty() ? overlays_.back().widget.get() : nullptr);
        if (target && target != chainTop) handled = target->onKeyDown(e);
    }
    if (!handled && onKey) handled = onKey(e);
    if (!handled) handled = scrollByKey(e);
    return handled;
}

// Page keys nobody took (PageUp / PageDown / Home / End / Up / Down): the scroll view the user last clicked in, else
// the one under the pointer (innermost that can scroll), else the biggest one on screen (the page). A focused widget
// inside a ScrollView already offered them to it.
bool Window::scrollByKey(const KeyEvent& e) {
    if (e.ctrl || e.alt || e.shift) return false;
    if (e.vk != VK_PRIOR && e.vk != VK_NEXT && e.vk != VK_HOME && e.vk != VK_END && e.vk != VK_UP && e.vk != VK_DOWN)
        return false;
    for (Widget* start : {inScope(navStart_) ? navStart_ : nullptr, inScope(hover_) ? hover_ : nullptr}) {
        for (Widget* w = start; w; w = w->parent_)
            if (auto* sv = dynamic_cast<ScrollView*>(w); sv && sv->visible() && sv->onKeyDown(e)) return true;
    }
    if (focusScope() != root_.get() || !root_) return false;   // a modal overlay: not the page behind it
    ScrollView* best = nullptr;
    float bestArea = 0;
    std::function<void(Widget*)> walk = [&](Widget* w) {
        if (!w->visible()) return;
        auto* sv = dynamic_cast<ScrollView*>(w);
        if (const float area = sv ? sv->rect().w * sv->rect().h : 0; sv && sv->maxScroll() > 0 && area > bestArea) {
            best = sv;
            bestArea = area;
        }
        for (auto& c : w->children_) walk(c.get());
    };
    walk(root_.get());
    return best && best->onKeyDown(e);
}

void Window::refreshHover() {
    POINT pt;
    if (!GetCursorPos(&pt) || WindowFromPoint(pt) != hwnd_) return;
    ScreenToClient(hwnd_, &pt);
    WPARAM keys = 0;
    if (GetKeyState(VK_LBUTTON) < 0) keys |= MK_LBUTTON;
    if (GetKeyState(VK_RBUTTON) < 0) keys |= MK_RBUTTON;
    if (GetKeyState(VK_MBUTTON) < 0) keys |= MK_MBUTTON;
    if (GetKeyState(VK_SHIFT) < 0) keys |= MK_SHIFT;
    if (GetKeyState(VK_CONTROL) < 0) keys |= MK_CONTROL;
    PostMessageW(hwnd_, WM_MOUSEMOVE, keys, MAKELPARAM(pt.x, pt.y));
}

MouseEvent Window::makeEvent(Widget* target, Point windowPos, MouseButton b, WPARAM wp) const {
    MouseEvent e;
    e.windowPos = windowPos;
    e.pos = target ? target->fromWindow(windowPos) : windowPos;
    e.button = b;
    e.ctrl = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0;
    e.shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0;
    e.alt = GetKeyState(VK_MENU) < 0;
    return e;
}

void Window::simulateHover(Point windowPos) {
    simulatedHover_ = true;
    updateHover(hitTest(windowPos));
    if (hover_) hover_->onMouseMove(makeEvent(hover_, windowPos, MouseButton::Left, 0));
    invalidate();
}

void Window::onMouseMessage(UINT msg, WPARAM wp, LPARAM lp) {
    const Point p = toDip(lp);
    setOccluded(false);   // the pointer is over it: someone can see it
    switch (msg) {
    case WM_MOUSEMOVE: {
        simulatedHover_ = false;
        if (!trackingLeave_) {
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, hwnd_, 0};
            TrackMouseEvent(&tme);
            trackingLeave_ = true;
        }
        if (hold_.owned()) break;   // a press and hold took the gesture: its widget sees no more moves
        if (hold_.pending() && !hold_.move(p)) {   // moved past the slop: a click / drag after all
            holdWidget_ = nullptr;
            KillTimer(hwnd_, kHoldTimerId);
        }
        if (capture_) {
            capture_->onMouseMove(makeEvent(capture_, p, MouseButton::Left, wp));
            // Keep hover consistent with what's under the cursor for visual feedback.
            Widget* hit = hitTest(p);
            // The handler may have ended the capture (ReleaseCapture -> WM_CAPTURECHANGED, a modal loop).
            if (capture_) capture_->hovered_ = (hit == capture_);
        } else {
            Widget* hit = hitTest(p);
            updateHover(hit);
            if (hover_) hover_->onMouseMove(makeEvent(hover_, p, MouseButton::Left, wp));
        }
        break;
    }
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK: {
        const MouseButton b = buttonFor(msg, wp);
        if (hold_.owned()) break;   // another button while a press and hold runs: ignored
        if (hold_.pending()) {
            hold_.cancel();
            holdWidget_ = nullptr;
            KillTimer(hwnd_, kHoldTimerId);
        }
        Widget* hit = hitTest(p);
        updateHover(hit);
        tipWidget_ = nullptr;
        // Pointer interaction hides the keyboard focus ring; Tab then continues from the clicked spot.
        focusVisible_ = false;
        navStart_ = hit;
        lost_ = {};
        // Clicking anywhere that isn't focusable clears the text focus.
        if (focus_ && hit != focus_) setFocus(nullptr);
        bool handled = false;
        for (Widget* w = hit; w && !handled; w = w->parent_) {
            if (!w->enabled_) continue;
            MouseEvent e = makeEvent(w, p, b, wp);
            e.clicks = (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK) ? 2 : 1;
            pressing_ = w;
            const bool took = w->onMouseDown(e);
            const bool gone = !pressing_;   // forget() ran: the handler replaced the page that held w
            pressing_ = nullptr;
            if (gone) {
                handled = true;
                break;   // w (and maybe its parents) are freed: touch nothing of them
            }
            if (took) {
                handled = true;
                capture_ = w;
                w->pressed_ = true;
                SetCapture(hwnd_);
                // Still attached (a handler may have removed it: forget() already ran, it must not become focus_).
                if (w->focusable && w->window() == this) setFocus(w);
            }
        }
        if (!handled && (b == MouseButton::Back || b == MouseButton::Forward) && onNavButton) onNavButton(b);
        // A plain left press a widget took may become a press and hold (onHold).
        if (msg == WM_LBUTTONDOWN && onHold && capture_ && !(GET_KEYSTATE_WPARAM(wp) & (MK_CONTROL | MK_SHIFT)) &&
            GetKeyState(VK_MENU) >= 0) {
            hold_.delayMs = holdDelayMs;
            hold_.slop = holdSlop;
            hold_.press(p, frame::realNow());
            holdWidget_ = capture_;
            SetTimer(hwnd_, kHoldTimerId, static_cast<UINT>(std::max(1.0, holdDelayMs)), nullptr);
        }
        invalidate();
        break;
    }
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: {
        if (hold_.owned()) {
            if (msg != WM_LBUTTONUP) break;   // another button's release
            const bool ended = hold_.taken();
            hold_.release();
            releasePressed();   // (its press already ended when the hold fired)
            ReleaseCapture();
            updateHover(hitTest(p));
            if (ended && onHoldEnd) {
                const auto fn = onHoldEnd;
                fn();
            }
            invalidate();
            break;
        }
        if (hold_.pending()) {   // released before the hold: an ordinary click
            hold_.cancel();
            holdWidget_ = nullptr;
            KillTimer(hwnd_, kHoldTimerId);
        }
        if (Widget* w = capture_) {
            capture_ = nullptr;
            w->pressed_ = false;
            ReleaseCapture();
            w->onMouseUp(makeEvent(w, p, buttonFor(msg, wp), wp));
            updateHover(hitTest(p));
        }
        invalidate();
        break;
    }
    default: break;
    }
}

void Window::holdTimer() {
    KillTimer(hwnd_, kHoldTimerId);
    if (!hold_.pending()) return;
    const double now = frame::realNow();
    if (!hold_.due(now)) {   // WM_TIMER may come a little early: wait for the rest
        SetTimer(hwnd_, kHoldTimerId, static_cast<UINT>(std::max(1.0, std::ceil(hold_.remainingMs(now)))), nullptr);
        return;
    }
    Widget* w = holdWidget_;
    holdWidget_ = nullptr;
    if (!w || w != capture_ || !onHold) {
        hold_.cancel();
        return;
    }
    const auto fn = onHold;   // may change the hooks
    if (fn(w, hold_.origin())) {
        hold_.take();
        // The widget's press ends now: it sees a release outside itself (its press look eases back; no click, no drag
        // later). The window keeps the mouse capture, so the hold's own release still arrives.
        if (capture_ == w) releasePressed();
    } else {
        hold_.cancel();
    }
    invalidate();
}

void Window::releasePressed() {
    Widget* w = capture_;
    if (!w) return;
    capture_ = nullptr;
    w->pressed_ = false;
    w->onMouseUp(makeEvent(w, {-1e6f, -1e6f}, MouseButton::Left, 0));
}

void Window::cancelHold() {
    const bool owned = hold_.owned();
    hold_.cancel();
    holdWidget_ = nullptr;
    KillTimer(hwnd_, kHoldTimerId);
    if (owned) {
        releasePressed();
        ReleaseCapture();
    }
    invalidate();
}

void Window::endHold() {
    if (!hold_.taken()) return;
    hold_.finish();
    if (onHoldEnd) {
        const auto fn = onHoldEnd;
        fn();
    }
    invalidate();
}

LRESULT Window::hitTestNc(POINT screen) {
    if (fullscreen_) return HTCLIENT;   // no resize borders, no caption drag, no snap layouts
    POINT pt = screen;
    ScreenToClient(hwnd_, &pt);
    RECT rc;
    GetClientRect(hwnd_, &rc);
    if (options_.resizable && !isMaximized()) {
        const int border = GetSystemMetricsForDpi(SM_CXFRAME, GetDpiForWindow(hwnd_)) +
                           GetSystemMetricsForDpi(SM_CXPADDEDBORDER, GetDpiForWindow(hwnd_));
        const bool left = pt.x < border, right = pt.x >= rc.right - border;
        const bool top = pt.y < border, bottom = pt.y >= rc.bottom - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
    }
    const float s = scale();
    Widget* hit = hitTest({pt.x / s, pt.y / s});
    if (hit) {
        if (hit->isMaximizeButton && options_.resizable) return HTMAXBUTTON;
        if (hit->isDragRegion) return HTCAPTION;
    }
    return HTCLIENT;
}

LRESULT Window::handleMessage(UINT msg, WPARAM wp, LPARAM lp) {
    if (onMessage) onMessage(msg, wp, lp);
    switch (msg) {
    case WM_NCCALCSIZE:
        if (options_.customChrome && wp) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
            if (isMaximized()) {
                // A maximized window extends beyond the monitor by the frame size: pull the client back in.
                const UINT dpi = GetDpiForWindow(hwnd_);
                const int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                const int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                params->rgrc[0].left += fx;
                params->rgrc[0].right -= fx;
                params->rgrc[0].top += fy;
                params->rgrc[0].bottom -= fy;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST:
        if (options_.customChrome) return hitTestNc({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
        break;
    case WM_NCMOUSEMOVE:
        if (wp == HTMAXBUTTON) {
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE | TME_NONCLIENT, hwnd_, 0};
            TrackMouseEvent(&tme);
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd_, &pt);
            updateHover(hitTest({pt.x / scale(), pt.y / scale()}));
            maxButtonHot_ = true;
        } else if (maxButtonHot_) {
            maxButtonHot_ = false;
            updateHover(nullptr);
        }
        break;
    case WM_NCMOUSELEAVE:
        if (maxButtonHot_) {
            maxButtonHot_ = false;
            if (hover_) hover_->pressed_ = false;
            updateHover(nullptr);
        }
        break;
    case WM_NCLBUTTONDOWN:
        if (wp == HTMAXBUTTON) {
            if (hover_) hover_->pressed_ = true;
            invalidate();
            return 0;
        }
        break;
    case WM_NCLBUTTONUP:
        if (wp == HTMAXBUTTON) {
            if (hover_) hover_->pressed_ = false;
            toggleMaximize();
            return 0;
        }
        break;
    case WM_NCRBUTTONUP:
        if (wp == HTCAPTION) {   // system menu on right-click in the title bar
            HMENU menu = GetSystemMenu(hwnd_, FALSE);
            const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), 0,
                                            hwnd_, nullptr);
            if (cmd) PostMessageW(hwnd_, WM_SYSCOMMAND, cmd, 0);
            return 0;
        }
        break;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        // The layout needs minWidth x minHeight DIPs: zoomed in that is more pixels, but never more than the
        // monitor's work area (a 150 % zoom on a small screen must still fit).
        const float s = dpiScale() * zoom_;
        LONG w = static_cast<LONG>(options_.minWidth * s), h = static_cast<LONG>(options_.minHeight * s);
        if (MONITORINFO mi{sizeof mi}; hwnd_ && GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) {
            w = std::min(w, std::max(static_cast<LONG>(options_.minWidth * dpiScale()), mi.rcWork.right - mi.rcWork.left));
            h = std::min(h, std::max(static_cast<LONG>(options_.minHeight * dpiScale()), mi.rcWork.bottom - mi.rcWork.top));
        }
        mmi->ptMinTrackSize = {w, h};
        return 0;
    }
    case WM_DPICHANGED: {
        auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        gfx::Icons::clear();
        // The constructor's SetWindowPos can move a new window (mini player at its remembered spot) onto a
        // monitor with another DPI before target_ exists; the constructor's own resized() covers that case.
        if (target_) resized();
        return 0;
    }
    case WM_SIZE:
        if (target_) {
            const bool minimized = wp == SIZE_MINIMIZED;
            if (onMinimizeChanged) onMinimizeChanged(minimized);
            if (!minimized) {
                resized();
                frameNow();   // live resize runs a modal loop: paint synchronously
            }
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd_, &ps);
        EndPaint(hwnd_, &ps);
        frameNow();
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SHOWWINDOW:
        if (wp) setCloaked(cloakedNow(hwnd_));
        // Shown without a swap chain (never drawn, or the graphics were released while nothing was on screen): draw
        // the first frame now, before the window appears, rather than show an empty frame first. Restoring from the
        // taskbar needs no help: WM_SIZE draws synchronously.
        if (wp && lp == 0 && target_ && !target_->hasSwapChain() && !isMinimized()) frameNow();
        break;
    case WM_WINDOWPOSCHANGED:
        // Hidden (the tray, the main window behind the mini player): its swap chain goes once the window is off screen,
        // not with the idle release 30 s after the last window left the screen, which never comes while the mini player
        // is up. The two buffers are window-sized (31 MB of GPU memory for 1440 x 900 DIPs at 175 %); showing the
        // window again draws its first frame before it appears (WM_SHOWWINDOW above).
        if ((reinterpret_cast<const WINDOWPOS*>(lp)->flags & SWP_HIDEWINDOW) && target_ && target_->hasSwapChain())
            target_->release();
        // Moved, raised or resized: draw, and look again later whether it is covered.
        if (!(reinterpret_cast<const WINDOWPOS*>(lp)->flags & SWP_HIDEWINDOW)) setOccluded(false);
        break;
    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK || wp == WTS_SESSION_UNLOCK) {
            const bool locked = wp == WTS_SESSION_LOCK;
            if (locked != g_sessionLocked) {
                g_sessionLocked = locked;
                visibilityChanged();
            }
        }
        break;
    case WM_POWERBROADCAST:
        if (wp == PBT_POWERSETTINGCHANGE) {
            const auto* ps = reinterpret_cast<const POWERBROADCAST_SETTING*>(lp);
            if (ps && ps->PowerSetting == kConsoleDisplayState && ps->DataLength >= sizeof(DWORD)) {
                DWORD state = 1;   // 0 off, 1 on, 2 dimmed (still seen)
                memcpy(&state, ps->Data, sizeof state);
                if (const bool off = state == 0; off != g_displayOff) {
                    g_displayOff = off;
                    visibilityChanged();
                }
            }
            return TRUE;
        }
        break;
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
        placeImeWindows();   // then DefWindowProc: the composition window, the result as WM_CHARs
        break;
    case WM_SETTINGCHANGE:
        // Transparency effects ("ImmersiveColorSet") or high contrast (SPI_SETHIGHCONTRAST) changed: Mica follows.
        if (backdropWanted_) updateBackdrop();
        motion::refreshSystemAnimations();   // Windows' animation effects (SPI_SETCLIENTAREAANIMATION): ui/Micro
        break;
    case WM_ACTIVATE:
        active_ = LOWORD(wp) != WA_INACTIVE;
        if (active_) {
            setOccluded(false);   // brought to the front: draw at once
        } else {
            consumedVk_ = 0;   // its key-up goes to another window
            // Another window came to the front, maybe over this one: look once it has opened.
            coverCheckAt_ = std::min(coverCheckAt_, frame::realNow() + kCoverCheckMs / 4);
        }
        invalidate();
        break;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            Widget* w = capture_ ? capture_ : hover_;
            SetCursor(LoadCursorW(nullptr, w ? w->cursor() : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_LBUTTONDBLCLK: case WM_RBUTTONDBLCLK: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        onMouseMessage(msg, wp, lp);
        return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? TRUE : 0;
    case WM_MOUSELEAVE:
        trackingLeave_ = false;
        if (!capture_ && !simulatedHover_) updateHover(nullptr);
        return 0;
    case WM_TIMER:
        if (wp == kHoldTimerId) {
            holdTimer();
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd_ && hold_.state() != HoldGesture::State::Idle) {
            // Alt+Tab, a system dialog or the pressed widget went away: the hold ends here.
            const bool ended = hold_.taken(), owned = hold_.owned();
            hold_.cancel();
            holdWidget_ = nullptr;
            KillTimer(hwnd_, kHoldTimerId);
            if (Widget* w = owned ? capture_ : nullptr) {
                capture_ = nullptr;
                w->pressed_ = false;
                w->onMouseUp(makeEvent(w, {-1e6f, -1e6f}, MouseButton::Left, 0));
            }
            if (ended && onHoldEnd) {
                const auto fn = onHoldEnd;
                fn();
            }
        }
        if (capture_ && reinterpret_cast<HWND>(lp) != hwnd_) {
            capture_->pressed_ = false;
            capture_ = nullptr;
            invalidate();
        }
        return 0;
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
        if (msg == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) && onCtrlWheel &&
            onCtrlWheel(GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA)))
            return 0;
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd_, &pt);
        const Point p{pt.x / scale(), pt.y / scale()};
        const float delta = GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA);
        const float dy = msg == WM_MOUSEWHEEL ? delta : 0, dx = msg == WM_MOUSEHWHEEL ? delta : 0;
        for (Widget* w = hitTest(p); w; w = w->parent_) {
            if (w->enabled_ && w->onWheel(dy, dx, makeEvent(w, p, MouseButton::Middle, wp))) break;
        }
        invalidate();
        return 0;
    }
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        if (wp == VK_ESCAPE && hold_.taken()) {   // Esc ends a press and hold (its release is still swallowed)
            endHold();
            return 0;
        }
        KeyEvent e;
        e.vk = static_cast<UINT>(wp);
        e.ctrl = GetKeyState(VK_CONTROL) < 0;
        e.shift = GetKeyState(VK_SHIFT) < 0;
        e.alt = GetKeyState(VK_MENU) < 0;
        e.repeat = (lp & (1 << 30)) != 0;
        const bool activationKey = e.vk == VK_RETURN || e.vk == VK_SPACE;
        bool handled = false;
        if (e.repeat && activationKey && e.vk == consumedVk_) {
            // Holding Enter / Space after its press was handled (it may have opened a dialog whose field now has
            // focus) must not submit that field or type into it.
            handled = true;
        } else {
            try {
                handled = dispatchKey(e);
            } catch (const std::exception& ex) {   // a key handler must never unwind through the window procedure
                ST_LOG_ERROR("ui", "key handler failed: {}", ex.what());
                handled = true;
            }
            if (activationKey && !e.repeat) consumedVk_ = handled ? e.vk : 0;
        }
        if (handled) {
            // TranslateMessage already queued this key's WM_CHAR: a handled key must not also type (Space on a
            // focused button that opens a dialog would put a space into the dialog's text field).
            MSG pending;
            PeekMessageW(&pending, hwnd_, WM_CHAR, WM_CHAR, PM_REMOVE | PM_NOYIELD);
        }
        invalidate();
        if (handled) return 0;
        if (msg == WM_SYSKEYDOWN && e.vk != VK_F4) return 0;   // no menu-bar beep on Alt combos
        break;
    }
    case WM_KEYUP: case WM_SYSKEYUP:
        if (static_cast<UINT>(wp) == consumedVk_) consumedVk_ = 0;
        break;
    case WM_CHAR: {
        // Only a shown widget of the focus scope types (never one below an open modal overlay).
        Widget* f = inScope(focus_) && shown(focus_) ? focus_ : nullptr;
        if (f && wp >= 32 && f->onChar(static_cast<wchar_t>(wp))) {
            invalidate();
            return 0;
        }
        if (f && (wp == 8 || wp == 13 || wp == 27 || wp == 1 || wp == 3 || wp == 22 || wp == 24 || wp == 26)) {
            f->onChar(static_cast<wchar_t>(wp));
            invalidate();
            return 0;
        }
        return 0;
    }
    case WM_CLOSE:
        if (onCloseRequested) {
            onCloseRequested();
            return 0;
        }
        break;
    case WM_DESTROY:
        if (onDestroyed) onDestroyed();
        return 0;
    default: break;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

} // namespace st::ui
