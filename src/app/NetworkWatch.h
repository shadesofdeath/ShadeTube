#pragma once
// Tells the UI thread when the PC's network connectivity changes, so something waiting to try again after a network
// failure (the Spotify session's connect and token renewal) goes at once instead of when its backoff wait ends.
// Windows 10 2004+: NotifyNetworkConnectivityHintChange (fires only when internet access comes back); older ones:
// NotifyIpInterfaceChange (any interface change: an address, an adapter coming up). Both resolved at runtime; changes
// arriving close together make one call.
#include "core/Async.h"

#include <atomic>
#include <functional>
#include <memory>

namespace st::app {

class NetworkWatch {
public:
    // `changed` runs on the UI thread (Dispatcher).
    explicit NetworkWatch(std::function<void()> changed);
    ~NetworkWatch();
    NetworkWatch(const NetworkWatch&) = delete;
    NetworkWatch& operator=(const NetworkWatch&) = delete;

    bool active() const { return handle_ != nullptr; }

    struct State;   // shared with the OS callback (outlives this object until the callback is cancelled)

private:
    std::shared_ptr<State> state_;
    void* handle_ = nullptr;
};

} // namespace st::app
