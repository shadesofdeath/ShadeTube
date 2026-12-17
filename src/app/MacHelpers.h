#pragma once
// Native macOS helpers bridging Foundation, AppKit, CoreServices, Network, and AudioToolbox into src/app.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace st::app::mac {

enum class SpecialDir { Music, Documents, Pictures, Downloads };

std::wstring userSpecialDir(SpecialDir dir);
std::wstring userRealName();
void quitCocoaApp();

bool systemUsesLightTheme();
void installSystemObservers(std::function<void()> onThemeChanged, std::function<void()> onMotionChanged);
void removeSystemObservers();

void wakeEventLoop();
void pumpAppEvents(double timeoutMs, bool wait);
bool appInView();

std::string collationKey(std::wstring_view text, std::string_view locale);
bool queryMetered();
std::string countryName(std::string_view isoCode);

struct RadioHttpResult {
    enum class Status { Ok, Canceled, Unreachable, Error };
    Status status = Status::Error;
    int httpStatus = 0;
    std::string body;
    std::string message;
};

RadioHttpResult radioHttpGet(const std::string& url,
                             const std::string& userAgent,
                             size_t maxBodyBytes,
                             int maxRedirects,
                             std::chrono::steady_clock::time_point deadline,
                             const std::function<bool()>& isCancelled);

class PodcastStream {
public:
    struct OpenInfo {
        bool ok = false;
        int status = 0;
        std::string finalUrl;
        std::string contentType;
        int64_t contentLength = -1;
        int64_t rangeTotal = -1;
        std::string error;
    };

    PodcastStream();
    ~PodcastStream();
    PodcastStream(const PodcastStream&) = delete;
    PodcastStream& operator=(const PodcastStream&) = delete;

    OpenInfo open(const std::string& userAgent,
                  const std::string& url,
                  const std::wstring& headers,
                  int maxRedirects,
                  const std::function<bool(const std::string&)>& allowUrl);

    // Returns >0 bytes read, 0 on clean EOF, -1 on read error (errorMsg populated).
    int readSome(char* buf, size_t n, std::string& errorMsg);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct AudioProbe {
    int durationMs = 0;
    std::string title;
    std::string artist;
    std::string albumArtist;
    std::string album;
    std::string genre;
    std::string disc;
    std::string track;
    std::string date;
    std::string picture;
};

bool probeAudioFile(const std::string& filePath, bool withPicture, AudioProbe& out);

} // namespace st::app::mac

namespace st::app::instance {

bool tryForward(const std::wstring& openLink, const std::wstring& commandName, bool autostart);
void startServer();
void stopServer();

} // namespace st::app::instance
