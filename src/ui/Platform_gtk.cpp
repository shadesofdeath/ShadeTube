#include "ui/Platform.h"

// The desktop settings the widgets follow on Linux (ui::sys, ui/Platform.h): GTK's settings object (the desktop's
// XSettings / portal values) once GTK has a display, GSettings for what GTK does not carry; Windows' defaults before.

#include <gio/gio.h>
#include <gtk/gtk.h>

#include <cstring>

namespace st::ui::sys {

namespace {

GtkSettings* settings() { return gtk_is_initialized() ? gtk_settings_get_default() : nullptr; }

int intSetting(const char* name, int fallback) {
    GtkSettings* s = settings();
    if (!s || !g_object_class_find_property(G_OBJECT_GET_CLASS(s), name)) return fallback;
    int v = fallback;
    g_object_get(s, name, &v, nullptr);
    return v;
}

bool boolSetting(const char* name, bool fallback) {
    GtkSettings* s = settings();
    if (!s || !g_object_class_find_property(G_OBJECT_GET_CLASS(s), name)) return fallback;
    gboolean v = fallback ? TRUE : FALSE;
    g_object_get(s, name, &v, nullptr);
    return v != FALSE;
}

// A GSettings boolean if its schema is installed (reading a missing schema aborts).
bool gsettingsBool(const char* schema, const char* key, bool fallback) {
    GSettingsSchemaSource* src = g_settings_schema_source_get_default();
    if (!src) return fallback;
    GSettingsSchema* sc = g_settings_schema_source_lookup(src, schema, TRUE);
    if (!sc) return fallback;
    const bool has = g_settings_schema_has_key(sc, key);
    g_settings_schema_unref(sc);
    if (!has) return fallback;
    GSettings* gs = g_settings_new(schema);
    const bool v = g_settings_get_boolean(gs, key) != FALSE;
    g_object_unref(gs);
    return v;
}

} // namespace

double caretBlinkMs() {
    if (!boolSetting("gtk-cursor-blink", true)) return 0;
    const int cycle = intSetting("gtk-cursor-blink-time", 1200);   // a whole on + off cycle
    return cycle > 0 ? cycle / 2.0 : 0.0;
}

double caretTimeoutMs() {
    const int s = intSetting("gtk-cursor-blink-timeout", 10);   // seconds
    return s > 0 ? s * 1000.0 : 5000.0;
}

int wheelScrollLines() { return 3; }

bool clientAnimations() { return boolSetting("gtk-enable-animations", true); }

bool highContrast() {
    if (gsettingsBool("org.gnome.desktop.a11y.interface", "high-contrast", false)) return true;
    GtkSettings* s = settings();
    if (!s) return false;
    char* theme = nullptr;
    g_object_get(s, "gtk-theme-name", &theme, nullptr);
    const bool hc = theme && (std::strstr(theme, "HighContrast") || std::strstr(theme, "highcontrast"));
    g_free(theme);
    return hc;
}

bool transparencyEffects() { return true; }

} // namespace st::ui::sys
