// ProgressiveBuffer on Windows: WinHTTP range requests (asynchronous) and file mappings (see ProgressiveBuffer.h).
#include "audio/ProgressiveBuffer.h"

#include "audio/Platform.h"
#include "core/Log.h"
#include "core/Proxy.h"
#include "core/Utf.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <memory>
#include <new>

namespace st::audio {

namespace {

constexpr int64_t kChunk = 1 << 20;                // bytes per range request (as in ProgressiveBuffer.cpp)
constexpr DWORD kPiece = 64 * 1024;                // bytes per WinHttpReadData (publish granularity)

constexpr wchar_t kUserAgent[] =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0 "
    L"Safari/537.36 ShadeTube/0.1";

// Per-request completion state shared with the WinHTTP status callback. `done` is signalled for
// every completed asynchronous operation (send, receive, read) or error; `closed` when WinHTTP
// delivers HANDLE_CLOSING, the last callback a request handle ever produces.
struct RequestContext {
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD bytes = 0;
    DWORD error = 0;
    RequestContext() = default;
    RequestContext(const RequestContext&) = delete;
    RequestContext& operator=(const RequestContext&) = delete;
    ~RequestContext() {
        CloseHandle(done);
        CloseHandle(closed);
    }
};

void CALLBACK onWinHttpStatus(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD length) {
    auto* ctx = reinterpret_cast<RequestContext*>(context);
    if (!ctx) return;  // session / connection handles carry no context
    switch (status) {
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
        ctx->error = 0;
        SetEvent(ctx->done);
        break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
        ctx->bytes = length;
        ctx->error = 0;
        SetEvent(ctx->done);
        break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR: {
        const auto* r = static_cast<const WINHTTP_ASYNC_RESULT*>(info);
        ctx->error = (r && r->dwError) ? r->dwError : ERROR_WINHTTP_INTERNAL_ERROR;
        SetEvent(ctx->done);
        break;
    }
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
        SetEvent(ctx->closed);
        break;
    default:
        break;
    }
}

struct InternetHandle {
    HINTERNET h = nullptr;
    InternetHandle() = default;
    explicit InternetHandle(HINTERNET v) : h(v) {}
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    ~InternetHandle() {
        if (h) WinHttpCloseHandle(h);
    }
};

std::string winHttpError(const char* what, DWORD code) {
    return std::format("{} failed (WinHTTP error {})", what, code);
}

// googlevideo: `&range=a-b` query parameter (what YouTube's own players use).
std::wstring withRangeParam(const std::wstring& pathQuery, int64_t first, int64_t last) {
    const auto q = pathQuery.find(L'?');
    std::wstring out = q == std::wstring::npos ? pathQuery + L"?" : pathQuery.substr(0, q + 1);
    bool any = false;
    if (q != std::wstring::npos) {
        size_t pos = q + 1;
        while (pos <= pathQuery.size()) {
            size_t amp = pathQuery.find(L'&', pos);
            if (amp == std::wstring::npos) amp = pathQuery.size();
            const std::wstring param = pathQuery.substr(pos, amp - pos);
            if (!param.empty() && param.rfind(L"range=", 0) != 0) {
                if (any) out.push_back(L'&');
                out += param;
                any = true;
            }
            pos = amp + 1;
        }
    }
    if (any) out.push_back(L'&');
    out += L"range=" + std::to_wstring(first) + L"-" + std::to_wstring(last);
    return out;
}

// Copies out of a mapped view: a vanished network file or an unwritable temporary file surfaces as an in-page error,
// which must fail the read, not the process.
bool guardedCopy(void* dst, const void* src, size_t n) {
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

std::wstring temporaryPath() {
    static std::atomic<uint32_t> counter{0};
    wchar_t dir[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n > MAX_PATH) return {};
    return std::format(L"{}ShadeTube-stream-{}-{}.tmp", dir, GetCurrentProcessId(), counter.fetch_add(1));
}

std::wstring queryHeader(HINTERNET req, DWORD info) {
    DWORD size = 0;
    WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, WINHTTP_NO_OUTPUT_BUFFER, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req, info, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size, WINHTTP_NO_HEADER_INDEX))
        return {};
    value.resize(size / sizeof(wchar_t));
    return value;
}

} // namespace

struct ProgressiveBuffer::HttpState {
    InternetHandle session;
    InternetHandle connection;
    std::wstring pathQuery;
    bool secure = false;
    bool googlevideo = false;
    uint64_t proxyGeneration = 0;   // the app-wide proxy setting the session was opened with (core/Proxy)
    bool stale() const { return proxyGeneration != proxy::generation(); }
};

bool ProgressiveBuffer::stale(const HttpState& http) { return http.stale(); }

bool ProgressiveBuffer::copyMapped(void* dst, const uint8_t* src, size_t n) { return guardedCopy(dst, src, n); }

std::shared_ptr<ProgressiveBuffer::HttpState> ProgressiveBuffer::connect() {
    const std::wstring wideUrl = toWide(url_);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    parts.dwSchemeLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wideUrl.c_str(), 0, 0, &parts)) {
        fail("invalid URL", true);
        return nullptr;
    }
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    const INTERNET_PORT port = parts.nPort;

    // A session for the app-wide proxy setting now (core/Proxy). When the setting changes the main loop opens a new
    // one; the tail request keeps its own reference to the old state until it gives up (fetch() sees stale()).
    auto http = std::make_shared<HttpState>();
    http->pathQuery.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.lpszExtraInfo) http->pathQuery.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    if (http->pathQuery.empty()) http->pathQuery = L"/";
    http->secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    http->googlevideo = host.find(L"googlevideo.com") != std::wstring::npos;
    http->proxyGeneration = proxy::generation();
    const wchar_t* agent = userAgent_.empty() ? kUserAgent : userAgent_.c_str();   // podcasts: their client's
    http->session.h = static_cast<HINTERNET>(proxy::openSession(agent, WINHTTP_FLAG_ASYNC));
    if (!http->session.h) {
        fail(winHttpError("WinHttpOpen", GetLastError()), false);
        return nullptr;
    }
    DWORD http2 = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(http->session.h, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &http2, sizeof http2);
    WinHttpSetTimeouts(http->session.h, 10000, 10000, 10000, 15000);
    if (WinHttpSetStatusCallback(http->session.h, onWinHttpStatus,
                                 WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
        fail(winHttpError("WinHttpSetStatusCallback", GetLastError()), false);
        return nullptr;
    }
    http->connection.h = WinHttpConnect(http->session.h, host.c_str(), port, 0);
    if (!http->connection.h) {
        fail(winHttpError("WinHttpConnect", GetLastError()), false);
        return nullptr;
    }
    return http;
}

// ---------------------------------------------------------------------------------------------

void ProgressiveBuffer::unmap() {
    if (mapped_ && data_) UnmapViewOfFile(data_);
    if (mapping_) CloseHandle(static_cast<HANDLE>(mapping_));
    if (file_) CloseHandle(static_cast<HANDLE>(file_));
    mapping_ = file_ = nullptr;
    mapped_ = false;
}

bool ProgressiveBuffer::mapTemporary(int64_t length) {
    const std::wstring path = temporaryPath();
    if (path.empty()) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    size.QuadPart = length;
    HANDLE mapping = nullptr;
    void* view = nullptr;
    if (SetFilePointerEx(file, size, nullptr, FILE_BEGIN) && SetEndOfFile(file)) {
        mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, size.HighPart, size.LowPart, nullptr);
        if (mapping) view = MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(length));
    }
    if (!view) {
        ST_LOG_WARN("audio", "temporary file mapping failed (error {}): buffering in memory", GetLastError());
        if (mapping) CloseHandle(mapping);
        CloseHandle(file);   // deleted on close
        return false;
    }
    std::lock_guard lock(mutex_);
    file_ = file;
    mapping_ = mapping;
    data_ = static_cast<uint8_t*>(view);
    mapped_ = true;
    allocated_ = length;
    length_.store(length, std::memory_order_release);
    if (memCounter_) memCounter_->fetch_add(length);
    counted_ = true;
    ST_LOG_DEBUG("audio", "stream ({} KB) buffered in a temporary file", length >> 10);
    cv_.notify_all();
    return true;
}

bool ProgressiveBuffer::mapLocal(void* file, int64_t length) {
    if (length <= 0) return false;
    HANDLE mapping = CreateFileMappingW(static_cast<HANDLE>(file), nullptr, PAGE_READONLY, 0, 0, nullptr);
    void* view = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0) : nullptr;
    if (!view) {
        if (mapping) CloseHandle(mapping);
        return false;
    }
    std::lock_guard lock(mutex_);
    file_ = file;
    mapping_ = mapping;
    data_ = static_cast<uint8_t*>(const_cast<void*>(view));
    mapped_ = true;
    allocated_ = length;
    length_.store(length, std::memory_order_release);
    addRangeLocked(0, length);
    downloaded_.store(length);
    cv_.notify_all();
    return true;
}

void ProgressiveBuffer::runLocal() {
    // Shared for deletion too: a synced or downloaded file may be removed while it plays (the mapping stays valid).
    HANDLE file = CreateFileW(localPath_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        fail("cannot open " + toUtf8(localPath_), false);
        return;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    // The file cache holds the pages: no copy, no private memory (and instant availability).
    if (mapLocal(file, size.QuadPart)) return;
    if (allocate(size.QuadPart)) {
        int64_t pos = 0;
        while (pos < size.QuadPart && !cancelled_.load()) {
            const DWORD want = static_cast<DWORD>(std::min<int64_t>(kChunk, size.QuadPart - pos));
            DWORD got = 0;
            if (!ReadFile(file, data_ + pos, want, &got, nullptr) || got == 0) {
                fail("read error: " + toUtf8(localPath_), false);
                break;
            }
            {
                std::lock_guard lock(mutex_);
                addRangeLocked(pos, pos + got);
            }
            pos += got;
            downloaded_.store(pos);
            cv_.notify_all();
        }
    }
    CloseHandle(file);
}

int ProgressiveBuffer::waitOp(void* doneEvent, bool side) {
    // The side request must not consume the main loop's auto-reset attention event.
    HANDLE handles[2] = {static_cast<HANDLE>(doneEvent), static_cast<HANDLE>(side ? cancelEvent_ : attention_)};
    for (;;) {
        const DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0) return 0;
        if (cancelled_.load()) return 1;
        if (side) continue;
        std::lock_guard lock(mutex_);
        if (restart_) return 2;
    }
}

ProgressiveBuffer::Fetch ProgressiveBuffer::fetch(HttpState& http, int64_t start, int64_t end, bool side,
                                                  int64_t& got, std::string& error) {
    got = 0;
    if (http.stale()) return Fetch::Restart;   // the caller reconnects for the new proxy setting
    const bool probe = end < 0;
    const bool useParam = http.googlevideo && !probe;
    const std::wstring path = useParam ? withRangeParam(http.pathQuery, start, end - 1) : http.pathQuery;
    std::wstring headers;
    if (!useParam) {
        const int64_t last = probe ? start + kChunk - 1 : end - 1;
        headers = L"Range: bytes=" + std::to_wstring(start) + L"-" + std::to_wstring(last) + L"\r\n";
    }

    RequestContext ctx;
    HINTERNET req = WinHttpOpenRequest(http.connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, http.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) {
        error = winHttpError("WinHttpOpenRequest", GetLastError());
        return Fetch::Retry;
    }
    auto ctxValue = reinterpret_cast<DWORD_PTR>(&ctx);
    WinHttpSetOption(req, WINHTTP_OPTION_CONTEXT_VALUE, &ctxValue, sizeof ctxValue);
    // Closing is the only way to abort an asynchronous request. HANDLE_CLOSING is the last callback,
    // after which WinHTTP no longer writes into our buffer nor touches `ctx`.
    auto close = [&] {
        WinHttpCloseHandle(req);
        WaitForSingleObject(ctx.closed, 10000);
    };
    auto finishWait = [&](const char* what) -> Fetch {
        switch (waitOp(ctx.done, side)) {
        case 1: close(); return Fetch::Cancelled;
        case 2: close(); return Fetch::Restart;
        default: break;
        }
        if (ctx.error) {
            error = winHttpError(what, ctx.error);
            close();
            return Fetch::Retry;
        }
        return Fetch::Ok;
    };

    if (!WinHttpSendRequest(req, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                            headers.empty() ? 0 : static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, ctxValue)) {
        error = winHttpError("WinHttpSendRequest", GetLastError());
        close();
        return Fetch::Retry;
    }
    if (auto r = finishWait("send"); r != Fetch::Ok) return r;
    if (!WinHttpReceiveResponse(req, nullptr)) {
        error = winHttpError("WinHttpReceiveResponse", GetLastError());
        close();
        return Fetch::Retry;
    }
    if (auto r = finishWait("receive"); r != Fetch::Ok) return r;

    DWORD status = 0, statusSize = sizeof status;
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    if (status == 403 || status == 404 || status == 410) {
        error = std::format("HTTP {} (stream URL expired?)", status);
        expired_.store(true);
        close();
        return Fetch::Fatal;
    }
    if (status != 200 && status != 206) {
        error = std::format("HTTP {}", status);
        close();
        return status == 416 ? Fetch::Fatal : Fetch::Retry;
    }
    const bool wholeBody = status == 200 && !useParam;  // server ignored the Range header
    if (wholeBody && start > 0) {
        error = "server does not support range requests";
        close();
        return Fetch::Fatal;
    }
    if (allocated_ <= 0) {  // probe: learn the total length (only this thread writes allocated_)
        int64_t total = -1;
        const std::wstring range = queryHeader(req, WINHTTP_QUERY_CONTENT_RANGE);  // "bytes 0-1023/12345"
        if (const auto slash = range.rfind(L'/'); status == 206 && slash != std::wstring::npos)
            total = _wtoi64(range.c_str() + slash + 1);
        if (total <= 0) total = _wtoi64(queryHeader(req, WINHTTP_QUERY_CONTENT_LENGTH).c_str());
        if (total <= 0) {
            error = "unknown content length";
            close();
            return Fetch::Fatal;
        }
        if (!allocate(total)) {
            close();
            return Fetch::Cancelled;  // fail() already recorded the reason
        }
    }
    const int64_t limit = wholeBody ? allocated_ : std::min(probe ? start + kChunk : end, allocated_);

    Fetch result = Fetch::Ok;
    int64_t pos = start;
    for (;;) {
        int64_t stop;
        if (http.stale()) {   // never another byte the old way (directly, say, after a proxy was set)
            result = Fetch::Restart;
            break;
        }
        {
            std::lock_guard lock(mutex_);
            if (!side && restart_) {
                result = Fetch::Restart;
                break;
            }
            // Never overwrite published bytes (readers may be copying them right now).
            stop = std::min(limit, nextRangeStartLocked(pos));
        }
        if (pos >= stop) break;
        const DWORD want = static_cast<DWORD>(std::min<int64_t>(kPiece, stop - pos));
        ctx.bytes = 0;
        if (!WinHttpReadData(req, data_ + pos, want, nullptr)) {
            error = winHttpError("WinHttpReadData", GetLastError());
            result = Fetch::Retry;
            break;
        }
        if (auto r = finishWait("read"); r != Fetch::Ok) return r;  // closed by finishWait
        if (ctx.bytes == 0) {
            if (pos < stop) {
                error = "connection closed early";
                result = Fetch::Retry;
            }
            break;
        }
        {
            std::lock_guard lock(mutex_);
            addRangeLocked(pos, pos + ctx.bytes);
            if (!side) reqPos_ = pos + ctx.bytes;
        }
        pos += ctx.bytes;
        got += ctx.bytes;
        downloaded_.fetch_add(ctx.bytes);
        cv_.notify_all();
        if (cancelled_.load()) {
            result = Fetch::Cancelled;
            break;
        }
    }
    close();
    return result;
}

} // namespace st::audio
