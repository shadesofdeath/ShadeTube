#pragma once
// libcurl helpers of st_audio's own transfers on Linux (stream downloads, live radio): a handle set up like the shared
// transport's (core/Http prepareCurl: the process-wide connection pool / DNS cache / TLS sessions, dropped on a
// network change, and the app-wide proxy), the proxy status fed after each transfer, the options every one of them
// sets, readable errors. Internal to st_audio (Linux only).
#include <cstdint>
#include <string>

#include <curl/curl.h>

namespace st::audio::curl {

// curl_global_init once per process (thread-safe).
void ensureInit();

// `easy` set up for a request to `url` (core/Http prepareCurl: URL, the shared pool, http / https only, the proxy
// setting now). Returns the proxy generation it applied (core/Proxy generation()): a transfer whose generation is no
// longer current reconnects. Call setCommon after it (its redirect rules win).
uint64_t prepare(CURL* easy, const std::string& url);

// A transfer ended (CURLMSG_DONE): the proxy status in Ayarlar follows (core/Proxy reportCurl).
void report(CURL* easy, CURLcode code);

// Common options: no signals, the user agent, connect timeout, a stall timeout (no byte for `stallSeconds`), TLS
// verification on, redirects (`follow`; https never to plain http when `secureOnly`), raw bodies (no decoding).
void setCommon(CURL* easy, const std::string& userAgent, long connectSeconds, long stallSeconds, bool follow,
               bool secureOnly);

// "what: <curl's message>" with the error buffer's detail when it has one.
std::string error(const char* what, CURLcode code, const char* errorBuffer = nullptr);

// A response header line ("Name: value\r\n") split; false for the status line and the blank line.
bool parseHeader(const char* data, size_t size, std::string& lowerName, std::string& value);

} // namespace st::audio::curl
