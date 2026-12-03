#pragma once
// core/Http internals shared by Http.cpp and the platform transports (Http_win.cpp / Http_linux.cpp). Not for other
// modules.
#include <atomic>
#include <string_view>

namespace st::http::detail {

extern const char kUserAgent[];   // a browser's, as YouTube and the other web APIs expect
bool startsWithNoCase(std::string_view s, std::string_view prefix);

// cancelAll() was called: the app is quitting.
extern std::atomic<bool> g_quitting;
inline bool quitting() { return g_quitting.load(std::memory_order_relaxed); }
// A request that only reads (GET, HEAD): the kind cancelAll() stops.
bool readOnly(std::string_view method);

} // namespace st::http::detail
