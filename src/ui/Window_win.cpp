#include "ui/Window.h"

// ui::Window on Windows: the Win32 window (custom chrome over the DWM frame, Mica, occlusion, IME placement), its
// Direct2D target and the window procedure. The platform-neutral half is Window.cpp.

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
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <typeinfo>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "imm32.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace st::ui {

using gfx::ComPtr;

namespace {
bool shown(const Widget* w) {
    for (; w; w = w->parent())
        if (!w->visible()) return false;
    return true;
}
} // namespace

namespace {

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
// While Mica is on: the frame is put back every few seconds (checkFrame). Theming tools (Mica For Everyone and the
// like) extend the DWM frame of every window from outside, at times of their own choosing; DWM then draws its caption
// buttons behind the window, and the translucent title bar shows them next to ours (issue #4). Tools that do it from
// inside the process cannot be undone: the window then uses DWM's buttons instead of its own (issue #6).
constexpr UINT_PTR kFrameGuardTimerId = 0x46726D47;
constexpr UINT kFrameGuardMs = 2000;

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
    themeCorners_ = options.themeCorners;
    applyCorners();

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
    if (!on) checkFrame();   // opaque from the next frame: the window's own caption buttons again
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
    // Opaque, the window covers whatever DWM draws behind it; translucent, an extended frame's caption buttons show.
    if (on) {
        checkFrame();
        SetTimer(hwnd_, kFrameGuardTimerId, kFrameGuardMs, nullptr);
    } else {
        KillTimer(hwnd_, kFrameGuardTimerId);
    }
}

// Dev (SHADETUBE_FRAME_TEST=extend): unextendFrame extends instead and frameFunctionHooked says yes, as with a theming
// mod that hooks DwmExtendFrameIntoClientArea in the process (issue #6), to see the system caption buttons take over.
static bool frameTestExtend() {
    static const bool on = [] {
        wchar_t v[16]{};
        return GetEnvironmentVariableW(L"SHADETUBE_FRAME_TEST", v, 16) > 0 && std::wstring_view(v) == L"extend";
    }();
    return on;
}

// Whether DwmExtendFrameIntoClientArea starts with a jump out of the system's code: an inline hook (Windhawk mods set
// them), which can turn the margins the window asks for into others.
static bool frameFunctionHooked() {
    if (frameTestExtend()) return true;
    HMODULE dwm = GetModuleHandleW(L"dwmapi.dll");
    const auto* f = dwm ? reinterpret_cast<const uint8_t*>(GetProcAddress(dwm, "DwmExtendFrameIntoClientArea")) : nullptr;
    if (!f) return false;
    uintptr_t target = 0;
    const auto rel32 = [](const uint8_t* p) { int32_t v; std::memcpy(&v, p, 4); return static_cast<intptr_t>(v); };
    const auto abs64 = [](const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return static_cast<uintptr_t>(v); };
    if (f[0] == 0xE9) target = reinterpret_cast<uintptr_t>(f + 5 + rel32(f + 1));                       // jmp rel32
    else if (f[0] == 0xEB) target = reinterpret_cast<uintptr_t>(f + 2 + static_cast<int8_t>(f[1]));   // jmp rel8
    else if (f[0] == 0xFF && f[1] == 0x25) target = abs64(f + 6 + rel32(f + 2));                       // jmp [rip+x]
    else if (f[0] == 0x48 && f[1] == 0xFF && f[2] == 0x25) target = abs64(f + 7 + rel32(f + 3));
    else if (f[0] == 0x48 && f[1] == 0xB8 && f[10] == 0xFF && f[11] == 0xE0) target = abs64(f + 2);   // mov rax; jmp rax
    else return false;   // an ordinary prologue
    // Into a module in the system folder (a forwarder) is no hook; into memory of no module, or another module, is.
    HMODULE owner = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(target), &owner))
        return true;
    wchar_t path[MAX_PATH]{}, sys[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    return !GetModuleFileNameW(owner, path, MAX_PATH) || n == 0 || _wcsnicmp(path, sys, n) != 0;
}

void Window::unextendFrame() {
    // Setting the margins is the only way to know them (a no-op when nobody changed them).
    if (!options_.customChrome) return;
    const MARGINS none{}, all{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd_, frameTestExtend() ? &all : &none);
}

void Window::checkFrame() {
    if (!options_.customChrome || !IsWindowVisible(hwnd_) || IsIconic(hwnd_)) return;
    RECT b{}, wr{};
    bool system = false;
    if (backdropOn_ && !fullscreen_ && GetWindowRect(hwnd_, &wr) &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd_, DWMWA_CAPTION_BUTTON_BOUNDS, &b, sizeof b)) && b.right > b.left) {
        unextendFrame();   // a tool that extends the frame from outside (Mica For Everyone, issue #4): undone here
        // Still extended right after unextendFrame: something inside the process extends it again on every call
        // (Windhawk's Translucent Windows hooks DwmExtendFrameIntoClientArea, issue #6). DWM's buttons then show
        // through the translucent title bar and become the window's: the title bar leaves out its own
        // (systemCaptionWidth) and they work as on a standard frame. DWM's hit test finds them only while the frame is
        // extended over them, but not on a maximized window (the client is inset there): then what was seen before
        // holds, or, from a window first shown maximized, the hook itself.
        if (!isMaximized()) {
            LRESULT ht = 0;
            const int x = wr.left + b.right - (b.right - b.left) / 6, y = wr.top + (b.top + b.bottom) / 2;   // close
            system = DwmDefWindowProc(hwnd_, WM_NCHITTEST, 0, MAKELPARAM(x, y), &ht) && ht == HTCLOSE;
        } else {
            system = systemCaption_ > 0 || frameFunctionHooked();
        }
    }
    float width = 0;
    if (system) {
        POINT origin{0, 0};
        ClientToScreen(hwnd_, &origin);
        captionButtons_ = {wr.left + b.left - origin.x, wr.top + b.top - origin.y, wr.left + b.right - origin.x,
                           wr.top + b.bottom - origin.y};
        RECT cr;
        GetClientRect(hwnd_, &cr);
        width = std::max(1.f, static_cast<float>(cr.right - captionButtons_.left) / scale());
    }
    if (std::abs(width - systemCaption_) < 0.5f) return;
    if ((width > 0) != (systemCaption_ > 0))
        ST_LOG_INFO("ui", "caption buttons: {}", width > 0 ? "the system's (the DWM frame stays extended)" : "own");
    systemCaption_ = width;
    relayoutAll();
    invalidate();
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
        // Back to its corners: "Köşe yuvarlaklığı"'s for a themeCorners window, else DWM's default.
        const DWORD corners = themeCorners_ ? static_cast<DWORD>(gfx::corners::dwmPreference(gfx::Theme::get().cornerRadius()))
                                            : 0 /* DWMWCP_DEFAULT */;
        DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corners, sizeof corners);
        SetWindowPos(hwnd_, nullptr, savedRect_.left, savedRect_.top, savedRect_.right - savedRect_.left,
                     savedRect_.bottom - savedRect_.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        if (savedMaximized_) SendMessageW(hwnd_, WM_SYSCOMMAND, SC_MAXIMIZE, 0);
    }
    ST_LOG_INFO("ui", "window {} full screen", on ? "enters" : "leaves");
    invalidate();
}

// Windows 11 (build 22000+) rounds top-level windows by the radius of their DWMWA_WINDOW_CORNER_PREFERENCE (scaled with
// the monitor's DPI; the user zoom is ours, so fewer / more DIPs): a themeCorners window's follows "Köşe yuvarlaklığı"
// (0 / 4 / 8 px), another one has DWM's default (8 px). A maximized window and the full screen (DWMWCP_DONOTROUND) are
// square, and Windows 10 never rounds.
float Window::cornerRadius() const {
    if (!hwnd_ || windowsBuild() < 22000 || fullscreen_ || isMaximized()) return 0.f;
    const float px = themeCorners_ ? gfx::corners::dwmRadius(gfx::Theme::get().cornerRadius()) : 8.f;
    return px * dpiScale() / scale();
}

// With its custom chrome (WM_NCCALCSIZE) Windows 11 leaves the main window square unless it is asked for a radius.
void Window::applyCorners() {
    if (!hwnd_ || !themeCorners_ || fullscreen_) return;
    const DWORD pref = static_cast<DWORD>(gfx::corners::dwmPreference(gfx::Theme::get().cornerRadius()));
    DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &pref, sizeof pref);
    invalidate();
}

void Window::cornersChanged() {
    for (Window* w : allWindows()) w->applyCorners();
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
            startHoldTimer(holdDelayMs);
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
    if (systemCaption_ > 0) {   // DWM's caption buttons (checkFrame): HTMINBUTTON / HTMAXBUTTON / HTCLOSE
        LRESULT ht = 0;
        if (DwmDefWindowProc(hwnd_, WM_NCHITTEST, 0, MAKELPARAM(screen.x, screen.y), &ht)) return ht;
        // Maximized, DWM draws them but leaves the hit test to the window: three equal buttons.
        const RECT& cb = captionButtons_;
        if (pt.x >= cb.left && pt.x < cb.right && pt.y < cb.bottom && cb.right > cb.left) {
            const int third = (pt.x - cb.left) * 3 / (cb.right - cb.left);
            return third == 0 ? HTMINBUTTON : third == 1 ? HTMAXBUTTON : HTCLOSE;
        }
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
    // HTMAXBUTTON is the title bar's own maximize button (Windows 11 snap layouts) unless DWM's caption buttons are the
    // window's (checkFrame): theirs work through DefWindowProc as on a standard frame.
    case WM_NCMOUSEMOVE:
        if (systemCaption_ > 0) break;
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
        if (wp == HTMAXBUTTON && systemCaption_ <= 0) {
            if (hover_) hover_->pressed_ = true;
            invalidate();
            return 0;
        }
        break;
    case WM_NCLBUTTONUP:
        if (wp == HTMAXBUTTON && systemCaption_ <= 0) {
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
        if (backdropOn_) checkFrame();   // DWM's caption buttons (if they are the window's) have another size
        return 0;
    }
    case WM_SIZE:
        if (target_) {
            const bool minimized = wp == SIZE_MINIMIZED;
            if (onMinimizeChanged) onMinimizeChanged(minimized);
            if (!minimized) {
                resized();
                if (systemCaption_ > 0) checkFrame();   // DWM's caption buttons move with maximize / restore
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
            if (backdropOn_) checkFrame();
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
        if (wp == kFrameGuardTimerId) {
            checkFrame();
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

MouseEvent Window::makeEvent(Widget* target, Point windowPos, MouseButton b, uintptr_t wp) const {
    MouseEvent e;
    e.windowPos = windowPos;
    e.pos = target ? target->fromWindow(windowPos) : windowPos;
    e.button = b;
    e.ctrl = (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) != 0;
    e.shift = (GET_KEYSTATE_WPARAM(wp) & MK_SHIFT) != 0;
    e.alt = GetKeyState(VK_MENU) < 0;
    return e;
}

void Window::releaseMouseCapture() { ReleaseCapture(); }

void Window::startHoldTimer(double ms) { SetTimer(hwnd_, kHoldTimerId, static_cast<UINT>(std::max(1.0, ms)), nullptr); }

void Window::stopHoldTimer() { KillTimer(hwnd_, kHoldTimerId); }

} // namespace st::ui
