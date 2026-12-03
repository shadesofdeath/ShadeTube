// NetworkWatch on Linux: GNetworkMonitor (NetworkManager's connectivity over D-Bus, the network portal in a Flatpak,
// netlink routes otherwise). "network-changed" with the network available, or connectivity becoming full, is the moment
// a waiting retry should go; changes close together make one call (State::fire).
#include "app/NetworkWatch.h"

#include "core/Dispatcher.h"
#include "core/Log.h"

#include <gio/gio.h>

namespace st::app {

struct NetworkWatch::State : std::enable_shared_from_this<NetworkWatch::State> {
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    std::atomic<bool> pending{false};
    GNetworkMonitor* monitor = nullptr;
    gulong handler = 0;
    bool wasAvailable = true;

    void fire() {
        if (!alive || pending.exchange(true)) return;
        Dispatcher::post([self = shared_from_this()] {
            self->pending = false;
            if (self->alive && self->changed) self->changed();
        });
    }
};

namespace {

void onChanged(GNetworkMonitor* m, gboolean available, gpointer p) {
    auto* s = static_cast<NetworkWatch::State*>(p);
    const bool full = g_network_monitor_get_connectivity(m) == G_NETWORK_CONNECTIVITY_FULL;
    // Like Windows' connectivity hint: only a network that is (still / again) usable is worth an early retry.
    if (available && (full || !s->wasAvailable)) s->fire();
    s->wasAvailable = available;
}

} // namespace

NetworkWatch::NetworkWatch(std::function<void()> changed) : state_(std::make_shared<State>()) {
    state_->changed = std::move(changed);
    GNetworkMonitor* m = g_network_monitor_get_default();   // a singleton owned by GIO
    if (!m) {
        ST_LOG_WARN("app", "network watch unavailable: retries wait for their backoff");
        return;
    }
    state_->monitor = m;
    state_->wasAvailable = g_network_monitor_get_network_available(m);
    state_->handler = g_signal_connect(m, "network-changed", G_CALLBACK(onChanged), state_.get());
    handle_ = m;
    ST_LOG_INFO("app", "network watch: GNetworkMonitor");
}

NetworkWatch::~NetworkWatch() {
    state_->alive = false;
    // The signal comes on the main context (this thread): after the disconnect no callback can still run.
    if (state_->monitor && state_->handler) g_signal_handler_disconnect(state_->monitor, state_->handler);
}

} // namespace st::app
