#pragma once
// Progressive media buffer with random access (internal to st_audio).
//
// One contiguous block of `length` bytes is filled by a private download thread using ~1 MB
// range requests (YouTube's googlevideo servers throttle long single connections; short ranged
// requests are served at full speed). Downloaded byte ranges are tracked, so the buffer can be
// read at ANY offset: a read far beyond the download frontier (e.g. the user seeks to 80% right
// after the start) makes the downloader abandon its current request and restart at that offset;
// the skipped gap is filled afterwards.
//
// Networking is raw WinHTTP in asynchronous mode, wrapped so the download thread can wait on
// "operation completed" OR "attention" (cancel / restart request). Every WinHTTP handle is only
// ever touched by the download thread itself, which makes cancellation immediate and race-free.
// Linux: libcurl's multi interface on the download thread, waiting on the sockets and the same attention / cancel
// events (eventfds) at once (ProgressiveBuffer_linux.cpp).
//
// Threading:
//   - download thread: writes into the not-yet-published part of the buffer, then publishes the
//     new range under `mutex_` and notifies readers.
//   - readers (Media Foundation work-queue threads via MfByteStream): read() blocks until the
//     requested range is available, the buffer is cancelled/failed, or interruptWaiters() is called.
//   - any thread: cancel(), fraction(), failed(), hasWaiters().
//   - owner: release() joins the download thread and frees the memory (call after cancel()).
//
// Backing store: a download is written into a memory-mapped temporary file (FILE_ATTRIBUTE_TEMPORARY: kept in memory
// while there is room, deleted on close) and a local file is mapped read-only as it is. Their pages belong to the file
// cache, not to the process: the current song, the preloaded next one and the one fading out cost no private memory,
// a three-hour episode or a large FLAC neither, and Windows can drop them under memory pressure (they are reread from
// the file). Only a tiny stream, or a temporary file that cannot be created, uses a heap block. A read from a mapping
// that fails (a network share went away, a full disk) fails the buffer instead of crashing. Linux: an unlinked
// temporary file (O_TMPFILE) and the local file, mmap()ed; SIGBUS is caught the same way (audio/Platform guardedCopy).
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace st::audio {

class ProgressiveBuffer {
public:
    enum class ReadStatus { Ok, Interrupted, Cancelled, Failed };
    static constexpr int64_t kMapThreshold = 1ll << 20;   // streams above this go to a memory-mapped temporary file

    bool mapped() const { return mapped_; }   // valid once the length is known

    // `memCounter` (optional) tracks the bytes held by all buffers of one engine.
    ProgressiveBuffer(std::string url, std::wstring localPath, int64_t contentLength,
                      std::atomic<int64_t>* memCounter);
    ~ProgressiveBuffer();  // cancel() + release()
    ProgressiveBuffer(const ProgressiveBuffer&) = delete;
    ProgressiveBuffer& operator=(const ProgressiveBuffer&) = delete;

    // Read-ahead window (video mode's picture stream; 0 = off, the default: the whole stream as fast as it comes).
    // With a window, the download stays at most `bytes` ahead of the last read (or of a read that waits), so a paused
    // or slow reader holds the network back; a read elsewhere (a seek) moves the window there. Set before start().
    void setReadAhead(int64_t bytes) { readAhead_.store(bytes, std::memory_order_release); }
    // Called once, on the download thread, when every byte of a download (not a local file) has arrived: the complete
    // stream, valid only during the call (the song cache copies it to disk, player/AudioCache). Never for a download
    // that was cancelled or failed first. Set before start().
    void setOnComplete(std::function<void(const uint8_t* data, int64_t length)> fn) { onComplete_ = std::move(fn); }
    // The User-Agent of its requests instead of the default (browser-like) one: podcast episodes send the podcast
    // client's, as their downloads do (some podcast CDNs refuse browser-like agents). Set before start().
    void setUserAgent(std::wstring userAgent) { userAgent_ = std::move(userAgent); }

    void start();    // spawns the download thread
    void cancel();   // permanent, non-blocking, any thread: aborts the network and fails all reads
    void release();  // joins the download thread and frees the memory (blocks only briefly after cancel)
    bool finished() const { return finished_.load(std::memory_order_acquire); }

    // Blocks until the total length is known. Returns -1 on failure / cancellation.
    int64_t waitForLength();
    int64_t length() const { return length_.load(std::memory_order_acquire); }

    // Blocks until [offset, offset + size) is downloaded (size is clamped to the length).
    ReadStatus read(int64_t offset, void* dst, size_t size);

    // Wakes all currently blocked readers with ReadStatus::Interrupted (later reads work normally).
    void interruptWaiters();
    bool hasWaiters() const { return waiters_.load(std::memory_order_acquire) > 0; }

    float fraction() const;  // downloaded bytes / length (0..1)
    bool failed() const { return failed_.load(std::memory_order_acquire); }
    // Permanent HTTP failure (403/404/410): the URL most likely expired.
    bool expired() const { return expired_.load(std::memory_order_acquire); }
    std::string errorMessage() const;

private:
    enum class Fetch { Ok, Restart, Cancelled, Retry, Fatal };
    struct HttpState;  // WinHTTP session/connection or libcurl share + parsed URL (download thread only)

    void run();
    void runLocal();
    void runHttp();
    // Per platform (ProgressiveBuffer_win.cpp / _linux.cpp): a connection for the proxy setting now (null: fail()ed),
    // whether the proxy setting changed since, and a copy out of a mapping that survives an unreadable page.
    std::shared_ptr<HttpState> connect();
    static bool stale(const HttpState& http);
    static bool copyMapped(void* dst, const uint8_t* src, size_t n);
    // Downloads [start, end) (end = -1: unknown length, probe). `got` = bytes stored.
    // side = the parallel tail request: ignores restart requests and does not touch reqPos_.
    Fetch fetch(HttpState& http, int64_t start, int64_t end, bool side, int64_t& got, std::string& error);
    int waitOp(void* doneEvent, bool side);  // 0 = completed, 1 = cancelled, 2 = restart requested
    bool allocate(int64_t length);
    bool mapTemporary(int64_t length);     // a writable mapping of a new temporary file (false: use the heap)
    bool mapLocal(void* file, int64_t length);   // maps the whole local file read-only; takes ownership on success
    void unmap();
    void fail(std::string message, bool expired);
    bool backoff(int attempt);  // false if cancelled while waiting

    // Range bookkeeping (mutex_ held).
    void addRangeLocked(int64_t begin, int64_t end);
    bool availableLocked(int64_t begin, int64_t end) const;
    // Scheduler view (the reserved tail counts as present):
    int64_t firstMissingLocked(int64_t from) const;     // -1 if nothing missing at/after `from`
    int64_t nextRangeStartLocked(int64_t pos) const;    // first downloaded/reserved start > pos (or length)

    const std::string url_;
    const std::wstring localPath_;
    std::atomic<int64_t>* memCounter_;     // downloaded stream bytes held (heap block or temporary file)
    bool counted_ = false;                 // allocated_ is in *memCounter_ (not a local file's mapping)

    mutable std::mutex mutex_;
    std::condition_variable cv_;           // readers: data / length / failure / interrupt
    uint8_t* data_ = nullptr;              // heap block or mapped view; guarded by mutex_ for reads, written outside
                                           // it by the thread
    std::unique_ptr<uint8_t[]> heap_;      // owns data_ unless mapped
    void* file_ = nullptr;                 // HANDLE behind a mapping (the local file, or the temporary file); Windows
    void* mapping_ = nullptr;              // HANDLE of the file mapping; Windows
    bool mapped_ = false;
    int64_t allocated_ = 0;
    std::vector<std::pair<int64_t, int64_t>> ranges_;  // sorted, merged [begin, end)
    int64_t priority_ = 0;                 // where readers want data next
    int64_t reqPos_ = -1;                  // write position of the active request (-1 = none)
    bool restart_ = false;                 // a reader wants the active request abandoned
    int64_t reservedBegin_ = -1;           // [begin, end) being fetched by the parallel tail request;
    int64_t reservedEnd_ = -1;             //   the scheduler treats it as present, readers don't
    uint64_t interruptGen_ = 0;
    int64_t readPos_ = 0;                  // end of the last read, or where a waiting read starts (read-ahead window)
    bool windowWait_ = false;              // the download thread waits for the reader to move the window
    std::atomic<int64_t> readAhead_{0};
    std::function<void(const uint8_t*, int64_t)> onComplete_;
    std::wstring userAgent_;               // "" = kUserAgent
    std::string error_;

    std::atomic<int64_t> length_{-1};
    std::atomic<int64_t> downloaded_{0};
    std::atomic<int> waiters_{0};
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> expired_{false};
    std::atomic<bool> finished_{false};

    void* attention_ = nullptr;    // event (audio/Platform), auto-reset: cancel / restart / side-done for the main loop
    void* cancelEvent_ = nullptr;  // event, manual-reset: set by cancel() (wakes the side request)
    std::thread thread_;
};

} // namespace st::audio
