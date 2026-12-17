#pragma once

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <chrono>
#include <cstdint>
#include <string>

namespace st::youtube::alt::detail {

struct MacRequest {
    std::string method;
    std::string url;
    std::string headers; // "Name: value\r\n"...
    std::chrono::steady_clock::time_point deadline;
    std::size_t maxBody = 0;
    std::size_t maxErrorBody = 0;
    bool truncate = false;
    bool followRedirects = true;
    bool decompress = false;
};

struct MacResult {
    enum class Outcome {
        Ok,
        Canceled,
        InvalidUrl,
        Error,
        Unreachable,
    };
    Outcome outcome = Outcome::Ok;
    std::string errorMessage;
    int status = 0;
    std::string body;
    std::wstring contentRange;
    std::int64_t contentLength = -1;
};

MacResult macPerform(const MacRequest& rq, const YoutubeExplode::CancellationToken& ct);

} // namespace st::youtube::alt::detail
