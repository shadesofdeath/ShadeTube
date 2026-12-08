#include "audio/Downloader.h"

#include "audio/FileIo.h"
#include "audio/ProgressiveBuffer.h"
#include "core/Log.h"
#include "core/SafeFile.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

namespace st::audio {
namespace {

constexpr int64_t kChunk = 256 * 1024;   // bytes per read: the step of the progress reports and of the cancel checks

void removeFile(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// Copies every byte of `source` to `file`, in order. Progress stays below 1 (the caller reports 1 once the file is in
// place).
DownloadStatus copyStream(ProgressiveBuffer& source, int64_t length, std::ofstream& file,
                          const std::function<void(float)>& progress, const std::atomic<bool>& cancel) {
    std::vector<char> chunk(static_cast<size_t>(std::min(kChunk, length)));
    for (int64_t offset = 0; offset < length;) {
        if (cancel.load()) return DownloadStatus::Cancelled;
        const int64_t n = std::min(kChunk, length - offset);
        // Blocks until the range has arrived (a local file: at once).
        if (source.read(offset, chunk.data(), static_cast<size_t>(n)) != ProgressiveBuffer::ReadStatus::Ok)
            return source.failed() ? DownloadStatus::NetworkError : DownloadStatus::Cancelled;
        if (!file.write(chunk.data(), static_cast<std::streamsize>(n))) return DownloadStatus::IoError;
        offset += n;
        if (progress && offset < length) progress(static_cast<float>(offset) / static_cast<float>(length));
    }
    return DownloadStatus::Ok;
}

} // namespace

const char* toString(DownloadStatus s) {
    switch (s) {
    case DownloadStatus::Ok: return "ok";
    case DownloadStatus::Cancelled: return "cancelled";
    case DownloadStatus::NetworkError: return "network";
    case DownloadStatus::IoError: return "io";
    }
    return "?";
}

DownloadStatus downloadTrack(const DownloadRequest& req, const std::function<void(float)>& progress,
                             const std::atomic<bool>& cancel) {
    if ((req.url.empty() && req.localPath.empty()) || req.outPath.empty()) return DownloadStatus::IoError;
    if (cancel.load()) return DownloadStatus::Cancelled;

    // A local file ignores the URL; ProgressiveBuffer maps it with the same machinery.
    ProgressiveBuffer source(req.localPath.empty() ? req.url : std::string{}, req.localPath, req.contentLength,
                             nullptr);
    source.start();
    const int64_t length = source.waitForLength();
    if (length <= 0 || source.failed()) {
        ST_LOG_WARN("download", "no stream: {}", source.errorMessage());
        return DownloadStatus::NetworkError;
    }

    const std::filesystem::path out = plat::fsPath(req.outPath);
    const std::filesystem::path temp = safefile::sibling(out, L".part");
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    if (!file) return DownloadStatus::IoError;
    DownloadStatus status = copyStream(source, length, file, progress, cancel);
    source.cancel();    // the download thread stopped (if still running) and the buffer freed before the move
    source.release();
    file.close();
    if (status == DownloadStatus::Ok && !file) status = DownloadStatus::IoError;   // close() flushes (a full disk)
    if (status == DownloadStatus::Ok && !safefile::replace(temp, out)) {
        ST_LOG_WARN("download", "cannot move the download into place (error {})", safefile::lastError());
        status = DownloadStatus::IoError;
    }
    if (status != DownloadStatus::Ok) {
        removeFile(temp);
        return status;
    }
    if (progress) progress(1.0f);
    return DownloadStatus::Ok;
}

} // namespace st::audio
