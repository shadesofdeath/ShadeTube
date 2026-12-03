// ProgressiveBuffer, the parts every platform shares: the range bookkeeping, readers, the download scheduler (the
// main range loop and the parallel tail request). The platform files hold the network requests and the backing store:
// ProgressiveBuffer_win.cpp (WinHTTP, file mappings) and ProgressiveBuffer_linux.cpp (libcurl, mmap).
#include "audio/ProgressiveBuffer.h"

#include "audio/Platform.h"
#include "core/Log.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <new>

namespace st::audio {

namespace {

constexpr int64_t kChunk = 1 << 20;                // bytes per range request
// Demuxers read the header, then the file's tail (MP4: mfra / trailing index; WebM: cues), then
// the media. The last kTail bytes are therefore fetched by a parallel request at start-up, so the
// head request never has to be aborted and restarted while the decoder opens.
constexpr int64_t kTail = 64 * 1024;
constexpr int64_t kPiece = 64 * 1024;              // bytes per network read (publish granularity)
constexpr int64_t kRestartDistance = 128 * 1024;   // a read further ahead than this restarts the download
constexpr int kMaxRetries = 3;
constexpr uint32_t kBackoffMs[kMaxRetries] = {400, 1200, 3000};

// `clen=` query parameter of googlevideo URLs = total content length.
int64_t contentLengthFromUrl(const std::string& url) {
    for (const char* key : {"?clen=", "&clen="}) {
        const auto p = url.find(key);
        if (p == std::string::npos) continue;
        int64_t v = 0;
        for (size_t i = p + 6; i < url.size() && url[i] >= '0' && url[i] <= '9'; ++i) v = v * 10 + (url[i] - '0');
        if (v > 0) return v;
    }
    return -1;
}

} // namespace

ProgressiveBuffer::ProgressiveBuffer(std::string url, std::wstring localPath, int64_t contentLength,
                                     std::atomic<int64_t>* memCounter)
    : url_(std::move(url)), localPath_(std::move(localPath)), memCounter_(memCounter) {
    attention_ = plat::createEvent(false);
    cancelEvent_ = plat::createEvent(true);
    if (contentLength > 0) length_.store(contentLength);  // allocated by the thread
}

ProgressiveBuffer::~ProgressiveBuffer() {
    cancel();
    release();
    plat::closeEvent(attention_);
    plat::closeEvent(cancelEvent_);
}

void ProgressiveBuffer::start() {
    thread_ = std::thread([this] { run(); });
}

void ProgressiveBuffer::cancel() {
    cancelled_.store(true, std::memory_order_release);
    if (attention_) plat::setEvent(attention_);
    if (cancelEvent_) plat::setEvent(cancelEvent_);
    std::lock_guard lock(mutex_);
    cv_.notify_all();
}

void ProgressiveBuffer::release() {
    if (thread_.joinable()) thread_.join();
    std::lock_guard lock(mutex_);
    if (memCounter_ && counted_) memCounter_->fetch_sub(allocated_);
    counted_ = false;
    heap_.reset();
    unmap();
    data_ = nullptr;
    allocated_ = 0;
}

int64_t ProgressiveBuffer::waitForLength() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [&] { return allocated_ > 0 || failed_.load() || cancelled_.load(); });
    return allocated_ > 0 && !cancelled_.load() ? allocated_ : -1;
}

ProgressiveBuffer::ReadStatus ProgressiveBuffer::read(int64_t offset, void* dst, size_t size) {
    if (size == 0) return ReadStatus::Ok;
    std::unique_lock lock(mutex_);
    const uint64_t gen = interruptGen_;
    for (;;) {
        if (cancelled_.load()) return ReadStatus::Cancelled;
        const int64_t end = offset + static_cast<int64_t>(size);
        if (data_ && end <= allocated_ && availableLocked(offset, end)) {
            if (readAhead_.load(std::memory_order_relaxed) > 0) {   // the window follows the reader
                readPos_ = end;
                if (windowWait_) plat::setEvent(attention_);
            }
            if (!mapped_) {
                std::memcpy(dst, data_ + offset, size);
                return ReadStatus::Ok;
            }
            if (copyMapped(dst, data_ + offset, size)) return ReadStatus::Ok;
            error_ = "read error (file no longer readable)";
            failed_.store(true, std::memory_order_release);
            cv_.notify_all();
            return ReadStatus::Failed;
        }
        if (failed_.load()) return ReadStatus::Failed;
        if (interruptGen_ != gen) return ReadStatus::Interrupted;
        if (allocated_ > 0) {
            if (end > allocated_) return ReadStatus::Failed;  // caller must clamp to length()
            // First missing byte the main request could serve (the reserved tail is in flight).
            const int64_t missing = firstMissingLocked(offset);
            if (missing >= 0 && missing < end) {
                priority_ = missing;
                if (readAhead_.load(std::memory_order_relaxed) > 0) readPos_ = missing;   // wanted now: inside the window
                // Restart the download here unless the active request will reach it shortly.
                if (reqPos_ < 0 || missing < reqPos_ || missing - reqPos_ > kRestartDistance) {
                    if (reqPos_ >= 0) restart_ = true;
                    plat::setEvent(attention_);
                }
            }
        }
        waiters_.fetch_add(1);
        cv_.wait(lock);
        waiters_.fetch_sub(1);
    }
}

void ProgressiveBuffer::interruptWaiters() {
    std::lock_guard lock(mutex_);
    ++interruptGen_;
    cv_.notify_all();
}

float ProgressiveBuffer::fraction() const {
    const int64_t len = length_.load(std::memory_order_acquire);
    if (len <= 0) return 0.f;
    return std::clamp(static_cast<float>(static_cast<double>(downloaded_.load()) / static_cast<double>(len)), 0.f, 1.f);
}

std::string ProgressiveBuffer::errorMessage() const {
    std::lock_guard lock(mutex_);
    return error_;
}

// ---- range bookkeeping ------------------------------------------------------------------------

void ProgressiveBuffer::addRangeLocked(int64_t begin, int64_t end) {
    if (end <= begin) return;
    auto it = std::lower_bound(ranges_.begin(), ranges_.end(), std::pair{begin, begin});
    if (it != ranges_.begin() && std::prev(it)->second >= begin) --it;
    // Merge every range overlapping/adjacent to [begin, end).
    auto last = it;
    while (last != ranges_.end() && last->first <= end) {
        begin = std::min(begin, last->first);
        end = std::max(end, last->second);
        ++last;
    }
    it = ranges_.erase(it, last);
    ranges_.insert(it, {begin, end});
}

bool ProgressiveBuffer::availableLocked(int64_t begin, int64_t end) const {
    auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::pair{begin, INT64_MAX});
    if (it == ranges_.begin()) return false;
    --it;
    return it->first <= begin && it->second >= end;
}

int64_t ProgressiveBuffer::firstMissingLocked(int64_t from) const {
    const int64_t len = allocated_;
    for (;;) {
        if (from >= len) return -1;
        for (const auto& [b, e] : ranges_) {
            if (e <= from) continue;
            if (b > from) break;
            from = e;
        }
        if (from >= len) return -1;
        if (reservedBegin_ >= 0 && from >= reservedBegin_ && from < reservedEnd_) {
            from = reservedEnd_;  // in flight on the side request
            continue;
        }
        return from;
    }
}

int64_t ProgressiveBuffer::nextRangeStartLocked(int64_t pos) const {
    int64_t next = allocated_;
    for (const auto& [b, e] : ranges_) {
        if (b > pos) {
            next = b;
            break;
        }
    }
    if (reservedBegin_ > pos) next = std::min(next, reservedBegin_);
    return next;
}

// ---- download thread --------------------------------------------------------------------------

void ProgressiveBuffer::run() {
    plat::setThreadName("st-audio-download");
    try {
        if (!localPath_.empty()) runLocal();
        else runHttp();
    } catch (const std::exception& e) {
        fail(std::string("download: ") + e.what(), false);
    } catch (...) {
        fail("download: unknown error", false);
    }
    finished_.store(true, std::memory_order_release);
    std::lock_guard lock(mutex_);
    cv_.notify_all();
}

bool ProgressiveBuffer::allocate(int64_t length) {
    if (length <= 0 || length > (int64_t(1) << 32)) {
        fail(std::format("invalid content length {}", length), false);
        return false;
    }
    if (length > kMapThreshold && mapTemporary(length)) return true;
    if (length > (int64_t(1) << 31)) {   // only a mapping holds more than 2 GB
        fail(std::format("content too large for memory ({} bytes)", length), false);
        return false;
    }
    std::unique_ptr<uint8_t[]> block(new (std::nothrow) uint8_t[static_cast<size_t>(length)]);
    if (!block) {
        fail("out of memory", false);
        return false;
    }
    std::lock_guard lock(mutex_);
    heap_ = std::move(block);
    data_ = heap_.get();
    allocated_ = length;
    length_.store(length, std::memory_order_release);
    if (memCounter_) memCounter_->fetch_add(length);
    counted_ = true;
    cv_.notify_all();
    return true;
}

void ProgressiveBuffer::fail(std::string message, bool expired) {
    ST_LOG_WARN("audio", "buffer failed: {}", message);
    std::lock_guard lock(mutex_);
    error_ = std::move(message);
    expired_.store(expired);
    failed_.store(true, std::memory_order_release);
    cv_.notify_all();
}

bool ProgressiveBuffer::backoff(int attempt) {
    const uint64_t deadline = plat::tickMs() + kBackoffMs[std::clamp(attempt - 1, 0, kMaxRetries - 1)];
    while (!cancelled_.load()) {
        const uint64_t now = plat::tickMs();
        if (now >= deadline) return true;
        plat::wait(attention_, static_cast<uint32_t>(deadline - now));
    }
    return false;
}

void ProgressiveBuffer::runHttp() {
    std::shared_ptr<HttpState> http = connect();
    if (!http) return;

    // Length known up front (manifest) or from googlevideo's clen= parameter; else the first
    // request probes it (Content-Range / Content-Length).
    int64_t known = length_.load();
    if (known <= 0) known = contentLengthFromUrl(url_);
    if (known > 0 && !allocate(known)) return;

    // Parallel tail request (see kTail). Joined before this function returns.
    std::thread side;
    struct JoinSide {
        std::thread& t;
        ~JoinSide() {
            if (t.joinable()) t.join();
        }
    } joinSide{side};
    {
        std::lock_guard lock(mutex_);
        if (allocated_ > 4 * kTail) {
            reservedBegin_ = allocated_ - kTail;
            reservedEnd_ = allocated_;
        }
    }
    if (reservedBegin_ >= 0) {
        side = std::thread([this, state = http, begin = reservedBegin_, end = reservedEnd_] {
            int64_t got = 0;
            std::string error;
            for (int attempt = 0; attempt < 2 && !cancelled_.load(); ++attempt)
                if (fetch(*state, begin, end, true, got, error) != Fetch::Retry) break;
            std::lock_guard lock(mutex_);
            reservedBegin_ = reservedEnd_ = -1;  // anything still missing is fetched by the main loop
            plat::setEvent(attention_);
        });
    }

    int attempt = 0;
    bool complete = false;
    while (!cancelled_.load()) {
        if (stale(*http)) {   // the proxy setting changed: the rest comes the new way
            ST_LOG_INFO("audio", "proxy setting changed: download continues on a new connection");
            http = connect();
            if (!http) return;
        }
        int64_t start = 0, end = -1;
        bool waitForSide = false, waitForReader = false;
        {
            std::lock_guard lock(mutex_);
            if (allocated_ > 0) {
                start = firstMissingLocked(priority_);
                if (start < 0) start = firstMissingLocked(0);
                if (start < 0) {
                    if (reservedBegin_ < 0) {   // complete
                        complete = true;
                        break;
                    }
                    waitForSide = true;             // only the in-flight tail is left
                } else {
                    end = std::min(start + kChunk, nextRangeStartLocked(start));
                    // Read-ahead window: nothing past it until the reader moves on (a read that waits is inside it).
                    if (const int64_t ahead = readAhead_.load(std::memory_order_relaxed); ahead > 0) {
                        const int64_t windowEnd = readPos_ + ahead;
                        if (start >= windowEnd) waitForReader = true;
                        else end = std::min(end, std::max(windowEnd, start + kPiece * 4));
                    }
                }
            }
            restart_ = false;
            windowWait_ = waitForReader;
            reqPos_ = waitForSide || waitForReader ? -1 : start;
        }
        if (waitForSide || waitForReader) {
            plat::wait(attention_, waitForReader ? 1000 : 200);
            continue;
        }
        int64_t got = 0;
        std::string error;
        const Fetch result = fetch(*http, start, end, false, got, error);
        {
            std::lock_guard lock(mutex_);
            reqPos_ = -1;
        }
        switch (result) {
        case Fetch::Ok:
        case Fetch::Restart:
            attempt = 0;
            break;
        case Fetch::Cancelled:
            return;
        case Fetch::Fatal:
            fail(error, expired_.load());
            return;
        case Fetch::Retry:
            if (got > 0) attempt = 0;
            if (++attempt > kMaxRetries) {
                fail(error, false);
                return;
            }
            ST_LOG_WARN("audio", "range {}-{} failed ({}), retry {}/{}", start, end, error, attempt, kMaxRetries);
            if (!backoff(attempt)) return;
            break;
        }
    }
    // Every byte is here (the tail request has finished too): hand the whole stream over once. Readers keep reading
    // the same published bytes meanwhile; nothing writes into them any more.
    if (complete && onComplete_ && !cancelled_.load()) {
        if (side.joinable()) side.join();
        const uint8_t* data = nullptr;
        int64_t length = 0;
        {
            std::lock_guard lock(mutex_);
            data = data_;
            length = allocated_;
        }
        // Whatever the hook does, the buffer stays good: playback must never fail because a copy of it did.
        try {
            if (data && length > 0) onComplete_(data, length);
        } catch (const std::exception& e) {
            ST_LOG_WARN("audio", "completed-stream hook failed: {}", e.what());
        } catch (...) {
            ST_LOG_WARN("audio", "completed-stream hook failed");
        }
    }
}

} // namespace st::audio
