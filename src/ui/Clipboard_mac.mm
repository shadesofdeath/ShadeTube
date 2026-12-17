#include "ui/Clipboard.h"

// Native macOS pasteboard clipboard using AppKit NSPasteboard.

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Bitmap.h"

#import <AppKit/AppKit.h>

#include <exception>
#include <utility>
#include <vector>

namespace st::ui::clipboard {

void setText(Window*, const std::wstring& text) {
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        const std::string utf8 = toUtf8(text);
        NSString* ns = [NSString stringWithUTF8String:utf8.c_str()] ?: @"";
        [pb setString:ns forType:NSPasteboardTypeString];
    }
}

void readText(Window*, std::function<void(std::wstring text)> done) {
    std::wstring out;
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        if (NSString* ns = [pb stringForType:NSPasteboardTypeString]) {
            if (const char* u = ns.UTF8String) out = toWide(u);
        }
    }
    if (!done) return;
    Dispatcher::post([fn = std::move(done), text = std::move(out)]() mutable {
        try {
            fn(std::move(text));
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "clipboard paste handler failed: {}", e.what());
        }
    });
}

bool setImage(const uint8_t* bgra, int width, int height, int stride) {
    if (!bgra || width <= 0 || height <= 0 || stride < width * 4) return false;
    gfx::Pixels px;
    px.width = width;
    px.height = height;
    px.stride = width * 4;
    px.bgra.resize(static_cast<size_t>(px.stride) * static_cast<size_t>(height));
    for (int y = 0; y < height; ++y) {
        std::copy_n(bgra + static_cast<size_t>(y) * stride, static_cast<size_t>(px.stride),
                    px.bgra.data() + static_cast<size_t>(y) * px.stride);
    }
    const auto png = gfx::encodePng(px, false);
    if (png.empty()) return false;
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        NSData* data = [NSData dataWithBytes:png.data() length:png.size()];
        return [pb setData:data forType:NSPasteboardTypePNG] == YES;
    }
}

} // namespace st::ui::clipboard
