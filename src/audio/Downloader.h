#pragma once
// Offline download of one track's audio stream, kept exactly as it is served: the AAC (MP4) or Opus (WebM) bytes are
// written verbatim, with no decoding or re-encoding, so the file has the stream's own quality and container. The bytes
// come through ProgressiveBuffer (the playback stack's short ranged requests, which googlevideo serves at full speed)
// or, for a song the song cache already holds, from that local file. They go to "<outPath>.part" next to the
// destination, which takes outPath's place only once every byte is written: a cancelled or failed download leaves no
// partial file behind, and a file already at outPath stays as it was.
// Blocking; call from a worker thread. Thread-safe across independent calls.
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace st::audio {

struct DownloadRequest {
    std::string url;             // googlevideo audio stream URL (from youtube::MatchService)
    std::wstring localPath;      // alternative source: copy this local file instead of fetching `url`
    std::string mimeType;        // the stream's type ("audio/mp4" | "audio/webm"); the bytes are written as they are
    int64_t contentLength = 0;   // 0 = probe
    std::wstring outPath;        // full destination path INCLUDING the extension that matches mimeType (.m4a / .webm)
};

enum class DownloadStatus { Ok, Cancelled, NetworkError, IoError };

const char* toString(DownloadStatus s);

// Copies the stream to req.outPath. `progress` is called on the calling thread with the fraction of the stream written
// (0..1; 1 once the file is in place); `cancel` is polled before every 256 KB chunk and aborts promptly. The
// destination directory must already exist.
DownloadStatus downloadTrack(const DownloadRequest& req, const std::function<void(float)>& progress,
                             const std::atomic<bool>& cancel);

} // namespace st::audio
