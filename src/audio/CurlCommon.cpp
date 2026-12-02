#include "audio/CurlCommon.h"

#include "core/Proxy.h"

#include <format>
#include <mutex>

namespace st::audio::curl {

void ensureInit() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

uint64_t applyProxy(CURL* easy) {
    // generation() first: a change while this runs makes the transfer stale at once (it reconnects), never the reverse.
    const uint64_t generation = proxy::generation();
    const proxy::Config c = proxy::current();
    switch (c.mode) {
    case proxy::Mode::System:
        break;   // curl reads http_proxy / https_proxy / all_proxy / no_proxy itself
    case proxy::Mode::Off:
        curl_easy_setopt(easy, CURLOPT_PROXY, "");
        curl_easy_setopt(easy, CURLOPT_NOPROXY, "*");
        break;
    case proxy::Mode::Http:
    case proxy::Mode::Socks5: {
        if (!c.usable()) {
            // Never direct: an address nothing listens on, so every request fails (as the bridge does on Windows).
            curl_easy_setopt(easy, CURLOPT_PROXY, "http://0.0.0.0:9");
            break;
        }
        const bool v6 = c.host.find(':') != std::string::npos && c.host.front() != '[';
        const std::string host = v6 ? "[" + c.host + "]" : c.host;
        const std::string url = std::format("{}://{}:{}", c.mode == proxy::Mode::Http ? "http" : "socks5h", host, c.port);
        curl_easy_setopt(easy, CURLOPT_PROXY, url.c_str());
        if (!c.user.empty()) {
            curl_easy_setopt(easy, CURLOPT_PROXYUSERNAME, c.user.c_str());
            curl_easy_setopt(easy, CURLOPT_PROXYPASSWORD, c.password.c_str());
            curl_easy_setopt(easy, CURLOPT_PROXYAUTH, CURLAUTH_BASIC);
        }
        // "Yerel adresleri atla": this machine and the private ranges directly (judged without DNS, as on Windows).
        curl_easy_setopt(easy, CURLOPT_NOPROXY,
                         c.bypassLocal ? "localhost,127.0.0.0/8,::1,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,169.254.0.0/16,"
                                         "fc00::/7,fe80::/10,.local,.lan,.home,.internal"
                                       : "");
        break;
    }
    }
    return generation;
}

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
