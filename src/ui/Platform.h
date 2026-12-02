#pragma once
// The few Win32 names the widget API speaks in: virtual-key codes (KeyEvent::vk), cursor ids (Widget::cursor()) and
// show commands (Window::show()). On Windows this is <windows.h> itself. Elsewhere the same names are plain constants
// with Windows' values, so widgets and pages compare keys and pick cursors with one spelling everywhere; the Linux
// window (Window_gtk.cpp) translates GDK key values into these codes and these cursor ids into GDK cursors.
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>

#ifndef ST_WIN32_UI_NAMES
#define ST_WIN32_UI_NAMES

using UINT = unsigned int;
using LPCWSTR = const wchar_t*;

// ---- virtual-key codes (winuser.h) ----
inline constexpr UINT VK_LBUTTON = 0x01, VK_RBUTTON = 0x02, VK_CANCEL = 0x03, VK_MBUTTON = 0x04, VK_XBUTTON1 = 0x05,
                      VK_XBUTTON2 = 0x06, VK_BACK = 0x08, VK_TAB = 0x09, VK_CLEAR = 0x0C, VK_RETURN = 0x0D,
                      VK_SHIFT = 0x10, VK_CONTROL = 0x11, VK_MENU = 0x12, VK_PAUSE = 0x13, VK_CAPITAL = 0x14,
                      VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_PRIOR = 0x21, VK_NEXT = 0x22, VK_END = 0x23,
                      VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28,
                      VK_SELECT = 0x29, VK_PRINT = 0x2A, VK_EXECUTE = 0x2B, VK_SNAPSHOT = 0x2C, VK_INSERT = 0x2D,
                      VK_DELETE = 0x2E, VK_HELP = 0x2F, VK_LWIN = 0x5B, VK_RWIN = 0x5C, VK_APPS = 0x5D,
                      VK_SLEEP = 0x5F, VK_NUMPAD0 = 0x60, VK_NUMPAD1 = 0x61, VK_NUMPAD2 = 0x62, VK_NUMPAD3 = 0x63,
                      VK_NUMPAD4 = 0x64, VK_NUMPAD5 = 0x65, VK_NUMPAD6 = 0x66, VK_NUMPAD7 = 0x67, VK_NUMPAD8 = 0x68,
                      VK_NUMPAD9 = 0x69, VK_MULTIPLY = 0x6A, VK_ADD = 0x6B, VK_SEPARATOR = 0x6C, VK_SUBTRACT = 0x6D,
                      VK_DECIMAL = 0x6E, VK_DIVIDE = 0x6F, VK_F1 = 0x70, VK_F2 = 0x71, VK_F3 = 0x72, VK_F4 = 0x73,
                      VK_F5 = 0x74, VK_F6 = 0x75, VK_F7 = 0x76, VK_F8 = 0x77, VK_F9 = 0x78, VK_F10 = 0x79,
                      VK_F11 = 0x7A, VK_F12 = 0x7B, VK_F13 = 0x7C, VK_F14 = 0x7D, VK_F15 = 0x7E, VK_F16 = 0x7F,
                      VK_F17 = 0x80, VK_F18 = 0x81, VK_F19 = 0x82, VK_F20 = 0x83, VK_F21 = 0x84, VK_F22 = 0x85,
                      VK_F23 = 0x86, VK_F24 = 0x87, VK_NUMLOCK = 0x90, VK_SCROLL = 0x91, VK_LSHIFT = 0xA0,
                      VK_RSHIFT = 0xA1, VK_LCONTROL = 0xA2, VK_RCONTROL = 0xA3, VK_LMENU = 0xA4, VK_RMENU = 0xA5,
                      VK_BROWSER_BACK = 0xA6, VK_BROWSER_FORWARD = 0xA7, VK_BROWSER_REFRESH = 0xA8,
                      VK_BROWSER_STOP = 0xA9, VK_BROWSER_SEARCH = 0xAA, VK_BROWSER_FAVORITES = 0xAB,
                      VK_BROWSER_HOME = 0xAC, VK_VOLUME_MUTE = 0xAD, VK_VOLUME_DOWN = 0xAE, VK_VOLUME_UP = 0xAF,
                      VK_MEDIA_NEXT_TRACK = 0xB0, VK_MEDIA_PREV_TRACK = 0xB1, VK_MEDIA_STOP = 0xB2,
                      VK_MEDIA_PLAY_PAUSE = 0xB3, VK_OEM_1 = 0xBA, VK_OEM_PLUS = 0xBB, VK_OEM_COMMA = 0xBC,
                      VK_OEM_MINUS = 0xBD, VK_OEM_PERIOD = 0xBE, VK_OEM_2 = 0xBF, VK_OEM_3 = 0xC0, VK_OEM_4 = 0xDB,
                      VK_OEM_5 = 0xDC, VK_OEM_6 = 0xDD, VK_OEM_7 = 0xDE, VK_OEM_8 = 0xDF, VK_OEM_102 = 0xE2;

// ---- cursor ids (MAKEINTRESOURCE values of winuser.h) ----
#define ST_CURSOR_ID(n) (reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(n)))
inline const LPCWSTR IDC_ARROW = ST_CURSOR_ID(32512), IDC_IBEAM = ST_CURSOR_ID(32513), IDC_WAIT = ST_CURSOR_ID(32514),
                     IDC_CROSS = ST_CURSOR_ID(32515), IDC_SIZENWSE = ST_CURSOR_ID(32642),
                     IDC_SIZENESW = ST_CURSOR_ID(32643), IDC_SIZEWE = ST_CURSOR_ID(32644),
                     IDC_SIZENS = ST_CURSOR_ID(32645), IDC_SIZEALL = ST_CURSOR_ID(32646), IDC_NO = ST_CURSOR_ID(32648),
                     IDC_HAND = ST_CURSOR_ID(32649), IDC_APPSTARTING = ST_CURSOR_ID(32650),
                     IDC_HELP = ST_CURSOR_ID(32651);
#undef ST_CURSOR_ID

// ---- show commands (ShowWindow) ----
inline constexpr int SW_HIDE = 0, SW_SHOWNORMAL = 1, SW_SHOWMINIMIZED = 2, SW_SHOWMAXIMIZED = 3, SW_SHOWNOACTIVATE = 4,
                     SW_SHOW = 5, SW_MINIMIZE = 6, SW_SHOWMINNOACTIVE = 7, SW_SHOWNA = 8, SW_RESTORE = 9;
inline constexpr int CW_USEDEFAULT = static_cast<int>(0x80000000u);

// ---- screen geometry (windef.h): pixel points and rectangles (the mini player's layout arithmetic) ----
using LONG = long;
// WM_SIZING edges (the square mini player's resize grips).
inline constexpr int WMSZ_LEFT = 1, WMSZ_RIGHT = 2, WMSZ_TOP = 3, WMSZ_TOPLEFT = 4, WMSZ_TOPRIGHT = 5, WMSZ_BOTTOM = 6,
                     WMSZ_BOTTOMLEFT = 7, WMSZ_BOTTOMRIGHT = 8;
struct POINT {
    long x, y;
};
struct RECT {
    long left, top, right, bottom;
};

// ---- UTF-16 surrogates (winnls.h). wchar_t holds a whole code point here: text never has them, the checks stay. ----
#define IS_HIGH_SURROGATE(c) (static_cast<uint32_t>(c) >= 0xD800u && static_cast<uint32_t>(c) <= 0xDBFFu)
#define IS_LOW_SURROGATE(c) (static_cast<uint32_t>(c) >= 0xDC00u && static_cast<uint32_t>(c) <= 0xDFFFu)

#endif // ST_WIN32_UI_NAMES

// The desktop's settings the widgets follow (Platform_gtk.cpp: GtkSettings / GSettings; defaults before GTK is up).
namespace st::ui::sys {
double caretBlinkMs();       // half a blink period in ms (GtkSettings gtk-cursor-blink-time / 2); 0 = no blinking
double caretTimeoutMs();     // how long the caret blinks after the last input (gtk-cursor-blink-timeout)
int wheelScrollLines();      // lines per wheel notch (3: GTK has no such setting)
bool clientAnimations();     // gtk-enable-animations (GNOME: Accessibility > Reduce animation)
bool highContrast();         // a high-contrast theme (org.gnome.desktop.a11y.interface high-contrast)
bool transparencyEffects();  // translucent surfaces wanted (no setting on GNOME: on unless high contrast)
// GetKeyState(vk) < 0 for the modifiers and mouse buttons (VK_CONTROL / SHIFT / MENU / LWIN, VK_LBUTTON / RBUTTON /
// MBUTTON): their state at the window's latest input event (Window_gtk.cpp keeps it).
bool keyDown(UINT vk);
// The character the key with virtual-key code `vk` types on the keyboard layout of the latest key press (`shift`: with
// Shift held), as MapVirtualKeyW / ToUnicodeEx tell on Windows: letters and digits are their own; the punctuation
// keys (VK_OEM_*) are looked up by position. 0 = none (a named key, a dead key, no display yet).
wchar_t keyChar(UINT vk, bool shift);
} // namespace st::ui::sys
#endif
