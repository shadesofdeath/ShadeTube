// The running instance's side of app/Instance.h (Linux).
#include "app/Instance.h"

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <gio/gio.h>

#include <cstdlib>
#include <deque>

namespace st::app::instance {

namespace {

struct Pending {
    enum class Kind { Activate, OpenLink, Command } kind;
    std::wstring arg;
};

struct State {
    Handlers handlers;
    bool set = false;
    bool exiting = false;
    std::deque<Pending> queue;   // before App's handlers exist
};
State& state() {
    static State s;
    return s;
}

void deliver(Pending p) {
    auto& s = state();
    if (s.exiting) return;   // a request racing the exit: the process is going away
    if (!s.set) {
        if (s.queue.size() < 16) s.queue.push_back(std::move(p));
        return;
    }
    // Outside the D-Bus / GApplication signal (the handlers may open windows).
    Dispatcher::post([p = std::move(p)] {
        auto& st = state();
        if (!st.set || st.exiting) return;
        switch (p.kind) {
        case Pending::Kind::Activate:
            if (st.handlers.activate) st.handlers.activate();
            break;
        case Pending::Kind::OpenLink:
            if (st.handlers.openLink) st.handlers.openLink(p.arg);
            break;
        case Pending::Kind::Command:
            if (st.handlers.command) st.handlers.command(p.arg);
            break;
        }
    });
}

} // namespace

std::string appId() {
    const char* v = std::getenv("SHADETUBE_APP_ID");
    if (v && *v && g_application_id_is_valid(v)) return v;
    return kDefaultAppId;
}

void setHandlers(Handlers h) {
    auto& s = state();
    s.handlers = std::move(h);
    s.set = true;
    auto queued = std::move(s.queue);
    s.queue.clear();
    for (auto& p : queued) deliver(std::move(p));
}

void clearHandlers() {
    auto& s = state();
    s.handlers = {};
    s.set = false;
}

void deliverActivate() { deliver({Pending::Kind::Activate, {}}); }
void deliverOpenLink(std::wstring link) { deliver({Pending::Kind::OpenLink, std::move(link)}); }
void deliverCommand(std::wstring command) { deliver({Pending::Kind::Command, std::move(command)}); }

void beginExit() {
    auto& s = state();
    if (s.exiting) return;
    s.exiting = true;
    GApplication* app = g_application_get_default();
    GDBusConnection* bus = app ? g_application_get_dbus_connection(app) : nullptr;
    if (!bus) return;
    // The name goes now; GApplication's own bookkeeping doesn't mind (it never asks again).
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                              "ReleaseName", g_variant_new("(s)", appId().c_str()), G_VARIANT_TYPE("(u)"),
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
    if (r) g_variant_unref(r);
    if (err) {
        ST_LOG_WARN("app", "exit: the bus name stayed ({})", err->message);
        g_error_free(err);
    }
}

bool exiting() { return state().exiting; }

} // namespace st::app::instance
