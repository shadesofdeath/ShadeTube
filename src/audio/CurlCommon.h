#pragma once
// libcurl helpers of st_audio's own transfers on Linux (stream downloads, live radio): the app-wide proxy setting
// (core/Proxy) on a handle, the options every one of them sets, readable errors. Internal to st_audio (Linux only).
#include <cstdint>
#include <string>

#include <curl/curl.h>

namespace st::audio::curl {

// curl_global_init once per process (thread-safe).
void ensureInit();

// The proxy setting now (core/Proxy) on `easy`: Sistem = the environment's (http_proxy / https_proxy / no_proxy, as
// curl reads them), Kapalı = none, HTTP / SOCKS5 = that server (names resolved by a SOCKS5 proxy: socks5h), with its
// credentials and "Yerel adresleri atla". Returns the generation it applied (core/Proxy generation()).
uint64_t applyProxy(CURL* easy);

// Common options: no signals, the user agent, connect timeout, a stall timeout (no byte for `stallSeconds`), TLS
// verification on, redirects (`follow`; https never to plain http when `secureOnly`), raw bodies (no decoding).
void setCommon(CURL* easy, const std::string& userAgent, long connectSeconds, long stallSeconds, bool follow,
               bool secureOnly);

// "what: <curl's message>" with the error buffer's detail when it has one.
std::string error(const char* what, CURLcode code, const char* errorBuffer = nullptr);

// A response header line ("Name: value\r\n") split; false for the status line and the blank line.
bool parseHeader(const char* data, size_t size, std::string& lowerName, std::string& value);

} // namespace st::audio::curl
