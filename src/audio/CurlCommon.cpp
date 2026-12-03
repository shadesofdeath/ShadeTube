#include "audio/CurlCommon.h"

#include "core/Http.h"
#include "core/Proxy.h"

#include <format>
#include <mutex>

namespace st::audio::curl {

void ensureInit() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

uint64_t prepare(CURL* easy, const std::string& url) {
    // generation() first: a change while this runs makes the transfer stale at once (it reconnects), never the reverse.
    const uint64_t generation = proxy::generation();
    http::prepareCurl(easy, url);
    return generation;
}

void report(CURL* easy, CURLcode code) { proxy::reportCurl(easy, static_cast<int>(code)); }

void setCommon(CURL* easy, const std::string& userAgent, long connectSeconds, long stallSeconds, bool follow,
               bool secureOnly) {
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, userAgent.c_str());
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, connectSeconds);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, stallSeconds);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, secureOnly ? "https" : "http,https");
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_2TLS));
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
}

std::string error(const char* what, CURLcode code, const char* errorBuffer) {
    if (code == CURLE_OPERATION_TIMEDOUT) return std::format("{} timed out", what);
    if (code == CURLE_COULDNT_CONNECT) return std::format("{}: cannot connect", what);
    if (code == CURLE_COULDNT_RESOLVE_HOST) return std::format("{}: host not found", what);
    if (errorBuffer && *errorBuffer) return std::format("{} failed ({})", what, errorBuffer);
    return std::format("{} failed ({})", what, curl_easy_strerror(code));
}

bool parseHeader(const char* data, size_t size, std::string& lowerName, std::string& value) {
    std::string_view line(data, size);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    lowerName.assign(line.substr(0, colon));
    for (auto& ch : lowerName)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    std::string_view v = line.substr(colon + 1);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
    value.assign(v);
    return true;
}

} // namespace st::audio::curl
