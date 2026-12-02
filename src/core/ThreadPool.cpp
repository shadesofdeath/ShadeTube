#include "core/ThreadPool.h"

#include "core/Log.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <cassert>
#include <exception>

namespace st {

static ThreadPool* g_shared = nullptr;

ThreadPool& ThreadPool::shared() {
    assert(g_shared && "ThreadPool::setShared was not called");
    return *g_shared;
}
void ThreadPool::setShared(ThreadPool* pool) { g_shared = pool; }

ThreadPool::ThreadPool(unsigned workers) {
    threads_.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) {
        threads_.emplace_back([this, i](std::stop_token stop) {
#ifdef _WIN32
            SetThreadDescription(GetCurrentThread(), (L"st-worker-" + std::to_wstring(i)).c_str());
#else
            pthread_setname_np(pthread_self(), ("st-worker-" + std::to_string(i)).c_str());   // at most 15 characters
#endif
            run(stop);
        });
    }
}

ThreadPool::~ThreadPool() {
    for (auto& t : threads_) t.request_stop();
    cv_.notify_all();
    threads_.clear();  // joins
}

void ThreadPool::post(std::function<void()> task, Priority priority) {
    {
        std::lock_guard lock(mutex_);
        lanes_[static_cast<int>(priority)].push_back(std::move(task));
    }
    cv_.notify_one();
}

size_t ThreadPool::pending() const {
    std::lock_guard lock(mutex_);
    return lanes_[0].size() + lanes_[1].size() + lanes_[2].size();
}

size_t ThreadPool::running() const {
    std::lock_guard lock(mutex_);
    return running_;
}

bool ThreadPool::waitIdle(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return idle_.wait_for(lock, timeout, [&] {
        return running_ == 0 && lanes_[0].empty() && lanes_[1].empty() && lanes_[2].empty();
    });
}

void ThreadPool::run(std::stop_token stop) {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            const bool alive = cv_.wait(lock, stop, [&] {
                return !lanes_[0].empty() || !lanes_[1].empty() || !lanes_[2].empty();
            });
            if (!alive) return;
            for (auto& lane : lanes_) {
                if (!lane.empty()) {
                    task = std::move(lane.front());
                    lane.pop_front();
                    break;
                }
            }
            ++running_;
        }
        try {
            task();
        } catch (const std::exception& e) {
            ST_LOG_ERROR("pool", "unhandled task exception: {}", e.what());
        } catch (...) {
            ST_LOG_ERROR("pool", "unhandled non-standard task exception");
        }
        task = nullptr;   // its captures go before the task counts as done
        {
            std::lock_guard lock(mutex_);
            --running_;
            if (running_ == 0 && lanes_[0].empty() && lanes_[1].empty() && lanes_[2].empty()) idle_.notify_all();
        }
    }
}

} // namespace st
