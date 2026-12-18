#include "app/NetworkWatch.h"

#include "core/Dispatcher.h"
#include "core/Log.h"

#import <Network/Network.h>

#include <atomic>
#include <chrono>
#include <mutex>

namespace st::app {

namespace {
constexpr auto kDebounce = std::chrono::milliseconds(250);
} // namespace

struct NetworkWatch::State {
    std::mutex m;
    std::function<void()> changed;
    std::atomic<bool> dead{false};
    std::atomic<bool> initialized{false};
    nw_path_status_t lastStatus = nw_path_status_invalid;
    bool pending = false;
    uint64_t timerId = 0;
    nw_path_monitor_t monitor = nullptr;
    dispatch_queue_t queue = nullptr;
};

NetworkWatch::NetworkWatch(std::function<void()> changed) {
    state_ = std::make_shared<State>();
    state_->changed = std::move(changed);
    state_->queue = dispatch_queue_create("io.github.shadesofdeath.ShadeTube.netwatch", DISPATCH_QUEUE_SERIAL);
    nw_path_monitor_t mon = nw_path_monitor_create();
    if (!mon) {
        ST_LOG_WARN("net", "nw_path_monitor_create failed; automatic reconnect paused");
        return;
    }
    state_->monitor = mon;
    handle_ = (__bridge void*)mon;

    std::weak_ptr<State> weak = state_;
    nw_path_monitor_set_queue(mon, state_->queue);
    nw_path_monitor_set_update_handler(mon, ^(nw_path_t path) {
        auto s = weak.lock();
        if (!s || s->dead) return;
        const nw_path_status_t status = nw_path_get_status(path);
        const bool wasInit = s->initialized.exchange(true);
        if (!wasInit) {
            s->lastStatus = status;
            return;
        }
        s->lastStatus = status;
        if (status == nw_path_status_unsatisfied) return;
        Dispatcher::post([weak] {
            auto s2 = weak.lock();
            if (!s2 || s2->dead) return;
            std::lock_guard lock(s2->m);
            if (s2->pending) return;
            s2->pending = true;
            s2->timerId = Dispatcher::postDelayed(kDebounce, [weak] {
                auto s3 = weak.lock();
                if (!s3 || s3->dead) return;
                std::function<void()> fn;
                {
                    std::lock_guard lock(s3->m);
                    s3->pending = false;
                    s3->timerId = 0;
                    fn = s3->changed;
                }
                if (fn) fn();
            });
        });
    });
    nw_path_monitor_start(mon);
}

NetworkWatch::~NetworkWatch() {
    if (!state_) return;
    state_->dead = true;
    {
        std::lock_guard lock(state_->m);
        if (state_->timerId) {
            Dispatcher::cancelDelayed(state_->timerId);
            state_->timerId = 0;
        }
        state_->changed = {};
    }
    if (state_->monitor) {
        nw_path_monitor_cancel(state_->monitor);
        state_->monitor = nullptr;
    }
    state_->queue = nullptr;
    handle_ = nullptr;
}

} // namespace st::app
