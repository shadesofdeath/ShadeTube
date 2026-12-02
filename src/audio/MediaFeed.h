#pragma once
// A track as a cast device fetches it over HTTP (app/CastMedia): random access to its bytes in one of three shapes.
//
//   - Original: the stream's own bytes (YouTube's AAC or Opus, a podcast's MP3, a downloaded / local / song-cache
//     file), read through the engine's ProgressiveBuffer: ranged downloads into a memory-mapped temporary file (a local
//     file is mapped as it is), a read anywhere moves the download there, and a stream that arrives whole goes to the
//     song cache (onComplete) as when it plays here.
//   - Wav / L16: the track decoded (Decoder: the built-in Opus / Vorbis, else Media Foundation) to 16-bit stereo PCM at
//     its own rate: a RIFF WAVE file (44-byte header, little-endian) or DLNA's raw audio/L16 (big-endian, no header),
//     for a renderer that can't play the original format. The length follows the duration (the container's, else the
//     hint), so a renderer may ask for any byte range: a range away from where the decoder stands seeks it (exact to
//     the sample by the decoded blocks' time stamps); audio that ends early is padded with silence, more is cut.
//     No equalizer, normalisation or limiter: the device plays the track as it is.
//
// Reads block (the server's connection threads; Media Foundation is started on each calling thread); cancel() from any
// thread fails them. Thread-safe.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace st::audio {

class ProgressiveBuffer;

class MediaFeed {
public:
    enum class Shape { Original, Wav, L16 };
    struct Source {
        std::string url;               // or
        std::wstring localPath;        // a file on this PC
        int64_t contentLength = 0;     // 0 = probed
        std::string mimeType;          // the original's type ("audio/mp4", "audio/webm", "audio/mpeg"...)
        int64_t durationMsHint = 0;    // PCM shapes: when the container has no duration
        std::function<void(const uint8_t* data, int64_t length)> onComplete;   // see StreamSource::onComplete
        std::wstring userAgent;        // see StreamSource::userAgent ("" = the default)
    };

    MediaFeed(Source source, Shape shape);
    ~MediaFeed();
    MediaFeed(const MediaFeed&) = delete;
    MediaFeed& operator=(const MediaFeed&) = delete;

    Shape shape() const { return shape_; }
    // Starts the download (the first length() / read() does it otherwise): a prepared next track starts early.
    void prefetch();
    // Blocks until the total length is known (Original: the stream's; PCM: once the decoder opened). -1 = failed.
    int64_t length();
    // Up to `size` bytes at `offset`: the count (> 0), 0 at / past the end, -1 on failure or cancel.
    int64_t read(int64_t offset, uint8_t* dst, size_t size);
    // "audio/mp4" / "audio/wav" / "audio/L16;rate=48000;channels=2" (PCM: valid after length()).
    std::string contentType() const;
    uint32_t sampleRate() const { return rate_.load(); }
    void cancel();
    bool failed() const { return failed_.load(); }
    // The original's download failed for good with 403 / 404 / 410: its URL most likely expired.
    bool expired() const;
    std::string error() const;

    // The WAVE header for `frames` stereo 16-bit frames at `rate` (exposed for tests).
    static std::string wavHeader(uint32_t rate, int64_t frames);

private:
    struct Pcm;
    bool openPcm();   // mu_ held
    int64_t readPcm(int64_t offset, uint8_t* dst, size_t size);
    std::shared_ptr<ProgressiveBuffer> buffer();   // started on first use
    void setError(std::string e);

    const Source source_;
    const Shape shape_;
    mutable std::mutex mu_;      // the decoder (held while decoding, which may block in the buffer)
    mutable std::mutex bufMu_;   // buffer_, error_
    std::shared_ptr<ProgressiveBuffer> buffer_;
    std::unique_ptr<Pcm> pcm_;
    std::atomic<uint32_t> rate_{0};
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> failed_{false};
    std::string error_;
};

} // namespace st::audio
