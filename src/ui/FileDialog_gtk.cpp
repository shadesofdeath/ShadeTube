#include "ui/FileDialog.h"

// GtkFileDialog, run modally: the async call plus a nested GMainLoop that ends in its callback. The frame pump and
// the Dispatcher keep running meanwhile (they are sources of the same default context), as the app's windows keep
// painting behind Windows' modal dialog.

#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Window.h"

#include <gtk/gtk.h>

namespace st::ui::filedialog {

namespace {

enum class Kind { Save, Open, OpenMany, Folder };

struct Wait {
    GMainLoop* loop = nullptr;
    std::vector<std::filesystem::path> paths;
};

std::filesystem::path pathOf(GFile* file) {
    std::filesystem::path out;
    if (!file) return out;
    if (char* p = g_file_get_path(file)) {
        out = p;
        g_free(p);
    }
    return out;
}

void finished(GObject* source, GAsyncResult* res, gpointer data, Kind kind) {
    auto* w = static_cast<Wait*>(data);
    auto* dlg = GTK_FILE_DIALOG(source);
    GError* err = nullptr;
    if (kind == Kind::OpenMany) {
        if (GListModel* list = gtk_file_dialog_open_multiple_finish(dlg, res, &err)) {
            const guint n = g_list_model_get_n_items(list);
            for (guint i = 0; i < n; ++i) {
                auto* f = static_cast<GFile*>(g_list_model_get_item(list, i));
                if (auto p = pathOf(f); !p.empty()) w->paths.push_back(std::move(p));
                g_object_unref(f);
            }
            g_object_unref(list);
        }
    } else {
        GFile* f = kind == Kind::Save   ? gtk_file_dialog_save_finish(dlg, res, &err)
                   : kind == Kind::Open ? gtk_file_dialog_open_finish(dlg, res, &err)
                                        : gtk_file_dialog_select_folder_finish(dlg, res, &err);
        if (f) {
            if (auto p = pathOf(f); !p.empty()) w->paths.push_back(std::move(p));
            g_object_unref(f);
        }
    }
    if (err) {
        // Dismissed is the normal cancel; anything else is worth a line in the log.
        if (!g_error_matches(err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
            ST_LOG_WARN("ui", "file dialog: {}", err->message);
        g_error_free(err);
    }
    g_main_loop_quit(w->loop);
}

std::vector<std::filesystem::path> run(Window* owner, const Options& o, Kind kind) {
    if (!gtk_is_initialized()) return {};
    GtkFileDialog* dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_modal(dlg, TRUE);
    if (!o.title.empty()) gtk_file_dialog_set_title(dlg, toUtf8(o.title).c_str());
    if (!o.acceptLabel.empty()) gtk_file_dialog_set_accept_label(dlg, toUtf8(o.acceptLabel).c_str());
    if (kind == Kind::Save && !o.fileName.empty()) gtk_file_dialog_set_initial_name(dlg, toUtf8(o.fileName).c_str());
    if (!o.folder.empty()) {
        GFile* folder = g_file_new_for_path(o.folder.c_str());
        gtk_file_dialog_set_initial_folder(dlg, folder);
        g_object_unref(folder);
    }
    if (!o.filters.empty() && kind != Kind::Folder) {
        GListStore* store = g_list_store_new(GTK_TYPE_FILE_FILTER);
        GtkFileFilter* first = nullptr;
        for (const auto& f : o.filters) {
            GtkFileFilter* filter = gtk_file_filter_new();
            gtk_file_filter_set_name(filter, toUtf8(f.name).c_str());
            for (const auto& p : f.patterns) {
                // "*.png" also matches "x.PNG": GTK's suffix filter ignores case.
                const std::string pat = toUtf8(p);
                if (pat.rfind("*.", 0) == 0 && pat.find_first_of("*?[", 2) == std::string::npos)
                    gtk_file_filter_add_suffix(filter, pat.c_str() + 2);
                else
                    gtk_file_filter_add_pattern(filter, pat.c_str());
            }
            g_list_store_append(store, filter);
            if (!first) first = filter;
            g_object_unref(filter);
        }
        gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(store));
        if (first) gtk_file_dialog_set_default_filter(dlg, first);
        g_object_unref(store);
    }
    Wait wait;
    wait.loop = g_main_loop_new(nullptr, FALSE);
    auto* parent = owner ? static_cast<GtkWindow*>(owner->gtkWindow()) : nullptr;
    switch (kind) {
    case Kind::Save:
        gtk_file_dialog_save(dlg, parent, nullptr, [](GObject* s, GAsyncResult* r, gpointer d) { finished(s, r, d, Kind::Save); }, &wait);
        break;
    case Kind::Open:
        gtk_file_dialog_open(dlg, parent, nullptr, [](GObject* s, GAsyncResult* r, gpointer d) { finished(s, r, d, Kind::Open); }, &wait);
        break;
    case Kind::OpenMany:
        gtk_file_dialog_open_multiple(dlg, parent, nullptr,
                                      [](GObject* s, GAsyncResult* r, gpointer d) { finished(s, r, d, Kind::OpenMany); }, &wait);
        break;
    case Kind::Folder:
        gtk_file_dialog_select_folder(dlg, parent, nullptr,
                                      [](GObject* s, GAsyncResult* r, gpointer d) { finished(s, r, d, Kind::Folder); }, &wait);
        break;
    }
    g_main_loop_run(wait.loop);
    g_main_loop_unref(wait.loop);
    g_object_unref(dlg);
    return std::move(wait.paths);
}

} // namespace

std::filesystem::path save(Window* owner, const Options& options) {
    auto paths = run(owner, options, Kind::Save);
    if (paths.empty()) return {};
    std::filesystem::path p = std::move(paths.front());
    if (!options.defaultExtension.empty() && !p.has_extension()) p += "." + toUtf8(options.defaultExtension);
    return p;
}

std::vector<std::filesystem::path> open(Window* owner, const Options& options, bool multiple) {
    return run(owner, options, multiple ? Kind::OpenMany : Kind::Open);
}

std::filesystem::path folder(Window* owner, const Options& options) {
    auto paths = run(owner, options, Kind::Folder);
    return paths.empty() ? std::filesystem::path() : std::move(paths.front());
}

} // namespace st::ui::filedialog
