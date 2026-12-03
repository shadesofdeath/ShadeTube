// StatusNotifierItem + com.canonical.dbusmenu over GDBus (see StatusNotifier.h).
#include "app/StatusNotifier.h"

#include "core/I18n.h"
#include "core/Log.h"
#include "core/Resources.h"
#include "core/Utf.h"

#include <cairo.h>
#include <gio/gio.h>
#include <librsvg/rsvg.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <string>
#include <unistd.h>
#include <vector>

namespace st::app::sni {

namespace {

constexpr const char* kTag = "tray";
constexpr const char* kItemPath = "/StatusNotifierItem";
constexpr const char* kMenuPath = "/MenuBar";
constexpr const char* kItemIface = "org.kde.StatusNotifierItem";
constexpr const char* kMenuIface = "com.canonical.dbusmenu";
constexpr const char* kWatcher = "org.kde.StatusNotifierWatcher";
constexpr uint32_t kLogoAccent = 0xDDFF47;

constexpr const char* kIntrospection = R"XML(<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="s" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="OverlayIconName" type="s" access="read"/>
    <property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionIconName" type="s" access="read"/>
    <property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionMovieName" type="s" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <method name="ContextMenu"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="Activate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="Scroll"><arg name="delta" type="i" direction="in"/><arg name="orientation" type="s" direction="in"/></method>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewAttentionIcon"/>
    <signal name="NewOverlayIcon"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus"><arg name="status" type="s"/></signal>
  </interface>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetLayout">
      <arg type="i" name="parentId" direction="in"/><arg type="i" name="recursionDepth" direction="in"/>
      <arg type="as" name="propertyNames" direction="in"/>
      <arg type="u" name="revision" direction="out"/><arg type="(ia{sv}av)" name="layout" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg type="ai" name="ids" direction="in"/><arg type="as" name="propertyNames" direction="in"/>
      <arg type="a(ia{sv})" name="properties" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg type="i" name="id" direction="in"/><arg type="s" name="name" direction="in"/><arg type="v" name="value" direction="out"/>
    </method>
    <method name="Event">
      <arg type="i" name="id" direction="in"/><arg type="s" name="eventId" direction="in"/>
      <arg type="v" name="data" direction="in"/><arg type="u" name="timestamp" direction="in"/>
    </method>
    <method name="EventGroup">
      <arg type="a(isvu)" name="events" direction="in"/><arg type="ai" name="idErrors" direction="out"/>
    </method>
    <method name="AboutToShow"><arg type="i" name="id" direction="in"/><arg type="b" name="needUpdate" direction="out"/></method>
    <method name="AboutToShowGroup">
      <arg type="ai" name="ids" direction="in"/><arg type="ai" name="updatesNeeded" direction="out"/>
      <arg type="ai" name="idErrors" direction="out"/>
    </method>
    <signal name="ItemsPropertiesUpdated"><arg type="a(ia{sv})" name="updatedProps"/><arg type="a(ias)" name="removedProps"/></signal>
    <signal name="LayoutUpdated"><arg type="u" name="revision"/><arg type="i" name="parent"/></signal>
    <signal name="ItemActivationRequested"><arg type="i" name="id"/><arg type="u" name="timestamp"/></signal>
  </interface>
</node>)XML";

enum MenuId : int { kPlay = 1, kNext, kPrev, kSep1, kPrivate, kSupport, kSep2, kShow, kQuit, kLast = kQuit };

bool inFlatpak() {
    std::error_code ec;
    return std::filesystem::exists("/.flatpak-info", ec);
}

struct Pixmap {
    int w = 0, h = 0;
    std::vector<uint8_t> argb;   // network byte order (A, R, G, B)
};

// assets/logo/app-icon.svg with the mark's accent swapped, at px x px.
Pixmap renderIcon(int px, uint32_t rgb) {
    Pixmap out;
    std::string svg(res::load(L"logo/app-icon.svg"));
    if (svg.empty()) return out;
    if (rgb != kLogoAccent) {
        const std::string from = std::format("#{:06X}", kLogoAccent), to = std::format("#{:06X}", rgb & 0xFFFFFF);
        for (size_t at = svg.find(from); at != std::string::npos; at = svg.find(from, at + to.size())) svg.replace(at, from.size(), to);
    }
    GError* err = nullptr;
    RsvgHandle* h = rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(svg.data()), svg.size(), &err);
    if (!h) {
        if (err) g_error_free(err);
        return out;
    }
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_t* cr = cairo_create(surf);
    const RsvgRectangle viewport{0, 0, static_cast<double>(px), static_cast<double>(px)};
    const bool ok = rsvg_handle_render_document(h, cr, &viewport, &err);
    if (err) g_error_free(err);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    if (ok) {
        out.w = out.h = px;
        out.argb.resize(static_cast<size_t>(px) * px * 4);
        const unsigned char* data = cairo_image_surface_get_data(surf);
        const int stride = cairo_image_surface_get_stride(surf);
        for (int y = 0; y < px; ++y)
            for (int x = 0; x < px; ++x) {
                uint32_t v;
                std::memcpy(&v, data + y * stride + x * 4, 4);   // premultiplied, native endian
                const uint32_t a = v >> 24;
                auto un = [a](uint32_t c) { return a ? static_cast<uint8_t>(std::min<uint32_t>(255, c * 255 / a)) : uint8_t{0}; };
                uint8_t* o = &out.argb[(static_cast<size_t>(y) * px + x) * 4];
                o[0] = static_cast<uint8_t>(a);
                o[1] = un((v >> 16) & 0xFF);
                o[2] = un((v >> 8) & 0xFF);
                o[3] = un(v & 0xFF);
            }
    }
    cairo_surface_destroy(surf);
    g_object_unref(h);
    return out;
}

GVariant* pixmapsVariant(const std::vector<Pixmap>& list) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
    for (const auto& p : list) {
        if (p.argb.empty()) continue;
        GVariant* bytes = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, p.argb.data(), p.argb.size(), 1);
        g_variant_builder_add(&b, "(ii@ay)", p.w, p.h, bytes);
    }
    return g_variant_builder_end(&b);
}

} // namespace

struct Item::Impl {
    Item* owner = nullptr;
    std::shared_ptr<int> life = std::make_shared<int>(0);   // idle callbacks hold a weak_ptr: dropped with the item
    GCancellable* cancel = g_cancellable_new();               // the watcher calls in flight (their replies hold `this`)
    GDBusConnection* bus = nullptr;
    GDBusNodeInfo* node = nullptr;
    guint itemId = 0, menuId = 0, ownId = 0, watchId = 0;
    std::string service;            // what we register with the watcher
    bool registered = false;
    std::string tooltip = "ShadeTube";
    uint32_t accent = kLogoAccent;
    std::vector<Pixmap> icons;
    uint32_t revision = 1;
    MenuState shown;                // the state the layout was built from

    ~Impl() {
        g_cancellable_cancel(cancel);
        g_object_unref(cancel);
        if (watchId) g_bus_unwatch_name(watchId);
        if (ownId) g_bus_unown_name(ownId);
        if (bus) {
            if (itemId) g_dbus_connection_unregister_object(bus, itemId);
            if (menuId) g_dbus_connection_unregister_object(bus, menuId);
            g_object_unref(bus);
        }
        if (node) g_dbus_node_info_unref(node);
    }

    void renderIcons() {
        icons.clear();
        for (int px : {22, 32, 48, 64}) icons.push_back(renderIcon(px, accent));
    }

    void setRegistered(bool on) {
        if (registered == on) return;
        registered = on;
        ST_LOG_INFO(kTag, "{}", on ? "tray icon shown (StatusNotifierItem)" : "no tray (no StatusNotifierWatcher / host)");
        if (owner->onRegistered) owner->onRegistered(on);
    }

    void emit(const char* path, const char* iface, const char* signal, GVariant* params) {
        if (bus) g_dbus_connection_emit_signal(bus, nullptr, path, iface, signal, params, nullptr);
    }

    // ---- the menu ---------------------------------------------------------------------------------------------
    MenuState state() const {
        MenuState s;
        if (owner->menuState) {
            try {
                s = owner->menuState();
            } catch (...) {
            }
        }
        return s;
    }

    GVariant* itemProps(int id) const {
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
        auto label = [&](const wchar_t* text) {
            g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(toUtf8(text).c_str()));
        };
        switch (id) {
        case 0: g_variant_builder_add(&b, "{sv}", "children-display", g_variant_new_string("submenu")); break;
        case kPlay: label(shown.playing ? tr(L"Duraklat") : tr(L"Oynat")); break;
        case kNext: label(tr(L"Sonraki")); break;
        case kPrev: label(tr(L"Önceki")); break;
        case kPrivate:
            label(tr(L"Gizli oturum"));
            g_variant_builder_add(&b, "{sv}", "toggle-type", g_variant_new_string("checkmark"));
            g_variant_builder_add(&b, "{sv}", "toggle-state", g_variant_new_int32(shown.privateSession ? 1 : 0));
            break;
        case kSupport: label(tr(L"ShadeTube'a destek ol")); break;
        case kShow: label(tr(L"ShadeTube'u göster")); break;
        case kQuit: label(tr(L"Çıkış")); break;
        case kSep1:
        case kSep2: g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string("separator")); break;
        default: break;
        }
        if ((id == kPlay || id == kNext || id == kPrev) && !shown.hasTrack)
            g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(FALSE));
        return g_variant_builder_end(&b);
    }

    GVariant* layout(int parent, int depth) const {
        GVariantBuilder kids;
        g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
        if (parent == 0 && depth != 0)
            for (int id = kPlay; id <= kLast; ++id) {
                GVariantBuilder none;
                g_variant_builder_init(&none, G_VARIANT_TYPE("av"));
                g_variant_builder_add(&kids, "v", g_variant_new("(i@a{sv}av)", id, itemProps(id), &none));
            }
        return g_variant_new("(i@a{sv}av)", parent, itemProps(parent), &kids);
    }

    // Refreshes the state; true (and a new revision) when the menu changed.
    bool refresh() {
        const MenuState s = state();
        if (s.playing == shown.playing && s.hasTrack == shown.hasTrack && s.privateSession == shown.privateSession) return false;
        shown = s;
        ++revision;
        return true;
    }

    void clicked(int id) {
        Command c;
        switch (id) {
        case kPlay: c = Command::TogglePlay; break;
        case kNext: c = Command::Next; break;
        case kPrev: c = Command::Previous; break;
        case kPrivate: c = Command::PrivateSession; break;
        case kSupport: c = Command::Support; break;
        case kShow: c = Command::Show; break;
        case kQuit: c = Command::Quit; break;
        default: return;
        }
        if ((c == Command::TogglePlay || c == Command::Next || c == Command::Previous) && !shown.hasTrack) return;
        // Outside the D-Bus handler (Quit tears everything down).
        later([o = owner, c] {
            if (o->onCommand) o->onCommand(c);
        });
    }

    // Runs `fn` from the main loop soon, unless the item is gone by then.
    void later(std::function<void()> fn) {
        auto* job = new std::pair<std::weak_ptr<int>, std::function<void()>>(life, std::move(fn));
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            [](gpointer p) -> gboolean {
                auto* j = static_cast<std::pair<std::weak_ptr<int>, std::function<void()>>*>(p);
                if (j->first.lock()) j->second();
                return G_SOURCE_REMOVE;
            },
            job, [](gpointer p) { delete static_cast<std::pair<std::weak_ptr<int>, std::function<void()>>*>(p); });
    }

    void menuCall(const std::string_view m, GVariant* params, GDBusMethodInvocation* inv) {
        if (m == "GetLayout") {
            gint32 parent = 0, depth = -1;
            GVariantIter* names = nullptr;
            g_variant_get(params, "(iias)", &parent, &depth, &names);
            if (names) g_variant_iter_free(names);
            refresh();
            if (parent != 0 && (parent < kPlay || parent > kLast)) {
                g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error", "no such item");
                return;
            }
            g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", revision, layout(parent, depth)));
        } else if (m == "GetGroupProperties") {
            GVariantIter* ids = nullptr;
            GVariantIter* names = nullptr;
            g_variant_get(params, "(aias)", &ids, &names);
            GVariantBuilder b;
            g_variant_builder_init(&b, G_VARIANT_TYPE("a(ia{sv})"));
            gint32 id = 0;
            while (ids && g_variant_iter_next(ids, "i", &id))
                if (id >= 0 && id <= kLast) g_variant_builder_add(&b, "(i@a{sv})", id, itemProps(id));
            if (ids) g_variant_iter_free(ids);
            if (names) g_variant_iter_free(names);
            g_dbus_method_invocation_return_value(inv, g_variant_new("(a(ia{sv}))", &b));
        } else if (m == "GetProperty") {
            gint32 id = 0;
            const gchar* name = nullptr;
            g_variant_get(params, "(i&s)", &id, &name);
            GVariant* props = itemProps(id);
            GVariant* v = g_variant_lookup_value(props, name, nullptr);
            g_variant_unref(g_variant_ref_sink(props));
            if (!v) {
                g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error", "no such property");
                return;
            }
            g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
            g_variant_unref(v);
        } else if (m == "Event") {
            gint32 id = 0;
            const gchar* event = nullptr;
            GVariant* data = nullptr;
            guint32 ts = 0;
            g_variant_get(params, "(i&svu)", &id, &event, &data, &ts);
            if (data) g_variant_unref(data);
            if (event && std::string_view(event) == "clicked") clicked(id);
            g_dbus_method_invocation_return_value(inv, nullptr);
        } else if (m == "EventGroup") {
            GVariantIter* events = nullptr;
            g_variant_get(params, "(a(isvu))", &events);
            gint32 id = 0;
            const gchar* event = nullptr;
            GVariant* data = nullptr;
            guint32 ts = 0;
            while (events && g_variant_iter_next(events, "(i&svu)", &id, &event, &data, &ts)) {
                if (event && std::string_view(event) == "clicked") clicked(id);
                if (data) g_variant_unref(data);
            }
            if (events) g_variant_iter_free(events);
            GVariantBuilder none;
            g_variant_builder_init(&none, G_VARIANT_TYPE("ai"));
            g_dbus_method_invocation_return_value(inv, g_variant_new("(ai)", &none));
        } else if (m == "AboutToShow") {
            g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", refresh() ? TRUE : FALSE));
        } else if (m == "AboutToShowGroup") {
            const bool changed = refresh();
            GVariantBuilder upd, err;
            g_variant_builder_init(&upd, G_VARIANT_TYPE("ai"));
            g_variant_builder_init(&err, G_VARIANT_TYPE("ai"));
            if (changed) g_variant_builder_add(&upd, "i", 0);
            g_dbus_method_invocation_return_value(inv, g_variant_new("(aiai)", &upd, &err));
        } else {
            g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "unknown method");
        }
    }

    // ---- the item ---------------------------------------------------------------------------------------------
    GVariant* itemProperty(std::string_view n) const {
        if (n == "Category") return g_variant_new_string("ApplicationStatus");
        if (n == "Id") return g_variant_new_string("shadetube");
        if (n == "Title") return g_variant_new_string("ShadeTube");
        if (n == "Status") return g_variant_new_string("Active");
        if (n == "IconThemePath" || n == "IconName" || n == "OverlayIconName" || n == "AttentionIconName" ||
            n == "AttentionMovieName")
            return g_variant_new_string("");
        if (n == "IconPixmap") return pixmapsVariant(icons);
        if (n == "OverlayIconPixmap" || n == "AttentionIconPixmap") return pixmapsVariant({});
        if (n == "ToolTip") {
            std::string title = tooltip, text;
            if (const auto nl = tooltip.find('\n'); nl != std::string::npos) {
                title = tooltip.substr(0, nl);
                text = tooltip.substr(nl + 1);
            }
            if (!g_utf8_validate(text.c_str(), -1, nullptr)) text.clear();
            return g_variant_new("(s@a(iiay)ss)", "", pixmapsVariant({}), title.c_str(), text.c_str());
        }
        if (n == "ItemIsMenu") return g_variant_new_boolean(FALSE);
        if (n == "Menu") return g_variant_new_object_path(kMenuPath);
        return nullptr;
    }

    GVariant* menuProperty(std::string_view n) const {
        if (n == "Version") return g_variant_new_uint32(3);
        if (n == "TextDirection") return g_variant_new_string("ltr");
        if (n == "Status") return g_variant_new_string("normal");
        if (n == "IconThemePath") return g_variant_new_strv(nullptr, 0);
        return nullptr;
    }

    static void onCall(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* method, GVariant* params,
                       GDBusMethodInvocation* inv, gpointer p) {
        auto* self = static_cast<Impl*>(p);
        const std::string_view m = method;
        if (std::string_view(iface) == kMenuIface) return self->menuCall(m, params, inv);
        if (m == "Activate" || m == "SecondaryActivate")
            self->later([o = self->owner] {
                if (o->onActivate) o->onActivate();
            });
        // ContextMenu: hosts show the dbusmenu themselves. Scroll: nothing.
        g_dbus_method_invocation_return_value(inv, nullptr);
    }

    static GVariant* onGet(GDBusConnection*, const gchar*, const gchar*, const gchar* iface, const gchar* name, GError** error,
                           gpointer p) {
        const auto* self = static_cast<const Impl*>(p);
        GVariant* v = std::string_view(iface) == kMenuIface ? self->menuProperty(name) : self->itemProperty(name);
        if (!v) g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "unknown property %s", name);
        return v;
    }

    // ---- the watcher ------------------------------------------------------------------------------------------
    void registerWithWatcher() {
        g_dbus_connection_call(
            bus, kWatcher, "/StatusNotifierWatcher", kWatcher, "RegisterStatusNotifierItem",
            g_variant_new("(s)", service.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, cancel,
            [](GObject* src, GAsyncResult* res, gpointer p) {
                GError* err = nullptr;
                GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
                if (!r) {
                    if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
                        ST_LOG_INFO(kTag, "StatusNotifierWatcher refused the item: {}", err ? err->message : "?");
                    if (err) g_error_free(err);
                    return;
                }
                g_variant_unref(r);
                static_cast<Impl*>(p)->checkHost();
            },
            this);
    }

    // A watcher without a host shows nothing: only then is the tray "added".
    void checkHost() {
        g_dbus_connection_call(
            bus, kWatcher, "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get",
            g_variant_new("(ss)", kWatcher, "IsStatusNotifierHostRegistered"), G_VARIANT_TYPE("(v)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, cancel,
            [](GObject* src, GAsyncResult* res, gpointer p) {
                GError* err = nullptr;
                GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
                if (g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                    g_error_free(err);
                    return;   // the item is gone
                }
                bool host = true;   // a watcher that can't say: assume it shows items
                if (r) {
                    GVariant* v = nullptr;
                    g_variant_get(r, "(v)", &v);
                    if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN)) host = g_variant_get_boolean(v);
                    if (v) g_variant_unref(v);
                    g_variant_unref(r);
                }
                if (err) g_error_free(err);
                static_cast<Impl*>(p)->setRegistered(host);
            },
            this);
    }
};

Item::Item() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }

Item::~Item() = default;

bool Item::registered() const { return impl_->registered; }

void Item::start() {
    auto& d = *impl_;
    if (d.bus) return;
    GError* err = nullptr;
    d.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!d.bus) {
        ST_LOG_INFO(kTag, "no session bus: no tray ({})", err ? err->message : "?");
        if (err) g_error_free(err);
        return;
    }
    d.node = g_dbus_node_info_new_for_xml(kIntrospection, &err);
    if (!d.node) {
        if (err) g_error_free(err);
        return;
    }
    d.renderIcons();
    static const GDBusInterfaceVTable vtable = {&Impl::onCall, &Impl::onGet, nullptr, {nullptr}};
    d.itemId = g_dbus_connection_register_object(d.bus, kItemPath, g_dbus_node_info_lookup_interface(d.node, kItemIface),
                                                 &vtable, &d, nullptr, nullptr);
    d.menuId = g_dbus_connection_register_object(d.bus, kMenuPath, g_dbus_node_info_lookup_interface(d.node, kMenuIface),
                                                 &vtable, &d, nullptr, nullptr);
    if (!d.itemId || !d.menuId) {
        ST_LOG_WARN(kTag, "StatusNotifierItem not exported");
        return;
    }
    d.shown = d.state();
    // In a Flatpak a name of our own is not allowed: the watcher takes the sender's unique name with the path.
    if (inFlatpak()) {
        d.service = kItemPath;
    } else {
        d.service = std::format("org.kde.StatusNotifierItem-{}-1", static_cast<long>(getpid()));
        d.ownId = g_bus_own_name_on_connection(d.bus, d.service.c_str(), G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE, nullptr, nullptr,
                                               nullptr, nullptr);
    }
    d.watchId = g_bus_watch_name_on_connection(
        d.bus, kWatcher, G_BUS_NAME_WATCHER_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, gpointer p) { static_cast<Impl*>(p)->registerWithWatcher(); },
        [](GDBusConnection*, const gchar*, gpointer p) { static_cast<Impl*>(p)->setRegistered(false); }, &d, nullptr);
}

void Item::setTooltip(const std::string& text) {
    if (text == impl_->tooltip) return;
    impl_->tooltip = text;
    impl_->emit(kItemPath, kItemIface, "NewToolTip", nullptr);
    // Some hosts show the playing state in the menu without re-asking: keep it fresh.
    if (impl_->bus && impl_->refresh()) impl_->emit(kMenuPath, kMenuIface, "LayoutUpdated", g_variant_new("(ui)", impl_->revision, 0));
}

void Item::setAccent(uint32_t rgb) {
    if (rgb == impl_->accent) return;
    impl_->accent = rgb;
    if (!impl_->bus) return;
    impl_->renderIcons();
    impl_->emit(kItemPath, kItemIface, "NewIcon", nullptr);
}

} // namespace st::app::sni
