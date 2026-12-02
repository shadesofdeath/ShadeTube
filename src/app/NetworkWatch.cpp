#include "app/NetworkWatch.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include "core/Dispatcher.h"
#include "core/Log.h"

namespace st::app {

struct NetworkWatch::State : std::enable_shared_from_this<NetworkWatch::State> {
    std::function<void()> changed;
    std::atomic<bool> alive{true};
    std::atomic<bool> pending{false};   // a call is queued on the UI thread: later changes ride along

    void fire() {
        if (!alive || pending.exchange(true)) return;
        Dispatcher::post([self = shared_from_this()] {
            self->pending = false;
            if (self->alive && self->changed) self->changed();
        });
    }
};

namespace {

// NL_NETWORK_CONNECTIVITY_HINT (nldef.h, Windows 10 2004+), declared here: the SDK hides it behind NTDDI_VERSION.
struct ConnectivityHint {
    int level;   // NL_NETWORK_CONNECTIVITY_LEVEL_HINT: 0 unknown, 1 none, 2 local access, 3 internet, 4 constrained, 5 hidden
    int cost;
    BOOLEAN approachingDataLimit, overDataLimit, roaming;
};
using HintCallback = void(WINAPI*)(void* context, ConnectivityHint hint);
using NotifyHintChange = DWORD(WINAPI*)(HintCallback callback, void* context, BOOLEAN initialNotification, HANDLE* handle);

void WINAPI onHint(void* context, ConnectivityHint hint) {
    if (hint.level == 3 || hint.level == 4) static_cast<NetworkWatch::State*>(context)->fire();   // internet access (again)
}

void WINAPI onInterface(void* context, MIB_IPINTERFACE_ROW*, MIB_NOTIFICATION_TYPE type) {
    if (type != MibInitialNotification) static_cast<NetworkWatch::State*>(context)->fire();
}

} // namespace

NetworkWatch::NetworkWatch(std::function<void()> changed) : state_(std::make_shared<State>()) {
    state_->changed = std::move(changed);
    HANDLE h = nullptr;
    HMODULE iphlp = GetModuleHandleW(L"iphlpapi.dll");
    if (!iphlp) iphlp = LoadLibraryW(L"iphlpapi.dll");
    const auto notifyHint = iphlp ? reinterpret_cast<NotifyHintChange>(GetProcAddress(iphlp, "NotifyNetworkConnectivityHintChange")) : nullptr;
    if (notifyHint && notifyHint(&onHint, state_.get(), FALSE, &h) == NO_ERROR && h) {
        handle_ = h;
        ST_LOG_INFO("app", "network watch: connectivity hints");
        return;
    }
    h = nullptr;
    if (NotifyIpInterfaceChange(AF_UNSPEC, &onInterface, state_.get(), FALSE, &h) == NO_ERROR && h) {
        handle_ = h;
        ST_LOG_INFO("app", "network watch: interface changes");
        return;
    }
    ST_LOG_WARN("app", "network watch unavailable: retries wait for their backoff");
}

NetworkWatch::~NetworkWatch() {
    state_->alive = false;
    // Returns once no callback runs any more: the State may go after it (posted calls hold their own reference).
    if (handle_) CancelMibChangeNotify2(static_cast<HANDLE>(handle_));
}

} // namespace st::app
