#pragma once
// core/Http internals shared by Http.cpp and the platform transports (Http_win.cpp / Http_linux.cpp). Not for other
// modules.
#include <string_view>

namespace st::http::detail {

extern const char kUserAgent[];   // a browser's, as YouTube and the other web APIs expect
bool startsWithNoCase(std::string_view s, std::string_view prefix);

} // namespace st::http::detail
