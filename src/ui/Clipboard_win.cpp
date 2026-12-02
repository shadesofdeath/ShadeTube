#include "ui/Clipboard.h"

#include "ui/Window.h"

#include <windows.h>

#include <cstring>

namespace st::ui::clipboard {

void setText(Window* owner, const std::wstring& s) {
    if (!OpenClipboard(owner ? owner->hwnd() : nullptr)) return;
    EmptyClipboard();
    const size_t bytes = (s.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        memcpy(GlobalLock(h), s.c_str(), bytes);
        GlobalUnlock(h);
        SetClipboardData(CF_UNICODETEXT, h);
    }
    CloseClipboard();
}

void readText(Window* owner, std::function<void(std::wstring text)> done) {
    std::wstring out;
    if (OpenClipboard(owner ? owner->hwnd() : nullptr)) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                out = p;
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
    }
    if (done) done(std::move(out));
}

} // namespace st::ui::clipboard
