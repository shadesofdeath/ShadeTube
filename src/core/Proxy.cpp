// The platform-neutral part of core/Proxy: the setting, its generation and the problem reports. The transports are in
// Proxy_win.cpp (WinHTTP sessions and the in-process bridge) and Proxy_linux.cpp (libcurl's own proxy support).
#include "core/Proxy.h"

#include "core/Log.h"
#include "core/ProxyInternal.h"

#include <atomic>
#include <format>
#include <mutex>

namespace st::proxy {

namespace detail {

State& state() {
    static State* s = new State;   // never destroyed: bridge / worker threads may still read it at exit
    return *s;
}

std::atomic<int> g_mode{static_cast<int>(Mode::System)};
std::atomic<uint64_t> g_generation{1};

std::string where(const std::string& host, uint16_t port) { return authority(Target{host, port}); }

void reportProblem(const Report& r) {
    if (r.problem == Problem::None) return;
    ST_LOG_WARN(kTag, "{}", r.detail);
    if (!proxyDown(r.problem)) return;
    std::function<void(const Report&)> listener;
    {
        auto& s = state();
        std::lock_guard lock(s.m);
        s.last = r;
        listener = s.listener;
    }
    if (listener) listener(r);
}

void reportSuccess() {
    auto& s = state();
    std::lock_guard lock(s.m);
    s.last = {};
}

} // namespace detail

using detail::kTag;
using detail::state;
using detail::where;
using detail::g_generation;
using detail::g_mode;

const char* modeName(Mode m) {
    switch (m) {
    case Mode::Off: return "off";
    case Mode::Http: return "http";
    case Mode::Socks5: return "socks5";
    default: return "system";
    }
}

std::optional<Mode> parseMode(std::string_view s) {
    if (s == "system") return Mode::System;
    if (s == "off") return Mode::Off;
    if (s == "http") return Mode::Http;
    if (s == "socks5") return Mode::Socks5;
    return std::nullopt;
}

bool proxyDown(Problem p) { return p != Problem::None && p != Problem::Refused; }

void configure(Config config) {
    {
        auto& s = state();
        std::lock_guard lock(s.m);
        if (s.config == config) return;
        s.config = std::move(config);
        s.last = {};
        g_mode.store(static_cast<int>(s.config.mode));
        g_generation.fetch_add(1);   // the bridge's tunnels of the old setting end (relay())
        if (s.config.named())
            ST_LOG_INFO(kTag, "{} proxy {}{}{}", s.config.mode == Mode::Http ? "HTTP" : "SOCKS5",
                        s.config.usable() ? where(s.config.host, s.config.port) : std::string("(no address)"),
                        s.config.user.empty() ? "" : " with a user name", s.config.bypassLocal ? ", local addresses direct" : "");
        else
            ST_LOG_INFO(kTag, "{}", s.config.mode == Mode::Off ? "no proxy (direct)" : "the system proxy");
    }
    detail::configured();
}

Config current() {
    auto& s = state();
    std::lock_guard lock(s.m);
    return s.config;
}

Mode mode() { return static_cast<Mode>(g_mode.load()); }
bool named() { return mode() == Mode::Http || mode() == Mode::Socks5; }
uint64_t generation() { return g_generation.load(); }

void setListener(std::function<void(const Report&)> listener) {
    auto& s = state();
    std::lock_guard lock(s.m);
    s.listener = std::move(listener);
}

Report lastProblem() {
    auto& s = state();
    std::lock_guard lock(s.m);
    return s.last;
}


} // namespace st::proxy
