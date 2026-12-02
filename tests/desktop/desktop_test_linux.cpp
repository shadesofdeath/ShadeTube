// desktop_test (Linux) - the app's desktop integration against mock desktop services on the session bus:
//   tray       app/Tray_linux + app/StatusNotifier_linux: registration with a StatusNotifierWatcher (and again after
//              the "shell" restarts), the item's properties and icon pixmaps, Activate, the dbusmenu (layout, labels
//              following the player state, clicks -> commands), the name released when the tray goes;
//   notify     Tray::balloon -> GNotification -> org.freedesktop.Notifications.Notify (summary / body / the default
//              action), the second one replacing the first, a click activating app.show-window, withdrawn on exit;
//   open       app/SystemOpen_linux: a URI to its scheme handler, a file to its default app (a test handler set in a
//              private XDG config), "show in folder" through org.freedesktop.FileManager1, ms-settings: dropped;
//   autostart  app/Autostart_linux: off in a sandbox profile, the XDG autostart entry written / read / parsed, the
//              desktop's own "disabled" switch seen and cleared, removed.
// The mocks own org.kde.StatusNotifierWatcher, org.freedesktop.Notifications and org.freedesktop.FileManager1 for the
// run; where a real one already holds a name, that part is skipped (reported). Every file it writes is in a temp dir
// (XDG_CONFIG_HOME / XDG_DATA_HOME / SHADETUBE_DATA_DIR point there). Needs a session bus and a display.
// Exit codes: 0 ok, 1 setup failed, 3 a check failed.
#include "app/Autostart.h"
#include "app/SystemOpen.h"
#include "app/Tray.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/ThreadPool.h"

#include <gtk/gtk.h>

#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace fs = std::filesystem;
using st::app::Tray;

namespace {

std::atomic<int> g_failures{0};
std::atomic<int> g_skipped{0};

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
}

// Runs `fn` on the UI thread and waits for it (from the mock / client thread).
void onUi(std::function<void()> fn) {
    std::atomic<bool> done{false};
    st::Dispatcher::post([&] {
        fn();
        done = true;
    });
    while (!done) std::this_thread::sleep_for(2ms);
}

// ---- what the UI side saw ----
struct UiSide {
    std::atomic<int> activations{0}, showWindow{0};
    std::atomic<int> registeredChanges{0};
    std::mutex m;
    std::vector<Tray::Command> commands;
    Tray::MenuState state;
};

// ---- the mock desktop (its own connection, thread and main context) ----
constexpr const char* kMockXml = R"XML(<node>
  <interface name="org.kde.StatusNotifierWatcher">
    <method name="RegisterStatusNotifierItem"><arg name="service" type="s" direction="in"/></method>
    <method name="RegisterStatusNotifierHost"><arg name="service" type="s" direction="in"/></method>
    <property name="RegisteredStatusNotifierItems" type="as" access="read"/>
    <property name="IsStatusNotifierHostRegistered" type="b" access="read"/>
    <property name="ProtocolVersion" type="i" access="read"/>
  </interface>
  <interface name="org.freedesktop.Notifications">
    <method name="Notify">
      <arg type="s" direction="in"/><arg type="u" direction="in"/><arg type="s" direction="in"/>
      <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="as" direction="in"/>
      <arg type="a{sv}" direction="in"/><arg type="i" direction="in"/><arg type="u" direction="out"/>
    </method>
    <method name="CloseNotification"><arg type="u" direction="in"/></method>
    <method name="GetCapabilities"><arg type="as" direction="out"/></method>
    <method name="GetServerInformation">
      <arg type="s" direction="out"/><arg type="s" direction="out"/><arg type="s" direction="out"/><arg type="s" direction="out"/>
    </method>
  </interface>
  <interface name="org.freedesktop.FileManager1">
    <method name="ShowFolders"><arg type="as" direction="in"/><arg type="s" direction="in"/></method>
    <method name="ShowItems"><arg type="as" direction="in"/><arg type="s" direction="in"/></method>
    <method name="ShowItemProperties"><arg type="as" direction="in"/><arg type="s" direction="in"/></method>
  </interface>
</node>)XML";

struct Notice {
    std::string app, summary, body;
    uint32_t replaces = 0, id = 0;
    std::vector<std::string> actions;
    std::string desktopEntry;
};

struct Mock {
    GMainContext* ctx = g_main_context_new();
    GDBusConnection* c = nullptr;
    GDBusNodeInfo* node = nullptr;
    std::vector<guint> objects;
    std::map<std::string, guint> owners;     // name -> owner id
    std::map<std::string, bool> owned;       // name -> acquired (false: lost / someone else has it)
    // recorded calls (mock thread only)
    std::vector<std::string> items;          // RegisterStatusNotifierItem
    std::string itemSender;
    std::vector<Notice> notices;
    std::vector<uint32_t> closed;
    std::vector<std::string> shownItems;     // FileManager1.ShowItems
    uint32_t nextId = 41;

    bool connect() {
        g_main_context_push_thread_default(ctx);
        GError* err = nullptr;
        gchar* addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (addr)
            c = g_dbus_connection_new_for_address_sync(
                addr,
                static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                  G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr, nullptr, &err);
        g_free(addr);
        if (err) {
            std::printf("  mock: %s\n", err->message);
            g_error_free(err);
        }
        if (!c) return false;
        node = g_dbus_node_info_new_for_xml(kMockXml, nullptr);
        static const GDBusInterfaceVTable vt = {&Mock::onCall, &Mock::onGet, nullptr, {nullptr}};
        objects.push_back(g_dbus_connection_register_object(c, "/StatusNotifierWatcher", node->interfaces[0], &vt, this, nullptr, nullptr));
        objects.push_back(g_dbus_connection_register_object(c, "/org/freedesktop/Notifications", node->interfaces[1], &vt, this, nullptr, nullptr));
        objects.push_back(g_dbus_connection_register_object(c, "/org/freedesktop/FileManager1", node->interfaces[2], &vt, this, nullptr, nullptr));
        return true;
    }
    ~Mock() {
        for (auto& [n, id] : owners) g_bus_unown_name(id);
        if (c) {
            for (guint id : objects) g_dbus_connection_unregister_object(c, id);
            g_dbus_connection_close_sync(c, nullptr, nullptr);
            g_object_unref(c);
        }
        if (node) g_dbus_node_info_unref(node);
        spin(50ms);
        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
    }
    void spin(std::chrono::milliseconds d) {
        const auto until = std::chrono::steady_clock::now() + d;
        do {
            while (g_main_context_iteration(ctx, FALSE)) {
            }
            std::this_thread::sleep_for(3ms);
        } while (std::chrono::steady_clock::now() < until);
    }
    bool waitFor(const std::function<bool()>& cond, std::chrono::milliseconds limit = 3s) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (!cond()) {
            if (std::chrono::steady_clock::now() > until) return false;
            spin(5ms);
        }
        return true;
    }

    // Owns `name` (no queueing); true when it is ours.
    bool own(const std::string& name) {
        owned.erase(name);
        struct Ctx {
            Mock* m;
            std::string n;
        };
        owners[name] = g_bus_own_name_on_connection(
            c, name.c_str(), G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
            [](GDBusConnection*, const gchar* n, gpointer p) { static_cast<Ctx*>(p)->m->owned[n] = true; },
            [](GDBusConnection*, const gchar* n, gpointer p) { static_cast<Ctx*>(p)->m->owned[n] = false; },
            new Ctx{this, name}, [](gpointer p) { delete static_cast<Ctx*>(p); });
        waitFor([&] { return owned.count(name) > 0; });
        return owned.count(name) && owned[name];
    }
    void release(const std::string& name) {
        if (auto it = owners.find(name); it != owners.end()) {
            g_bus_unown_name(it->second);
            owners.erase(it);
        }
        owned.erase(name);
        spin(50ms);
    }

    GVariant* call(const char* bus, const char* path, const char* iface, const char* method, GVariant* args, const char* type) {
        GError* err = nullptr;
        GVariant* r = g_dbus_connection_call_sync(c, bus, path, iface, method, args, type ? G_VARIANT_TYPE(type) : nullptr,
                                                  G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
        if (err) {
            std::printf("  %s.%s: %s\n", iface, method, err->message);
            g_error_free(err);
        }
        return r;
    }
    GVariant* prop(const std::string& bus, const char* path, const char* iface, const char* name) {
        GVariant* r = call(bus.c_str(), path, "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, name), "(v)");
        if (!r) return nullptr;
        GVariant* v = nullptr;
        g_variant_get(r, "(v)", &v);
        g_variant_unref(r);
        return v;
    }
    bool hasOwner(const std::string& name) {
        GVariant* r = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
                           g_variant_new("(s)", name.c_str()), "(b)");
        gboolean b = FALSE;
        if (r) {
            g_variant_get(r, "(b)", &b);
            g_variant_unref(r);
        }
        return b;
    }

    static void onCall(GDBusConnection*, const gchar* sender, const gchar*, const gchar* iface, const gchar* method,
                       GVariant* params, GDBusMethodInvocation* inv, gpointer p) {
        auto* m = static_cast<Mock*>(p);
        const std::string_view i = iface, n = method;
        if (n == "RegisterStatusNotifierItem") {
            const gchar* s = nullptr;
            g_variant_get(params, "(&s)", &s);
            m->items.emplace_back(s);
            m->itemSender = sender;
            g_dbus_method_invocation_return_value(inv, nullptr);
        } else if (n == "RegisterStatusNotifierHost") {
            g_dbus_method_invocation_return_value(inv, nullptr);
        } else if (n == "Notify") {
            Notice x;
            const gchar *app = nullptr, *icon = nullptr, *summary = nullptr, *body = nullptr;
            GVariant* actions = nullptr;
            GVariant* hints = nullptr;
            gint32 timeout = 0;
            g_variant_get(params, "(&su&s&s&s@as@a{sv}i)", &app, &x.replaces, &icon, &summary, &body, &actions, &hints, &timeout);
            x.app = app;
            x.summary = summary;
            x.body = body;
            gsize count = 0;
            const gchar** list = g_variant_get_strv(actions, &count);
            for (gsize k = 0; k < count; ++k) x.actions.emplace_back(list[k]);
            g_free(list);
            const gchar* entry = nullptr;
            if (g_variant_lookup(hints, "desktop-entry", "&s", &entry)) x.desktopEntry = entry;
            g_variant_unref(actions);
            g_variant_unref(hints);
            x.id = x.replaces ? x.replaces : m->nextId++;
            m->notices.push_back(x);
            g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", x.id));
        } else if (n == "CloseNotification") {
            guint32 id = 0;
            g_variant_get(params, "(u)", &id);
            m->closed.push_back(id);
            g_dbus_method_invocation_return_value(inv, nullptr);
        } else if (n == "GetCapabilities") {
            const gchar* caps[] = {"body", "actions", nullptr};
            g_dbus_method_invocation_return_value(inv, g_variant_new("(^as)", caps));
        } else if (n == "GetServerInformation") {
            g_dbus_method_invocation_return_value(inv, g_variant_new("(ssss)", "mock", "shadetube-test", "1", "1.2"));
        } else if (i == "org.freedesktop.FileManager1") {
            GVariant* uris = nullptr;
            const gchar* startup = nullptr;
            g_variant_get(params, "(@as&s)", &uris, &startup);
            gsize count = 0;
            const gchar** list = g_variant_get_strv(uris, &count);
            for (gsize k = 0; k < count; ++k) m->shownItems.push_back(std::string(method) + " " + list[k]);
            g_free(list);
            g_variant_unref(uris);
            g_dbus_method_invocation_return_value(inv, nullptr);
        } else {
            g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
        }
    }
    static GVariant* onGet(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar* name, GError** error, gpointer p) {
        auto* m = static_cast<Mock*>(p);
        const std::string_view n = name;
        if (n == "IsStatusNotifierHostRegistered") return g_variant_new_boolean(TRUE);
        if (n == "ProtocolVersion") return g_variant_new_int32(0);
        if (n == "RegisteredStatusNotifierItems") {
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
            for (const auto& s : m->items) g_variant_builder_add(&b, "s", s.c_str());
            return g_variant_builder_end(&b);
        }
        g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property %s", name);
        return nullptr;
    }
};

constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";
constexpr const char* kNotifications = "org.freedesktop.Notifications";
constexpr const char* kFileManager = "org.freedesktop.FileManager1";
constexpr const char* kItemPath = "/StatusNotifierItem";
constexpr const char* kItemIface = "org.kde.StatusNotifierItem";
constexpr const char* kMenuIface = "com.canonical.dbusmenu";

struct MenuEntry {
    int id = 0;
    std::string label, type;
    bool enabled = true;
    int toggle = -1;
};

std::vector<MenuEntry> menuOf(Mock& m, const std::string& bus, const std::string& menuPath) {
    std::vector<MenuEntry> out;
    const gchar* allProps[] = {nullptr};
    GVariant* r = m.call(bus.c_str(), menuPath.c_str(), kMenuIface, "GetLayout", g_variant_new("(ii^as)", 0, -1, allProps), "(u(ia{sv}av))");
    if (!r) return out;
    guint32 rev = 0;
    GVariant* root = nullptr;
    g_variant_get(r, "(u@(ia{sv}av))", &rev, &root);
    GVariant* kids = g_variant_get_child_value(root, 2);
    for (gsize k = 0; k < g_variant_n_children(kids); ++k) {
        GVariant* boxed = g_variant_get_child_value(kids, k);
        GVariant* item = g_variant_get_variant(boxed);
        MenuEntry e;
        GVariant* props = nullptr;
        GVariant* sub = nullptr;
        g_variant_get(item, "(i@a{sv}@av)", &e.id, &props, &sub);
        const gchar* s = nullptr;
        if (g_variant_lookup(props, "label", "&s", &s)) e.label = s;
        if (g_variant_lookup(props, "type", "&s", &s)) e.type = s;
        gboolean en = TRUE;
        if (g_variant_lookup(props, "enabled", "b", &en)) e.enabled = en;
        gint32 t = -1;
        if (g_variant_lookup(props, "toggle-state", "i", &t)) e.toggle = t;
        out.push_back(e);
        g_variant_unref(props);
        g_variant_unref(sub);
        g_variant_unref(item);
        g_variant_unref(boxed);
    }
    g_variant_unref(kids);
    g_variant_unref(root);
    g_variant_unref(r);
    return out;
}

const MenuEntry* byLabel(const std::vector<MenuEntry>& menu, const std::string& label) {
    for (const auto& e : menu)
        if (e.label == label) return &e;
    return nullptr;
}

// ---- the parts ----

void trayAndNotifications(std::unique_ptr<Tray>& tray, UiSide& ui, GApplication* app, std::atomic<bool>& done) {
    Mock m;
    if (!m.connect()) {
        check(false, "mock connection");
        done = true;
        return;
    }
    const std::string pidName = "org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-1";

    std::printf("tray (StatusNotifierItem):\n");
    if (!m.own(kWatcher)) {
        std::printf("  skip a StatusNotifierWatcher is already running\n");
        ++g_skipped;
    } else {
        check(m.waitFor([&] { return !m.items.empty(); }), "the item registered with the watcher");
        check(!m.items.empty() && m.items.back() == pidName, "service name " + (m.items.empty() ? "-" : m.items.back()));
        check(m.waitFor([&] { return ui.registeredChanges > 0; }), "onRegistered(true) after the host check");
        bool added = false;
        onUi([&] { added = tray->added(); });
        check(added, "Tray::added()");
        bool shown = false;
        onUi([&] { shown = Tray::shownInDesktop(); });
        check(shown, "Tray::shownInDesktop() (Ayarlar shows the tray options)");

        auto str = [&](const char* name) {
            GVariant* v = m.prop(pidName, kItemPath, kItemIface, name);
            std::string s = v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING) ? g_variant_get_string(v, nullptr)
                            : v && g_variant_is_of_type(v, G_VARIANT_TYPE_OBJECT_PATH) ? g_variant_get_string(v, nullptr)
                                                                                         : "";
            if (v) g_variant_unref(v);
            return s;
        };
        check(str("Id") == "shadetube", "Id");
        check(str("Title") == "ShadeTube", "Title");
        check(str("Category") == "ApplicationStatus", "Category");
        check(str("Status") == "Active", "Status");
        const std::string menuPath = str("Menu");
        check(!menuPath.empty(), "Menu " + menuPath);
        {
            GVariant* v = m.prop(pidName, kItemPath, kItemIface, "IconPixmap");
            std::string sizes;
            bool shapes = v != nullptr, painted = false;
            for (gsize k = 0; v && k < g_variant_n_children(v); ++k) {
                gint32 w = 0, h = 0;
                GVariant* data = nullptr;
                g_variant_get_child(v, k, "(ii@ay)", &w, &h, &data);
                gsize n = 0;
                const auto* bytes = static_cast<const uint8_t*>(g_variant_get_fixed_array(data, &n, 1));
                shapes = shapes && w == h && n == static_cast<gsize>(w) * h * 4;
                for (gsize b = 0; b < n; b += 4) painted = painted || bytes[b] != 0;   // ARGB: alpha first
                sizes += std::to_string(w) + " ";
                g_variant_unref(data);
            }
            if (v) g_variant_unref(v);
            check(shapes && sizes == "22 32 48 64 ", "IconPixmap sizes " + sizes + "(ARGB32, w*h*4 bytes)");
            check(painted, "the icon is drawn (librsvg, embedded app-icon.svg)");
        }
        onUi([&] { tray->setTooltip(L"ShadeTube\nŞarkı — Sanatçı"); });
        {
            GVariant* v = m.prop(pidName, kItemPath, kItemIface, "ToolTip");
            const gchar *title = nullptr, *text = nullptr;
            if (v) g_variant_get(v, "(&s@a(iiay)&s&s)", nullptr, nullptr, &title, &text);
            check(v && std::string(title) == "ShadeTube" && std::string(text) == "Şarkı — Sanatçı", "ToolTip title / text");
            if (v) g_variant_unref(v);
        }

        GVariant* r = m.call(pidName.c_str(), kItemPath, kItemIface, "Activate", g_variant_new("(ii)", 0, 0), nullptr);
        if (r) g_variant_unref(r);
        check(m.waitFor([&] { return ui.activations == 1; }), "Activate -> onActivate");

        std::printf("tray menu (dbusmenu):\n");
        auto menu = menuOf(m, pidName, menuPath);
        check(menu.size() == 9, "9 entries (" + std::to_string(menu.size()) + ")");
        const MenuEntry* play = byLabel(menu, "Oynat");
        check(play && !play->enabled, "\"Oynat\" disabled without a track");
        const MenuEntry* quit = byLabel(menu, "Çıkış");
        check(quit && quit->enabled, "\"Çıkış\"");
        const int quitId = quit ? quit->id : -1;   // `menu` is read again below
        const MenuEntry* priv = byLabel(menu, "Gizli oturum");
        check(priv && priv->toggle == 0, "\"Gizli oturum\" a checkmark, off");
        int seps = 0;
        for (const auto& e : menu) seps += e.type == "separator";
        check(seps == 2, "2 separators");
        {
            std::lock_guard lock(ui.m);
            ui.state = {true, true, true};
        }
        r = m.call(pidName.c_str(), menuPath.c_str(), kMenuIface, "AboutToShow", g_variant_new("(i)", 0), "(b)");
        gboolean update = FALSE;
        if (r) {
            g_variant_get(r, "(b)", &update);
            g_variant_unref(r);
        }
        check(update, "AboutToShow reports the change");
        menu = menuOf(m, pidName, menuPath);
        play = byLabel(menu, "Duraklat");
        check(play && play->enabled, "\"Duraklat\" while playing");
        priv = byLabel(menu, "Gizli oturum");
        check(priv && priv->toggle == 1, "\"Gizli oturum\" checked");
        auto click = [&](int id) {
            GVariant* x = m.call(pidName.c_str(), menuPath.c_str(), kMenuIface, "Event",
                                 g_variant_new("(isvu)", id, "clicked", g_variant_new_int32(0), 0u), nullptr);
            if (x) g_variant_unref(x);
        };
        auto commandsSeen = [&] {
            std::lock_guard lock(ui.m);
            return ui.commands.size();
        };
        if (play) click(play->id);
        if (quitId >= 0) click(quitId);
        check(m.waitFor([&] { return commandsSeen() == 2; }), "two clicks -> two commands");
        {
            std::lock_guard lock(ui.m);
            check(ui.commands.size() == 2 && ui.commands[0] == Tray::Command::TogglePlay && ui.commands[1] == Tray::Command::Quit,
                  "TogglePlay, Quit");
        }

        std::printf("tray (the shell restarts):\n");
        m.items.clear();
        m.release(kWatcher);
        check(m.waitFor([&] { return ui.registeredChanges >= 2; }), "watcher gone -> onRegistered(false)");
        onUi([&] { added = tray->added(); });
        check(!added, "Tray::added() false");
        onUi([&] { shown = Tray::shownInDesktop(); });
        check(!shown, "Tray::shownInDesktop() false");
        check(m.own(kWatcher) && m.waitFor([&] { return !m.items.empty(); }), "a new watcher -> registered again");
        check(m.waitFor([&] { return ui.registeredChanges >= 3; }), "onRegistered(true) again");
    }

    std::printf("notifications (GNotification -> org.freedesktop.Notifications):\n");
    bool notify = m.own(kNotifications);
    if (notify) {
        // GLib picks org.gtk.Notifications when someone owns it (GNOME Shell); not here.
        notify = !m.hasOwner("org.gtk.Notifications");
    }
    if (!notify) {
        std::printf("  skip another notification server is running\n");
        ++g_skipped;
    } else {
        onUi([&] { tray->balloon(L"ShadeTube", L"Şimdi çalıyor: Şarkı — Sanatçı"); });
        check(m.waitFor([&] { return m.notices.size() == 1; }), "Notify called");
        if (!m.notices.empty()) {
            const Notice& n = m.notices[0];
            check(n.summary == "ShadeTube", "summary");
            check(n.body == "Şimdi çalıyor: Şarkı — Sanatçı", "body (UTF-8)");
            bool hasDefault = false;
            for (size_t k = 0; k + 1 < n.actions.size(); k += 2) hasDefault = hasDefault || n.actions[k] == "default";
            check(hasDefault, "a default action (click -> show the window)");
            check(n.desktopEntry == g_application_get_application_id(app), "desktop-entry hint " + n.desktopEntry);
        }
        onUi([&] { tray->balloon(L"Hata", L"İkinci bildirim", true); });
        check(m.waitFor([&] { return m.notices.size() == 2; }), "second Notify");
        if (m.notices.size() == 2)
            check(m.notices[1].replaces == m.notices[0].id, "replaces the first (one \"toast\" at a time)");
        const uint32_t id = m.notices.empty() ? 0 : m.notices.back().id;
        g_dbus_connection_emit_signal(m.c, nullptr, "/org/freedesktop/Notifications", kNotifications, "ActionInvoked",
                                      g_variant_new("(us)", id, "default"), nullptr);
        check(m.waitFor([&] { return ui.showWindow == 1; }), "a click -> app.show-window");
        // A clicked notification is done (GLib forgets it); one more for the withdraw on exit below.
        onUi([&] { tray->balloon(L"ShadeTube", L"Üçüncü"); });
        check(m.waitFor([&] { return m.notices.size() == 3; }), "a new one after the click");
    }

    std::printf("show in folder (org.freedesktop.FileManager1):\n");
    if (!m.own(kFileManager)) {
        std::printf("  skip a file manager owns the name\n");
        ++g_skipped;
    } else {
        const fs::path file = fs::path(std::getenv("SHADETUBE_DATA_DIR")) / "reveal me.txt";
        std::ofstream(file) << "x";
        onUi([&] { st::app::sysopen::reveal(file.wstring()); });
        check(m.waitFor([&] { return !m.shownItems.empty(); }, 5s), "ShowItems called");
        gchar* uri = g_filename_to_uri(file.c_str(), nullptr, nullptr);
        check(!m.shownItems.empty() && m.shownItems[0] == std::string("ShowItems ") + uri,
              "with the file's URI: " + (m.shownItems.empty() ? std::string("-") : m.shownItems[0]));
        g_free(uri);
    }

    std::printf("tray gone:\n");
    const size_t closedBefore = m.closed.size();
    onUi([&] { tray.reset(); });
    check(m.waitFor([&] { return !m.hasOwner(pidName); }), "item name released");
    if (notify)
        check(m.waitFor([&] { return m.closed.size() > closedBefore; }) && m.closed.back() == m.notices.back().id,
              "the open notification withdrawn (CloseNotification)");
    done = true;
}

void systemOpen(const fs::path& dir) {
    std::printf("open (GtkUriLauncher / GtkFileLauncher):\n");
    const fs::path log = dir / "opened.txt";
    auto lines = [&] {
        std::vector<std::string> out;
        std::istringstream in(readFile(log));
        for (std::string l; std::getline(in, l);)
            if (!l.empty()) out.push_back(l);
        return out;
    };
    auto waitLines = [&](size_t n, std::chrono::milliseconds limit) {
        st::Dispatcher::pump(limit, [&] { return lines().size() >= n; });
        return lines().size() >= n;
    };
    st::app::sysopen::url(std::string("x-shadetube-test://hello?a=1&b=%C3%A7"));
    check(waitLines(1, 10s), "the scheme's handler ran");
    auto got = lines();
    check(!got.empty() && got[0] == "x-shadetube-test://hello?a=1&b=%C3%A7", "with the URI: " + (got.empty() ? "-" : got[0]));

    st::app::sysopen::url(std::wstring(L"ms-settings:sound"));
    const fs::path text = dir / "ş file.txt";
    std::ofstream(text) << "hello";
    st::app::sysopen::path(text.wstring());
    check(waitLines(2, 10s), "the file's default app ran");
    got = lines();
    gchar* uri = g_filename_to_uri(text.c_str(), nullptr, nullptr);
    check(got.size() == 2 && (got[1] == uri || got[1] == text.string()), "with the file: " + (got.size() > 1 ? got[1] : "-"));
    check(got.size() == 2, "ms-settings: dropped (no handler call)");
    g_free(uri);
    st::app::sysopen::path(std::wstring(L"x-shadetube-test://via-path"));   // openPath(url), as on Windows
    check(waitLines(3, 10s) && lines()[2] == "x-shadetube-test://via-path", "a URL given to path() opens as a URL");
}

void autostartPart(const fs::path& dir) {
    namespace as = st::app::autostart;
    std::printf("autostart (XDG):\n");
    const fs::path exe = "/opt/Shade Tube/shadetube";
    unsetenv("SHADETUBE_AUTOSTART_DIR");
    check(!as::allowed(), "off in a sandbox profile (SHADETUBE_DATA_DIR)");
    check(!as::sync(true, exe), "sync does nothing there");
    const fs::path asDir = dir / "autostart";
    setenv("SHADETUBE_AUTOSTART_DIR", asDir.c_str(), 1);
    check(as::allowed(), "on with SHADETUBE_AUTOSTART_DIR");
    check(as::sync(true, exe), "sync(true) writes the entry");
    const fs::path entry = asDir / "io.github.shadesofdeath.ShadeTube.desktop";
    const std::string text = readFile(entry);
    check(text.find("Exec=\"/opt/Shade Tube/shadetube\" --autostart\n") != std::string::npos, "Exec quoted, --autostart");
    check(text.find("X-GNOME-Autostart-enabled=true") != std::string::npos, "enabled");
    {
        GKeyFile* kf = g_key_file_new();
        const bool ok = g_key_file_load_from_file(kf, entry.c_str(), G_KEY_FILE_NONE, nullptr);
        gchar* type = ok ? g_key_file_get_string(kf, "Desktop Entry", "Type", nullptr) : nullptr;
        check(ok && type && std::string(type) == "Application", "a valid desktop entry (GKeyFile)");
        g_free(type);
        g_key_file_free(kf);
    }
    const auto cur = as::read();
    check(cur && *cur == as::commandFor(exe), "read() == commandFor(exe)");
    const auto parsed = cur ? as::parseCommand(*cur) : std::nullopt;
    check(parsed && parsed->exe == exe && parsed->autostartFlag, "parseCommand round trip");
    check(as::sync(true, exe), "sync(true) again: unchanged");
    check(!as::disabledByWindows(), "not disabled by the desktop");
    // GNOME Tweaks' switch:
    std::string off = text;
    off.replace(off.find("X-GNOME-Autostart-enabled=true"), 30, "X-GNOME-Autostart-enabled=false");
    std::ofstream(entry, std::ios::trunc) << off;
    check(as::disabledByWindows(), "the desktop's switch seen (X-GNOME-Autostart-enabled=false)");
    as::clearWindowsDisabled();
    check(as::sync(true, exe) && !as::disabledByWindows(), "turned on here: written enabled again");
    check(!as::sync(false, exe) && !fs::exists(entry), "sync(false) removes it");
}

void writeHandler(const fs::path& dir) {
    const fs::path apps = dir / "share" / "applications";
    fs::create_directories(apps);
    fs::create_directories(dir / "config");
    const fs::path script = dir / "handler.sh";
    std::ofstream(script) << "#!/bin/sh\nprintf '%s\\n' \"$1\" >> '" << (dir / "opened.txt").string() << "'\n";
    chmod(script.c_str(), 0755);
    std::ofstream(apps / "shadetube-test-handler.desktop")
        << "[Desktop Entry]\nType=Application\nName=ShadeTube test handler\nExec=" << script.string() << " %u\n"
        << "MimeType=x-scheme-handler/x-shadetube-test;text/plain;\nNoDisplay=true\n";
    std::ofstream(dir / "config" / "mimeapps.list")
        << "[Default Applications]\nx-scheme-handler/x-shadetube-test=shadetube-test-handler.desktop\n"
        << "text/plain=shadetube-test-handler.desktop\n";
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    // Everything this run writes stays in a temp dir: set before GLib reads the XDG variables.
    const fs::path dir = fs::temp_directory_path() / ("shadetube-desktop-test-" + std::to_string(getpid()));
    fs::create_directories(dir);
    setenv("SHADETUBE_DATA_DIR", dir.c_str(), 1);
    setenv("XDG_CONFIG_HOME", (dir / "config").c_str(), 1);
    setenv("XDG_DATA_HOME", (dir / "share").c_str(), 1);
    writeHandler(dir);
    if (!gtk_init_check()) {
        std::printf("no display\n");
        return 1;
    }
    st::log::init();
    st::ThreadPool pool(2);
    st::ThreadPool::setShared(&pool);
    st::Dispatcher::init();

    // A registered application (GNotification needs one); its own id, so a running ShadeTube is not disturbed.
    GtkApplication* app = gtk_application_new("io.github.shadesofdeath.ShadeTube.DesktopTest", G_APPLICATION_NON_UNIQUE);
    UiSide ui;
    GSimpleAction* show = g_simple_action_new("show-window", nullptr);
    g_signal_connect(show, "activate", G_CALLBACK(+[](GSimpleAction*, GVariant*, gpointer p) { ++static_cast<UiSide*>(p)->showWindow; }), &ui);
    g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(show));
    g_object_unref(show);
    GError* err = nullptr;
    if (!g_application_register(G_APPLICATION(app), nullptr, &err)) {
        std::printf("application not registered: %s\n", err ? err->message : "?");
        return 1;
    }
    g_application_set_default(G_APPLICATION(app));

    systemOpen(dir);
    autostartPart(dir);

    {
        auto tray = std::make_unique<Tray>(true);
        tray->onActivate = [&] { ++ui.activations; };
        tray->menuState = [&] {
            std::lock_guard lock(ui.m);
            return ui.state;
        };
        tray->onCommand = [&](Tray::Command c) {
            std::lock_guard lock(ui.m);
            ui.commands.push_back(c);
        };
        // Tray keeps added() itself; the test counts the changes through the log-free path: poll added().
        std::atomic<bool> done{false};
        bool last = false;
        std::thread mock([&] { trayAndNotifications(tray, ui, G_APPLICATION(app), done); });
        st::Dispatcher::pump(60s, [&] {
            const bool now = tray && tray->added();
            if (now != last) {
                last = now;
                ++ui.registeredChanges;
            }
            return done.load();
        });
        mock.join();
    }

    std::printf("\n%s (%d part(s) skipped)\n", g_failures ? "desktop checks FAILED" : "all desktop checks passed", g_skipped.load());
    g_object_unref(app);
    st::Dispatcher::shutdown();
    st::ThreadPool::setShared(nullptr);
    st::log::shutdown();
    std::error_code ec;
    fs::remove_all(dir, ec);
    return g_failures ? 3 : 0;
}
