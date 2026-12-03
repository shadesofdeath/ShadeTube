// Linux side of app/SystemOpen.h: GTK's launchers (the OpenURI portal in a Flatpak, the desktop's default apps and
// org.freedesktop.FileManager1 otherwise).
#include "app/SystemOpen.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <gtk/gtk.h>

#include <string>

namespace st::app::sysopen {
namespace {

constexpr const char* kTag = "open";

// The window the launcher's dialogs / portal requests belong to: the active one of ours, if any.
GtkWindow* activeWindow() {
    GListModel* list = gtk_window_get_toplevels();
    GtkWindow* found = nullptr;
    const guint n = list ? g_list_model_get_n_items(list) : 0;
    for (guint i = 0; i < n && !found; ++i) {
        auto* w = GTK_WINDOW(g_list_model_get_item(list, i));
        if (gtk_window_is_active(w)) found = w;
        g_object_unref(w);
    }
    return found;
}

void logResult(GObject* src, GAsyncResult* res, const char* what,
               gboolean (*finish)(GObject*, GAsyncResult*, GError**)) {
    GError* err = nullptr;
    if (!finish(src, res, &err)) {
        ST_LOG_WARN(kTag, "{} failed: {}", what, err ? err->message : "?");
        if (err) g_error_free(err);
    }
}

void launchUri(const std::string& uri) {
    if (uri.empty()) return;
    // Windows' Settings pages (ms-settings:sound...) have no Linux counterpart: the UI hides their links, any left
    // over are dropped here instead of reaching an "unknown scheme" dialog.
    if (g_ascii_strncasecmp(uri.c_str(), "ms-settings:", 12) == 0) {
        ST_LOG_INFO(kTag, "{} not opened (a Windows settings page)", uri);
        return;
    }
    if (!gdk_display_get_default()) {   // no GTK display (yet): GIO's default handler
        GError* err = nullptr;
        if (!g_app_info_launch_default_for_uri(uri.c_str(), nullptr, &err)) {
            ST_LOG_WARN(kTag, "opening a URI failed: {}", err ? err->message : "?");
            if (err) g_error_free(err);
        }
        return;
    }
    GtkUriLauncher* l = gtk_uri_launcher_new(uri.c_str());
    gtk_uri_launcher_launch(
        l, activeWindow(), nullptr,
        [](GObject* src, GAsyncResult* res, gpointer) {
            logResult(src, res, "opening a URI", [](GObject* s, GAsyncResult* r, GError** e) {
                return gtk_uri_launcher_launch_finish(GTK_URI_LAUNCHER(s), r, e);
            });
        },
        nullptr);
    g_object_unref(l);   // the launch keeps its own reference
}

void launchFile(std::wstring_view file, bool containing) {
    const std::string p = toUtf8(file);
    if (p.empty()) return;
    // ShellExecuteW opens a URL handed to path() too (pages pass links through openPath): the same here.
    if (!containing && p.front() != '/' && g_uri_peek_scheme(p.c_str())) {   // the scheme is interned: not freed
        launchUri(p);
        return;
    }
    GFile* f = g_file_new_for_path(p.c_str());
    if (!gdk_display_get_default()) {
        GFile* target = containing ? g_file_get_parent(f) : g_object_ref(f);
        if (target) {
            gchar* uri = g_file_get_uri(target);
            g_app_info_launch_default_for_uri(uri, nullptr, nullptr);
            g_free(uri);
            g_object_unref(target);
        }
        g_object_unref(f);
        return;
    }
    GtkFileLauncher* l = gtk_file_launcher_new(f);
    g_object_unref(f);
    if (containing) {
        gtk_file_launcher_open_containing_folder(
            l, activeWindow(), nullptr,
            [](GObject* src, GAsyncResult* res, gpointer) {
                logResult(src, res, "showing a file", [](GObject* s, GAsyncResult* r, GError** e) {
                    return gtk_file_launcher_open_containing_folder_finish(GTK_FILE_LAUNCHER(s), r, e);
                });
            },
            nullptr);
    } else {
        gtk_file_launcher_launch(
            l, activeWindow(), nullptr,
            [](GObject* src, GAsyncResult* res, gpointer) {
                logResult(src, res, "opening a file", [](GObject* s, GAsyncResult* r, GError** e) {
                    return gtk_file_launcher_launch_finish(GTK_FILE_LAUNCHER(s), r, e);
                });
            },
            nullptr);
    }
    g_object_unref(l);
}

} // namespace

void url(std::wstring_view uri) { launchUri(toUtf8(uri)); }
void url(std::string_view uri) { launchUri(std::string(uri)); }
void path(std::wstring_view file) { launchFile(file, false); }
void folder(std::wstring_view dir) { launchFile(dir, false); }
void reveal(std::wstring_view file) { launchFile(file, true); }

} // namespace st::app::sysopen
