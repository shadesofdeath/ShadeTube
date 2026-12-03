#include "core/SafeFile.h"

#include "core/Log.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace st::safefile {

namespace fs = std::filesystem;

namespace {

constexpr char kTag[] = "files";
constexpr uint64_t kMaxRead = 1024ull * 1024 * 1024;   // a user-data file above 1 GB is not ours

struct FileState {
    std::mutex m;            // one save of the file at a time
    uint64_t landed = 0;     // the newest ticket written
};

struct Registry {
    std::mutex m;
    std::unordered_map<std::wstring, std::shared_ptr<FileState>> files;
    std::unordered_set<std::wstring> protectedFiles;
    std::vector<Incident> incidents;
};
Registry& registry() {
    static Registry r;
    return r;
}

std::atomic<uint64_t> g_ticket{0};

std::wstring keyOf(const fs::path& file) {
    std::error_code ec;
    fs::path p = fs::absolute(file, ec);
    if (ec) p = file;
    std::wstring k = p.lexically_normal().wstring();
#ifdef _WIN32
    if (!k.empty()) CharLowerBuffW(k.data(), static_cast<DWORD>(k.size()));   // NTFS names are case-insensitive
#endif
    return k;
}

std::shared_ptr<FileState> stateOf(const std::wstring& key) {
    auto& r = registry();
    std::lock_guard lock(r.m);
    auto& s = r.files[key];
    if (!s) s = std::make_shared<FileState>();
    return s;
}

void protect(const fs::path& file) {
    auto& r = registry();
    std::lock_guard lock(r.m);
    r.protectedFiles.insert(keyOf(file));
}

std::string nameOf(const fs::path& file) { return toUtf8(file.filename().wstring()); }

enum class Got { Missing, Read, Locked };

#ifdef _WIN32

unsigned long systemError() { return GetLastError(); }
bool fileExists(const fs::path& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
void removeFile(const fs::path& p) { DeleteFileW(p.c_str()); }
// A rename to a name that is free (the .corrupt copy, the current file back from .old), write-through.
bool moveAside(const fs::path& from, const fs::path& to) { return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE; }

// Writes `data` to `tmp` and flushes it to the disk; false (and no .tmp left) on any failure, the close included.
bool writeFlushed(const fs::path& tmp, std::string_view data) {
    const HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t done = 0;
    while (ok && done < data.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, 16u << 20));
        DWORD written = 0;
        ok = WriteFile(h, data.data() + done, chunk, &written, nullptr) && written == chunk;
        done += written;
    }
    ok = ok && FlushFileBuffers(h);
    const DWORD error = ok ? 0 : GetLastError();
    ok = CloseHandle(h) && ok;
    if (!ok) {
        DeleteFileW(tmp.c_str());
        SetLastError(error ? error : GetLastError());
    }
    return ok;
}

// A rename an antivirus scanner or a backup tool may briefly hold up (it opens a file just written). Replaces `to`,
// write-through.
bool moveWithRetry(const fs::path& from, const fs::path& to) {
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD e = GetLastError();
        if (attempt >= 4 || (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION)) {
            SetLastError(e);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
}

// The whole file; a locked one is tried again a few times (a scanner, a backup, Windows Search).
Got readAll(const fs::path& file, std::string& out) {
    for (int attempt = 0;; ++attempt) {
        const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return Got::Missing;
            if (attempt >= 2) return Got::Locked;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }
        LARGE_INTEGER size{};
        bool ok = GetFileSizeEx(h, &size) && static_cast<uint64_t>(size.QuadPart) <= kMaxRead;
        if (ok) {
            out.resize(static_cast<size_t>(size.QuadPart));
            size_t done = 0;
            while (ok && done < out.size()) {
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - done, 16u << 20));
                DWORD got = 0;
                ok = ReadFile(h, out.data() + done, chunk, &got, nullptr) != FALSE;
                if (ok && got == 0) break;   // shorter than its size said (changed meanwhile)
                done += got;
            }
            out.resize(done);
        }
        CloseHandle(h);
        if (ok) return Got::Read;
        if (attempt >= 2) return Got::Locked;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

#else // POSIX: the same steps with fsync (the data, then the folder after each rename: the renames' write-through)

unsigned long systemError() { return static_cast<unsigned long>(errno); }
bool fileExists(const fs::path& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0;
}
void removeFile(const fs::path& p) { ::unlink(p.c_str()); }

// The folder's entry changes reach the disk (a rename is durable only once its directory is synced).
void syncFolder(const fs::path& file) {
    const fs::path dir = file.has_parent_path() ? file.parent_path() : fs::path(".");
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    ::fsync(fd);
    ::close(fd);
}

bool moveAside(const fs::path& from, const fs::path& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) return false;
    syncFolder(to);
    return true;
}

// User data stays private to the user (0600), as %LOCALAPPDATA% is on Windows.
bool writeFlushed(const fs::path& tmp, std::string_view data) {
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = true;
    size_t done = 0;
    while (ok && done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, std::min<size_t>(data.size() - done, 16u << 20));
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        if (ok) done += static_cast<size_t>(n);
    }
    ok = ok && ::fsync(fd) == 0;
    const int error = ok ? 0 : errno;
    ok = ::close(fd) == 0 && ok;
    if (!ok) {
        const int e = error ? error : errno;
        ::unlink(tmp.c_str());
        errno = e;
    }
    return ok;
}

bool moveWithRetry(const fs::path& from, const fs::path& to) {
    for (int attempt = 0;; ++attempt) {
        if (::rename(from.c_str(), to.c_str()) == 0) {
            syncFolder(to);
            return true;
        }
        const int e = errno;
        if (attempt >= 4 || (e != EBUSY && e != EINTR)) {
            errno = e;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
}

Got readAll(const fs::path& file, std::string& out) {
    for (int attempt = 0;; ++attempt) {
        const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            const int e = errno;
            if (e == ENOENT || e == ENOTDIR) return Got::Missing;
            if (attempt >= 2) return Got::Locked;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }
        struct stat st{};
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && static_cast<uint64_t>(st.st_size) <= kMaxRead;
        if (ok) {
            out.resize(static_cast<size_t>(st.st_size));
            size_t done = 0;
            while (ok && done < out.size()) {
                const ssize_t got = ::read(fd, out.data() + done, std::min<size_t>(out.size() - done, 16u << 20));
                if (got < 0 && errno == EINTR) continue;
                ok = got >= 0;
                if (ok && got == 0) break;   // shorter than its size said (changed meanwhile)
                if (ok) done += static_cast<size_t>(got);
            }
            out.resize(done);
        }
        const int e = errno;
        ::close(fd);
        if (ok) return Got::Read;
        errno = e;
        if (attempt >= 2) return Got::Locked;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

#endif

// The first free <file>.corrupt, <file>.corrupt-2, ...
fs::path corruptName(const fs::path& file) {
    for (int n = 1; n < 100; ++n) {
        const fs::path p = sibling(file, n == 1 ? std::wstring(L".corrupt") : L".corrupt-" + std::to_wstring(n));
        if (!fileExists(p)) return p;
    }
    return {};
}

} // namespace

fs::path sibling(const fs::path& file, std::wstring_view suffix) {
    fs::path p = file;
    p += std::wstring(suffix);
    return p;
}

uint64_t ticket() { return ++g_ticket; }

bool isProtected(const fs::path& file) {
    auto& r = registry();
    std::lock_guard lock(r.m);
    return r.protectedFiles.contains(keyOf(file));
}

bool write(const fs::path& file, std::string_view data, const WriteOptions& options) {
    if (file.empty()) return false;
    const std::wstring key = keyOf(file);
    const auto state = stateOf(key);
    std::lock_guard lock(state->m);
    if (options.ticket && options.ticket < state->landed) return true;   // a newer save already landed
    if (isProtected(file)) {
        ST_LOG_WARN(kTag, "not saving {}: the file on disk could not be read or set aside this session", nameOf(file));
        return false;
    }
    std::error_code ec;
    if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
    const fs::path tmp = sibling(file, L".tmp");
    if (!writeFlushed(tmp, data)) {
        ST_LOG_ERROR(kTag, "could not write {}.tmp (error {})", nameOf(file), systemError());
        return false;
    }
    // The previous generation stays as .old (read()'s fallback); a failed rotation only costs that copy.
    const fs::path old = sibling(file, L".old");
    const bool hadFile = fileExists(file);
    bool rotated = false;
    if (options.keepOld && hadFile) {
        rotated = moveWithRetry(file, old);
        if (!rotated) ST_LOG_WARN(kTag, "could not keep {}.old (error {})", nameOf(file), systemError());
    }
    if (!moveWithRetry(tmp, file)) {
        ST_LOG_ERROR(kTag, "could not replace {} (error {})", nameOf(file), systemError());
        removeFile(tmp);
        if (rotated) moveAside(old, file);   // the current file back in place
        return false;
    }
    if (options.ticket) state->landed = options.ticket;
    return true;
}

ReadResult read(const fs::path& file, const std::function<bool(const std::string&)>& accept) {
    ReadResult r;
    const auto usable = [&](const std::string& text) {
        try {
            return !accept || accept(text);
        } catch (...) {
            return false;
        }
    };
    const auto fallback = [&](bool withTmp) -> bool {
        for (const auto& [suffix, from] : {std::pair{L".tmp", From::Tmp}, std::pair{L".old", From::Old}}) {
            if (from == From::Tmp && !withTmp) continue;
            std::string text;
            if (readAll(sibling(file, suffix), text) == Got::Read && usable(text)) {
                r.data = std::move(text);
                r.from = from;
                return true;
            }
        }
        return false;
    };
    // What came from .tmp / .old is put back as the file (no .old rotation: there is no file), so the next start reads
    // it directly and a later save keeps it as .old.
    const auto putBack = [&] {
        if (r.data && r.from != From::Main) write(file, *r.data);
    };

    std::string text;
    switch (readAll(file, text)) {
    case Got::Missing:
        // A power cut between the two renames of write(): its complete .tmp is the newest copy, else .old.
        if (fallback(true)) {
            ST_LOG_WARN(kTag, "{} missing; restored the {} copy", nameOf(file), r.from == From::Tmp ? ".tmp" : ".old");
            putBack();
        }
        return r;
    case Got::Locked:
        r.locked = true;
        protect(file);
        ST_LOG_WARN(kTag, "{} could not be read (error {}); it is left alone this session", nameOf(file), systemError());
        fallback(false);
        return r;
    case Got::Read: break;
    }
    if (usable(text)) {
        r.data = std::move(text);
        r.from = From::Main;
        return r;
    }

    // There but unusable: set aside (never replaced), then the previous generation.
    r.damaged = true;
    const fs::path aside = corruptName(file);
    if (!aside.empty() && moveAside(file, aside)) {
        r.keptAs = aside;
    } else {
        protect(file);
        ST_LOG_WARN(kTag, "{} could not be set aside (error {}); it is left alone this session", nameOf(file), systemError());
    }
    if (fallback(false) && !r.keptAs.empty()) putBack();
    ST_LOG_WARN(kTag, "{} is damaged ({} bytes){}{}", nameOf(file), text.size(),
                r.keptAs.empty() ? std::string() : "; kept as " + nameOf(r.keptAs),
                r.data ? "; restored the previous copy (.old)" : "; no earlier copy");
    auto& reg = registry();
    std::lock_guard lock(reg.m);
    reg.incidents.push_back({file, r.keptAs, r.data.has_value()});
    return r;
}

std::optional<nlohmann::json> readJson(const fs::path& file, const std::function<bool(const nlohmann::json&)>& valid) {
    std::optional<nlohmann::json> parsed;
    const ReadResult r = read(file, [&](const std::string& text) {
        nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !(valid ? valid(j) : j.is_object())) return false;
        parsed = std::move(j);
        return true;
    });
    if (!r.data) return std::nullopt;
    return parsed;
}

std::vector<Incident> takeIncidents() {
    auto& r = registry();
    std::lock_guard lock(r.m);
    return std::exchange(r.incidents, {});
}

#ifdef _WIN32

bool replace(const fs::path& from, const fs::path& to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool move(const fs::path& from, const fs::path& to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH) != FALSE;
}

unsigned long lastError() { return GetLastError(); }

#else

bool replace(const fs::path& from, const fs::path& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) return false;
    syncFolder(to);
    return true;
}

bool move(const fs::path& from, const fs::path& to) {
    if (fileExists(to)) {
        errno = EEXIST;
        return false;
    }
    if (::rename(from.c_str(), to.c_str()) == 0) {
        syncFolder(to);
        return true;
    }
    if (errno != EXDEV) return false;
    // Another file system: copy, flush, then drop the original (a failed copy leaves nothing behind).
    std::error_code ec;
    if (!fs::copy_file(from, to, fs::copy_options::none, ec)) {
        const int e = ec.value() ? ec.value() : EIO;
        ::unlink(to.c_str());
        errno = e;
        return false;
    }
    const int fd = ::open(to.c_str(), O_RDONLY | O_CLOEXEC);
    const bool flushed = fd >= 0 && ::fsync(fd) == 0;
    if (fd >= 0) ::close(fd);
    if (!flushed) {
        const int e = errno ? errno : EIO;
        ::unlink(to.c_str());
        errno = e;
        return false;
    }
    syncFolder(to);
    ::unlink(from.c_str());
    return true;
}

unsigned long lastError() { return static_cast<unsigned long>(errno); }

#endif

} // namespace st::safefile
