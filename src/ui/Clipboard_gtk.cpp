#include "ui/Clipboard.h"

// The clipboard on Linux: the display's GdkClipboard (Wayland's data device or X11's CLIPBOARD selection). Setting
// content makes this process its owner; reading may ask another process, so it completes in a callback.

#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Window.h"

#include <gtk/gtk.h>

#include <memory>
#include <vector>

namespace st::ui::clipboard {

namespace {

GdkClipboard* clipboardFor(Window* owner) {
    if (!gtk_is_initialized()) return nullptr;
    GdkDisplay* d = nullptr;
    if (owner && owner->gtkWindow()) d = gtk_widget_get_display(static_cast<GtkWidget*>(owner->gtkWindow()));
    if (!d) d = gdk_display_get_default();
    return d ? gdk_display_get_clipboard(d) : nullptr;
}

} // namespace

void setText(Window* owner, const std::wstring& text) {
    if (GdkClipboard* cb = clipboardFor(owner)) gdk_clipboard_set_text(cb, toUtf8(text).c_str());
}

void readText(Window* owner, std::function<void(std::wstring text)> done) {
    GdkClipboard* cb = clipboardFor(owner);
    if (!cb) {
        if (done) done({});
        return;
    }
    auto* fn = new std::function<void(std::wstring)>(std::move(done));
    gdk_clipboard_read_text_async(
        cb, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer data) {
            std::unique_ptr<std::function<void(std::wstring)>> cbFn(static_cast<std::function<void(std::wstring)>*>(data));
            GError* err = nullptr;
            char* text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), res, &err);
            std::wstring out;
            if (text) {
                out = toWide(text);
                g_free(text);
            } else if (err) {
                ST_LOG_DEBUG("ui", "clipboard read: {}", err->message);
            }
            if (err) g_error_free(err);
            try {
                if (*cbFn) (*cbFn)(std::move(out));
            } catch (const std::exception& e) {
                ST_LOG_ERROR("ui", "clipboard paste handler failed: {}", e.what());
            }
        },
        fn);
}

bool setImage(const uint8_t* bgra, int width, int height, int stride) {
    GdkClipboard* cb = clipboardFor(nullptr);
    if (!cb || !bgra || width <= 0 || height <= 0) return false;
    GBytes* bytes = g_bytes_new(bgra, static_cast<size_t>(stride) * height);
    // Cairo's ARGB32 in memory order on a little-endian machine: B, G, R, A, premultiplied.
    GdkTexture* tex = gdk_memory_texture_new(width, height, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, bytes, static_cast<size_t>(stride));
    g_bytes_unref(bytes);
    if (!tex) return false;
    gdk_clipboard_set_texture(cb, tex);
    g_object_unref(tex);
    return true;
}

} // namespace st::ui::clipboard
