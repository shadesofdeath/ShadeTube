#include "gfx/ImageCache.h"

#include "gfx/ImageDecode.h"

#include "core/Dispatcher.h"
#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif defined(ST_NATIVE_MAC)
#include <Network/Network.h>
#include <dispatch/dispatch.h>
#else
#include <gio/gio.h>
#endif

namespace st::gfx {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kStaleFrames = 120;   // ~2 s at 60 fps (frames only advance while rendering)
// Downloads are bounded: a station logo from the radio directory is any URL someone submitted (an endless audio stream,
// a huge file). Real artwork (Spotify, Cover Art Archive front-1200, Wikimedia thumbnails) is far below both limits.
constexpr size_t kMaxDownloadBytes = 16 * 1024 * 1024;
constexpr auto kDownloadTimeout = std::chrono::seconds(45);
constexpr uint64_t kMaxPixels = 64ull * 1024 * 1024;   // decoded size limit (a small file can claim 30000 x 30000)

int bucketFor(int px) {
    for (int b : ImageCache::kBuckets)
        if (px <= b) return b;
    return 1280;
}

std::string hashName(const std::string& url) {
    uint64_t h = 1469598103934665603ULL;   // FNV-1a 64
    for (unsigned char c : url) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

using Decoded = detail::Decoded;

// "file:///C:/Music/a%20b.jpg" -> L"C:\\Music\\a b.jpg" (percent-decoded UTF-8); "" for any other URL. Linux:
// "file:///home/u/a%20b.jpg" -> L"/home/u/a b.jpg".
std::wstring localFilePath(const std::string& url) {
    if (url.rfind("file:///", 0) != 0) return {};
    std::string p;
#ifdef _WIN32
    for (size_t i = 8; i < url.size(); ++i) {
#else
    for (size_t i = 7; i < url.size(); ++i) {   // the path's own leading '/'
#endif
        if (url[i] == '%' && i + 2 < url.size() && isxdigit(static_cast<unsigned char>(url[i + 1])) &&
            isxdigit(static_cast<unsigned char>(url[i + 2]))) {
            p += static_cast<char>(std::stoi(url.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
#ifdef _WIN32
            p += url[i] == '/' ? '\\' : url[i];
#else
            p += url[i];
#endif
        }
    }
    return toWide(p);
}

// What an image server may answer with. Only types that are certainly not an image are refused before the body is read
// (servers label images loosely: octet-stream, text/plain for .ico...); WIC decides about the rest.
bool imageContentType(std::string_view type) {
    std::string t(type.substr(0, type.find(';')));
    for (char& c : t)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return !t.starts_with("audio/") && !t.starts_with("video/") && t != "text/html" && t != "application/ogg" &&
           t.find("mpegurl") == std::string::npos && t != "application/json";
}

// A load that failed, and whether trying again later may help (no connection, a timeout, HTTP 5xx) or not (HTTP 404).
struct LoadError : std::runtime_error {
    bool permanent;
    LoadError(const std::string& what, bool permanent) : std::runtime_error(what), permanent(permanent) {}
};

bool permanentStatus(int status) {
    return status >= 400 && status < 500 && status != 408 && status != 425 && status != 429;
}

// Milliseconds of a monotonic clock (GetTickCount64 on Windows).
uint64_t tickMs() {
#ifdef _WIN32
    return GetTickCount64();
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

uint64_t (*g_clock)() = nullptr;   // setClockForTests
uint64_t clockNow() { return g_clock ? g_clock() : tickMs(); }

std::string loadBytes(const std::string& url) {
    // Local artwork (covers of the user's own music files, app/LocalLibrary): read in place, never copied into the
    // disk cache.
    if (const std::wstring local = localFilePath(url); !local.empty()) {
        std::ifstream f(fs::path(local), std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (data.empty()) throw LoadError("local image unreadable", false);   // a drive that comes back, a file being written
        return data;
    }
    const auto file = paths::imageCacheDir() / hashName(url);
    {
        std::ifstream f(file, std::ios::binary);
        if (f) {
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (!data.empty()) {
                std::error_code ec;
                fs::last_write_time(file, fs::file_time_type::clock::now(), ec);   // LRU for pruning
                return data;
            }
        }
    }
    // Never into the user's own network: a logo URL like http://192.168.1.1/... (anyone can submit a radio station), a
    // name resolving there, or a public URL redirecting there. getLimited checks the URL and every redirect hop.
    http::HttpResponse resp;
    try {
        resp = http::getLimited(url, {kMaxDownloadBytes, kDownloadTimeout, imageContentType, http::publicUrl});
    } catch (const http::RefusedUrl& e) {
        throw LoadError(e.what(), true);   // a local address or a redirect into the network: refused for good
    } catch (const std::runtime_error& e) {
        // The limits refuse what the server sends (not a picture, too large): asking again gets the same answer.
        // Everything else (connect, send, receive, timeouts) may work later.
        const std::string_view what = e.what();
        throw LoadError(e.what(), what.starts_with("unexpected content type") || what == "response too large" ||
                                      what == "invalid URL" || what == "invalid redirect" ||
                                      what == "too many redirects");
    }
    if (!resp.isSuccessStatusCode() || resp.body.empty())
        throw LoadError("image HTTP " + std::to_string(resp.statusCode), permanentStatus(resp.statusCode));
    std::ofstream(file, std::ios::binary).write(resp.body.data(), static_cast<std::streamsize>(resp.body.size()));
    return std::move(resp.body);
}

Decoded decode(const std::string& bytes, int targetWidth) {
    Decoded d = detail::decodeImage(bytes, targetWidth, kMaxPixels);
    d.accent = extractAccent(d.pixels.data(), static_cast<int>(d.width), static_cast<int>(d.height), static_cast<int>(d.stride));
    return d;
}

} // namespace

// ---------------------------------------------------------------------------------------------------

struct ImageCache::Impl {
    enum class State { Pending, Ready, Failed };
    struct Entry {
        State state = State::Pending;
        BitmapPtr bitmap;
        uint64_t generation = 0;
        size_t bytes = 0;
        uint64_t scope = 0, paintedAt = 0;   // page scope / GetTickCount64() of the last request (expire())
        std::shared_ptr<std::atomic<uint64_t>> stamp = std::make_shared<std::atomic<uint64_t>>(0);
        std::list<std::string>::iterator lruIt;
        bool inLru = false;
        // Failed: request() loads it again from retryAt on (clockNow()); failures in a row set the backoff.
        uint64_t retryAt = 0;
        int failures = 0;
        bool permanent = false;
    };

    std::unordered_map<std::string, Entry> entries;
    std::list<std::string> lru;   // front = most recently used (Ready entries only)
    std::unordered_map<std::string, Color> accents;
    std::unordered_set<std::string> noAccent;   // decoded, and no vivid color in it
    std::unordered_map<std::string, std::vector<std::function<void(std::optional<Color>)>>> accentWaiters;
#ifdef _WIN32
    UINT_PTR retryTimer = 0;   // repaints when the earliest failure that may pass is due
    HANDLE connectivity = nullptr;   // NotifyNetworkConnectivityHintChange
#elif defined(ST_NATIVE_MAC)
    uint64_t retryTimer = 0;
    nw_path_monitor_t monitor = nullptr;
#else
    unsigned retryTimer = 0;   // GLib source id
    gulong connectivity = 0;   // GNetworkMonitor::network-changed
#endif
    uint64_t retryTimerAt = 0;
    std::atomic<int> connectivityLevel{-1};
    std::shared_ptr<std::atomic<uint64_t>> frame = std::make_shared<std::atomic<uint64_t>>(0);
    // Enough for the covers on screen plus a page or two of scroll-back at 150 % scaling (a 512 px bucket is 1 MB).
    // On an integrated GPU these bitmaps are system memory charged to the process.
    size_t budget = 64ull * 1024 * 1024;
    size_t used = 0;
    uint64_t scope = 1;   // beginScope()
    uint64_t tick = 0;    // GetTickCount64() at beginFrame()

    // Bitmaps die with the device (idle release / device loss); pending loads carry on and, while the device is
    // released, only deliver their accent color.
    Impl() {
        Device::get().addReleaseHook([this] {
            std::erase_if(entries, [](const auto& kv) { return kv.second.state == State::Ready; });
            lru.clear();
            used = 0;
        });
        watchConnectivity();
    }

#ifdef _WIN32
    ~Impl() {
        if (connectivity)
            if (auto cancel = reinterpret_cast<ULONG(WINAPI*)(HANDLE)>(
                    GetProcAddress(GetModuleHandleW(L"iphlpapi.dll"), "CancelMibChangeNotify2")))
                cancel(connectivity);
    }

    // The connection coming back (Windows 10 2004+: the connectivity hint; older systems rely on the retry times).
    // NL_NETWORK_CONNECTIVITY_HINT, declared here to keep winsock out of this file.
    struct ConnectivityHint {
        int level;   // NL_NETWORK_CONNECTIVITY_LEVEL_HINT: 3 internet access, 4 constrained internet access
        int cost;
        BOOLEAN approachingDataLimit, overDataLimit, roaming;
    };
    static void WINAPI connectivityChanged(void* context, ConnectivityHint hint) {
        auto* self = static_cast<Impl*>(context);
        const bool online = hint.level == 3 || hint.level == 4;
        const int before = self->connectivityLevel.exchange(hint.level);
        const bool wasOnline = before == 3 || before == 4;
        if (online && !wasOnline && before != -1) {   // not the first report (the state at registration)
            ST_LOG_INFO("images", "connection back: failed covers are tried again");
            Dispatcher::post([] { ImageCache::get().retryFailed(); });
        }
    }
    void watchConnectivity() {
        HMODULE lib = LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using Notify = ULONG(WINAPI*)(void (WINAPI*)(void*, ConnectivityHint), void*, BOOLEAN, HANDLE*);
        if (auto notify = lib ? reinterpret_cast<Notify>(GetProcAddress(lib, "NotifyNetworkConnectivityHintChange")) : nullptr)
            if (notify(&Impl::connectivityChanged, this, TRUE, &connectivity) != NO_ERROR) connectivity = nullptr;
    }
#elif defined(ST_NATIVE_MAC)
    ~Impl() {
        if (retryTimer) {
            Dispatcher::cancelDelayed(retryTimer);
            retryTimer = 0;
        }
        if (monitor) {
            nw_path_monitor_cancel(monitor);
#if !__has_feature(objc_arc)
            nw_release(monitor);
#endif
            monitor = nullptr;
        }
    }
    void watchConnectivity() {
        monitor = nw_path_monitor_create();
        if (!monitor) return;
        nw_path_monitor_set_queue(monitor, dispatch_get_main_queue());
        nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
            const int level = nw_path_get_status(path) == nw_path_status_satisfied ? 3 : 1;
            const int before = connectivityLevel.exchange(level);
            if (level == 3 && before != 3 && before != -1) {
                ST_LOG_INFO("images", "connection back: failed covers are tried again");
                Dispatcher::post([] { ImageCache::get().retryFailed(); });
            }
        });
        nw_path_monitor_start(monitor);
    }
#else
    // The connection coming back: GIO's network monitor (NetworkManager / netlink) on the main context.
    static void networkChanged(GNetworkMonitor* monitor, gboolean available, gpointer context) {
        auto* self = static_cast<Impl*>(context);
        const int level = available && g_network_monitor_get_connectivity(monitor) == G_NETWORK_CONNECTIVITY_FULL ? 3 : 1;
        const int before = self->connectivityLevel.exchange(level);
        if (level == 3 && before != 3 && before != -1) {
            ST_LOG_INFO("images", "connection back: failed covers are tried again");
            ImageCache::get().retryFailed();
        }
    }
    void watchConnectivity() {
        GNetworkMonitor* monitor = g_network_monitor_get_default();
        if (!monitor) return;
        connectivityLevel = g_network_monitor_get_network_available(monitor) ? 3 : 1;
        connectivity = g_signal_connect(monitor, "network-changed", G_CALLBACK(&Impl::networkChanged), this);
    }
#endif

    void fail(Entry& e, bool permanent) {
        e.state = State::Failed;
        e.permanent = permanent;
        const int n = std::min(e.failures++, 10);
        const uint64_t delay = permanent ? std::min(kPermanentRetryCapMs, kPermanentRetryMs << n)
                                         : std::min(kRetryCapMs, kRetryMs << n);
        e.retryAt = clockNow() + delay;
        if (!permanent) wakeIn(delay);
    }

    // A window that waits for a failed cover may be idle: repaint it when the retry is due (request() then loads).
#ifdef _WIN32
    static void CALLBACK retryTick(HWND, UINT, UINT_PTR id, DWORD) {
        auto& im = ImageCache::get().impl();
        KillTimer(nullptr, id);
        if (id == im.retryTimer) im.retryTimer = 0;
        if (auto& cb = ImageCache::get().onLoaded) cb();
    }
    void wakeIn(uint64_t delay) {
        const uint64_t at = GetTickCount64() + delay;
        if (retryTimer && retryTimerAt <= at) return;
        if (retryTimer) KillTimer(nullptr, retryTimer);
        retryTimer = SetTimer(nullptr, 0, static_cast<UINT>(std::min<uint64_t>(delay + 50, 0x7FFFFFFF)), &Impl::retryTick);
        retryTimerAt = at;
    }
#elif defined(ST_NATIVE_MAC)
    void wakeIn(uint64_t delay) {
        const uint64_t at = tickMs() + delay;
        if (retryTimer && retryTimerAt <= at) return;
        if (retryTimer) Dispatcher::cancelDelayed(retryTimer);
        const auto ms = static_cast<int64_t>(std::min<uint64_t>(delay + 50, 0x7FFFFFFF));
        retryTimer = Dispatcher::postDelayed(std::chrono::milliseconds(ms), [] {
            ImageCache::get().impl().retryTimer = 0;
            if (auto& cb = ImageCache::get().onLoaded) cb();
        });
        retryTimerAt = at;
    }
#else
    static gboolean retryTick(gpointer) {
        auto& im = ImageCache::get().impl();
        im.retryTimer = 0;
        if (auto& cb = ImageCache::get().onLoaded) cb();
        return G_SOURCE_REMOVE;
    }
    void wakeIn(uint64_t delay) {
        const uint64_t at = tickMs() + delay;
        if (retryTimer && retryTimerAt <= at) return;
        if (retryTimer) g_source_remove(retryTimer);
        retryTimer = g_timeout_add(static_cast<guint>(std::min<uint64_t>(delay + 50, 0x7FFFFFFF)), &Impl::retryTick, nullptr);
        retryTimerAt = at;
    }
#endif

    void touch(const std::string& key, Entry& e) {
        if (e.inLru) lru.erase(e.lruIt);
        lru.push_front(key);
        e.lruIt = lru.begin();
        e.inLru = true;
    }

    // keepVisible: stop at a bitmap painted in the last two frames. A screen needing more than the budget then goes
    // over it for a while instead of evicting what it draws and loading it again every frame.
    void evictTo(size_t target, bool keepVisible = true) {
        const uint64_t now = frame->load();
        while (used > target && !lru.empty()) {
            const std::string key = lru.back();
            if (auto it = entries.find(key); keepVisible && it != entries.end()) {
                const uint64_t painted = it->second.stamp->load();   // an accent fetch stamps the future: not painted
                if (painted <= now && now - painted <= 2) break;
            }
            lru.pop_back();
            auto it = entries.find(key);
            if (it != entries.end()) {
                used -= it->second.bytes;
                entries.erase(it);
            }
        }
    }

    // decoded: the picture was read (no color then means it has none), not a failure.
    void finishAccent(const std::string& url, std::optional<Color> c, bool decoded) {
        if (c) accents[url] = *c;
        else if (decoded) noAccent.insert(url);
        if (auto it = accentWaiters.find(url); it != accentWaiters.end()) {
            auto waiters = std::move(it->second);
            accentWaiters.erase(it);
            for (auto& w : waiters) w(c);
        }
    }

    void load(const std::string& key, const std::string& url, int bucket, Priority prio) {
        auto stamp = entries[key].stamp;
        auto frameNow = frame;
        ThreadPool::shared().post(
            [this, key, url, bucket, stamp, frameNow] {
                if (static_cast<int64_t>(frameNow->load() - stamp->load()) > static_cast<int64_t>(kStaleFrames)) {
                    Dispatcher::post([this, key, url, bucket] {
                        // Someone still waits for its color (fetchAccent on an entry a page requested): load it anyway.
                        if (accentWaiters.contains(url)) {
                            entries[key].stamp->store(frame->load() + 1'000'000);
                            load(key, url, bucket, Priority::High);
                            return;
                        }
                        entries.erase(key);   // re-requested later if visible again
                    });
                    return;
                }
                std::shared_ptr<Decoded> decoded;
                bool permanent = false;
                std::string bytes;
                try {
                    bytes = loadBytes(url);
                } catch (const LoadError& e) {
                    permanent = e.permanent;
                    ST_LOG_DEBUG("images", "load failed {}: {}", url, e.what());
                } catch (const std::exception& e) {
                    ST_LOG_DEBUG("images", "load failed {}: {}", url, e.what());
                }
                if (!bytes.empty()) {
                    try {
                        decoded = std::make_shared<Decoded>(decode(bytes, bucket));
                    } catch (const std::exception& e) {
                        // The picture itself is bad: the same bytes never decode. The next try downloads it again.
                        permanent = true;
                        ST_LOG_DEBUG("images", "decode failed {}: {}", url, e.what());
                        if (localFilePath(url).empty()) {
                            std::error_code ec;
                            fs::remove(paths::imageCacheDir() / hashName(url), ec);
                        }
                    }
                }
                Dispatcher::post([this, key, url, decoded, permanent] {
                    auto it = entries.find(key);
                    if (it == entries.end()) {   // cleared meanwhile: still answer the color
                        finishAccent(url, decoded ? decoded->accent : std::nullopt, decoded != nullptr);
                        return;
                    }
                    auto& e = it->second;
                    if (!decoded) {
                        fail(e, permanent);
                        finishAccent(url, std::nullopt, false);
                        return;
                    }
                    if (!Device::get().ready()) {   // nothing on screen: re-requested when painted again
                        entries.erase(it);
                        finishAccent(url, decoded->accent, true);
                        return;
                    }
                    e.bitmap = createBitmap(decoded->pixels.data(), static_cast<int>(decoded->width),
                                            static_cast<int>(decoded->height), static_cast<int>(decoded->stride));
#ifdef ST_NATIVE_MAC
                    if (e.bitmap && decoded->opaque) e.bitmap->setOpaque(true);
#endif
                    if (!e.bitmap) {
                        fail(e, false);
                        finishAccent(url, decoded->accent, true);
                        return;
                    }
                    e.state = State::Ready;
                    e.failures = 0;
                    e.generation = Device::get().generation();
                    e.paintedAt = std::max(e.paintedAt, tickMs());   // its grace period starts when it is ready
                    e.bytes = decoded->pixels.size();
                    used += e.bytes;
                    touch(key, e);
                    finishAccent(url, decoded->accent, true);
                    evictTo(budget);
                    if (auto& cb = ImageCache::get().onLoaded) cb();
                });
            },
            prio);
    }
};

ImageCache& ImageCache::get() {
    static ImageCache instance;
    return instance;
}

ImageCache::Impl& ImageCache::impl() const {
    static Impl instance;
    return instance;
}

void ImageCache::beginFrame() {
    auto& im = impl();
    im.frame->fetch_add(1);
    im.tick = tickMs();
}

void ImageCache::beginScope() { ++impl().scope; }

size_t ImageCache::expire(uint64_t idleMs) {
    auto& im = impl();
    const uint64_t frameNow = im.frame->load(), tick = tickMs();
    size_t freed = 0;
    for (auto it = im.lru.end(); it != im.lru.begin();) {
        --it;
        auto found = im.entries.find(*it);
        if (found == im.entries.end()) continue;
        const Impl::Entry& e = found->second;
        const uint64_t painted = e.stamp->load();   // an accent fetch stamps the future: not painted
        if ((painted <= frameNow && frameNow - painted <= 2) || e.scope + 1 >= im.scope || e.paintedAt + idleMs > tick)
            continue;
        freed += e.bytes;
        im.used -= e.bytes;
        im.entries.erase(found);
        it = im.lru.erase(it);
    }
    return freed;
}

Bitmap* ImageCache::request(const std::string& url, int px, Priority priority) {
    if (url.empty()) return nullptr;
    auto& im = impl();
    const int bucket = bucketFor(px);
    std::string key = url;
    key += '#';
    key += std::to_string(bucket);

    auto it = im.entries.find(key);
    if (it == im.entries.end()) {
        auto& e = im.entries[key];
        e.stamp->store(im.frame->load());
        e.scope = im.scope;
        e.paintedAt = im.tick;
        im.load(key, url, bucket, priority);
        return nullptr;
    }
    auto& e = it->second;
    e.stamp->store(im.frame->load());
    e.scope = im.scope;
    e.paintedAt = im.tick;
    if (e.state == Impl::State::Failed && clockNow() >= e.retryAt) {   // its retry time has come
        e.state = Impl::State::Pending;
        im.load(key, url, bucket, priority);
        return nullptr;
    }
    if (e.state != Impl::State::Ready) return nullptr;
    if (e.generation != Device::get().generation()) {   // device lost: reload
        im.used -= e.bytes;
        if (e.inLru) im.lru.erase(e.lruIt);
        im.entries.erase(it);
        return request(url, px, priority);
    }
    im.touch(key, e);
    return e.bitmap.Get();
}

bool ImageCache::isFailed(const std::string& url, int px) const {
    auto& im = impl();
    auto it = im.entries.find(url + '#' + std::to_string(bucketFor(px)));
    return it != im.entries.end() && it->second.state == Impl::State::Failed;
}

std::optional<Color> ImageCache::accentOf(const std::string& url) const {
    auto& im = impl();
    if (auto it = im.accents.find(url); it != im.accents.end()) return it->second;
    return std::nullopt;
}

void ImageCache::fetchAccent(const std::string& url, std::function<void(std::optional<Color>)> done) {
    auto& im = impl();
    if (auto c = accentOf(url)) {
        done(c);
        return;
    }
    // A small bucket is enough for color extraction and shares the player-bar thumbnail.
    const std::string key = url + "#128";
    auto it = im.entries.find(key);
    // Known to have no vivid color (decoded before, or loaded right now: its color would be in accents), or failed and
    // not to be tried again yet: answer now rather than wait for a load that never comes.
    if (im.noAccent.contains(url) || (it != im.entries.end() && it->second.state == Impl::State::Ready) ||
        (it != im.entries.end() && it->second.state == Impl::State::Failed && clockNow() < it->second.retryAt)) {
        done(std::nullopt);
        return;
    }
    im.accentWaiters[url].push_back(std::move(done));
    if (it == im.entries.end() || it->second.state == Impl::State::Failed) {
        // Stamped in the future: an accent fetch is never considered stale.
        auto& e = im.entries[key];
        e.state = Impl::State::Pending;
        e.stamp->store(im.frame->load() + 1'000'000);
        im.load(key, url, 128, Priority::High);
    }
}

void ImageCache::retryFailed() {
    auto& im = impl();
    const uint64_t now = clockNow();
    bool any = false;
    for (auto& [key, e] : im.entries)
        if (e.state == Impl::State::Failed && !e.permanent && e.retryAt > now) {
            e.retryAt = now;
            any = true;
        }
    if (any && onLoaded) onLoaded();
}

void ImageCache::setClockForTests(uint64_t (*now)()) { g_clock = now; }

void ImageCache::setBudget(size_t bytes) {
    impl().budget = bytes;
    impl().evictTo(bytes);
}

void ImageCache::trim(float keepFraction, bool keepVisible) {
    auto& im = impl();
    im.evictTo(static_cast<size_t>(static_cast<double>(im.used) * keepFraction), keepVisible);
}

void ImageCache::clear() {
    auto& im = impl();
    im.entries.clear();
    im.lru.clear();
    im.used = 0;
}

size_t ImageCache::memoryBytes() const { return impl().used; }

ImageCache::Stats ImageCache::stats() const {
    auto& im = impl();
    Stats s;
    s.bytes = im.used;
    s.budget = im.budget;
    s.accents = im.accents.size();
    for (const auto& [key, e] : im.entries) {
        if (e.state == Impl::State::Pending) ++s.pending;
        else if (e.state == Impl::State::Failed) ++s.failed;
        if (e.state != Impl::State::Ready) continue;
        ++s.ready;
        const int bucket = std::atoi(key.c_str() + key.rfind('#') + 1);
        size_t b = 0;
        for (int size : kBuckets)
            if (bucket > size) ++b;
        ++s.bucketCount[b];
        s.bucketBytes[b] += e.bytes;
    }
    return s;
}

void ImageCache::pruneDisk(size_t maxBytes) {
    std::error_code ec;
    struct F {
        fs::path p;
        fs::file_time_type t;
        uintmax_t s;
    };
    std::vector<F> files;
    uintmax_t total = 0;
    for (const auto& de : fs::directory_iterator(paths::imageCacheDir(), ec)) {
        if (!de.is_regular_file(ec)) continue;
        F f{de.path(), de.last_write_time(ec), de.file_size(ec)};
        total += f.s;
        files.push_back(std::move(f));
    }
    if (total <= maxBytes) return;
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.t < b.t; });
    for (const auto& f : files) {
        if (total <= maxBytes * 8 / 10) break;
        fs::remove(f.p, ec);
        total -= f.s;
    }
}

ImageCache::Pixels ImageCache::decodePixels(const std::string& url, int px) {
    Decoded d = decode(loadBytes(url), std::max(1, px));
    Pixels p;
    p.bgra = std::move(d.pixels);
    p.width = static_cast<int>(d.width);
    p.height = static_cast<int>(d.height);
    p.stride = static_cast<int>(d.stride);
    return p;
}

// ---------------------------------------------------------------------------------------------------

std::optional<Color> extractAccent(const uint8_t* px, int w, int h, int stride) {
    // Quantize to 4 bits/channel (4096 bins) over a sparse sample grid.
    struct Bin {
        uint32_t n = 0;
        uint32_t r = 0, g = 0, b = 0;
    };
    std::vector<Bin> bins(4096);
    const int step = std::max(1, std::min(w, h) / 48);
    for (int y = 0; y < h; y += step) {
        const uint8_t* row = px + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; x += step) {
            const uint8_t b = row[x * 4], g = row[x * 4 + 1], r = row[x * 4 + 2];
            auto& bin = bins[((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4)];
            ++bin.n;
            bin.r += r;
            bin.g += g;
            bin.b += b;
        }
    }
    float bestScore = 0;
    Color best;
    for (const auto& bin : bins) {
        if (bin.n == 0) continue;
        const Color c{bin.r / (255.f * bin.n), bin.g / (255.f * bin.n), bin.b / (255.f * bin.n), 1};
        const Hsl hsl = toHsl(c);
        if (hsl.l < 0.12f || hsl.l > 0.92f) continue;
        const float score = static_cast<float>(bin.n) * hsl.s * hsl.s;
        if (score > bestScore) {
            bestScore = score;
            best = c;
        }
    }
    Hsl hsl = toHsl(best);
    if (bestScore <= 0 || hsl.s < 0.12f) return std::nullopt;   // grayscale art -> keep default accent
    hsl.s = std::max(hsl.s, 0.55f);
    hsl.l = std::clamp(hsl.l, 0.55f, 0.80f);
    return fromHsl(hsl);
}

} // namespace st::gfx
