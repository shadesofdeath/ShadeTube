#pragma once
// core/Proxy internals shared by Proxy.cpp and the platform parts (Proxy_win.cpp / Proxy_linux.cpp). Not for other
// modules.
#include "core/Proxy.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

namespace st::proxy::detail {

inline constexpr char kTag[] = "proxy";

struct State {
    std::mutex m;
    Config config;
    std::function<void(const Report&)> listener;
    Report last;
};
State& state();

extern std::atomic<int> g_mode;
extern std::atomic<uint64_t> g_generation;

std::string where(const std::string& host, uint16_t port);   // "host:port" ("[v6]:port")
void reportProblem(const Report& r);   // logs it; a proxyDown one is kept (lastProblem) and goes to the listener
void reportSuccess();

// The platform part's reaction to a configure() that changed the setting (Windows: the bridge starts listening).
void configured();

} // namespace st::proxy::detail
