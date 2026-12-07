#pragma once
// Android has no GTK. The few GTK calls the shared Linux sources make (app/App.cpp, app/SongNotifier_linux.cpp) answer
// "none": no GtkSettings, no toplevel windows. A GTK call that upstream adds there fails to build here: stub it below.
#include <gio/gio.h>

typedef struct _GtkSettings GtkSettings;
typedef struct _GtkWidget GtkWidget;
typedef struct _GtkWindow GtkWindow;
typedef struct _GtkNative GtkNative;
typedef struct _GdkSurface GdkSurface;
typedef struct _GdkToplevel GdkToplevel;
typedef enum { GDK_TOPLEVEL_STATE_MINIMIZED = 1 << 0 } GdkToplevelState;

#define GTK_WIDGET(o) (reinterpret_cast<GtkWidget*>(o))
#define GTK_WINDOW(o) (reinterpret_cast<GtkWindow*>(o))
#define GTK_NATIVE(o) (reinterpret_cast<GtkNative*>(o))
#define GDK_TOPLEVEL(o) (reinterpret_cast<GdkToplevel*>(o))
#define GDK_IS_TOPLEVEL(o) ((void)(o), FALSE)

inline GtkSettings* gtk_settings_get_default() { return nullptr; }
inline GListModel* gtk_window_get_toplevels() { return nullptr; }
inline gboolean gtk_window_is_active(GtkWindow*) { return FALSE; }
inline gboolean gtk_widget_get_visible(GtkWidget*) { return FALSE; }
inline const char* gtk_window_get_title(GtkWindow*) { return nullptr; }
inline GdkSurface* gtk_native_get_surface(GtkNative*) { return nullptr; }
inline GdkToplevelState gdk_toplevel_get_state(GdkToplevel*) { return GdkToplevelState{}; }
