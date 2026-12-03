#pragma once
// The system clipboard's text (and, on Linux, an image). Windows (Clipboard_win.cpp): CF_UNICODETEXT through the
// owner's HWND, read at once. Linux (Clipboard_gtk.cpp): the display's GdkClipboard; another process may own the
// content, so a read is asynchronous there and `done` runs later on the UI thread (or never, if the window goes away
// first: guard what it touches).
#include <cstdint>
#include <functional>
#include <string>

namespace st::ui {

class Window;

namespace clipboard {

void setText(Window* owner, const std::wstring& text);
void readText(Window* owner, std::function<void(std::wstring text)> done);
#ifndef _WIN32
// An image (premultiplied BGRA), offered as image/png and the other formats GDK converts a texture to.
bool setImage(const uint8_t* bgra, int width, int height, int stride);
#endif

} // namespace clipboard
} // namespace st::ui
