#include "app/LocalLibrary.h"

#include "app/Genres.h"
#include "audio/XiphTags.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propvarutil.h>
#include <wrl/client.h>
// PKEY_* definitions (selectany) for this file.
#include <initguid.h>
#include <propkey.h>
#else
#include "audio/TagWriter.h"

#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include "app/MacHelpers.h"
#else
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}
#include <glib.h>
#endif

#include <dirent.h>
#include <fcntl.h>
#include <mntent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <functional>
#endif

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#pragma comment(lib, "propsys.lib")
#endif

namespace st::app {

namespace fs = std::filesystem;
#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#else
namespace {
// Milliseconds of the monotonic clock, as Windows' GetTickCount64 (the scan scheduling below counts in it).
uint64_t GetTickCount64() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace
#endif
using json = nlohmann::json;

namespace local {

namespace {

// Names and extensions, compared without case on both systems.
std::wstring lower(std::wstring_view s) {
    if (s.empty()) return {};
#ifdef _WIN32
    std::wstring out(s);
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), static_cast<int>(s.size()), out.data(),
                  static_cast<int>(out.size()), nullptr, nullptr, 0);
    return out;
#else
    return toLowerSimple(s);   // the same invariant (simple) mapping
#endif
}

// A path as the file system tells paths apart: Windows ignores case (the lower-cased path), Linux doesn't (the path
// itself: "Song.mp3" and "song.mp3" are two files there).
std::wstring pathKey(std::wstring_view s) {
#ifdef _WIN32
    return lower(s);
#else
    return std::wstring(s);
#endif
}

uint64_t fnv1a(const void* data, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    const auto* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex64(uint64_t v) {
    char b[17];
    snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string trim(std::string s) {
    const auto sp = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\0'; };
    while (!s.empty() && sp(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && sp(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

#ifdef _WIN32
// COM for the calling thread (MTA); a thread that is already STA keeps it (and we don't uninitialize it).
struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

// ---- property store ---------------------------------------------------------------------------------

std::string propString(IPropertyStore* ps, REFPROPERTYKEY key) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::string out;
    if (SUCCEEDED(ps->GetValue(key, &pv)) && pv.vt != VT_EMPTY) {
        PWSTR s = nullptr;
        if (SUCCEEDED(PropVariantToStringAlloc(pv, &s)) && s) out = trim(toUtf8(s));
        CoTaskMemFree(s);
    }
    PropVariantClear(&pv);
    return out;
}

// Multi-valued strings (System.Music.Artist is a vector); a single value may still be "A; B".
std::vector<std::string> propStrings(IPropertyStore* ps, REFPROPERTYKEY key) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::vector<std::string> raw;
    if (SUCCEEDED(ps->GetValue(key, &pv)) && pv.vt != VT_EMPTY) {
        if (pv.vt == (VT_VECTOR | VT_LPWSTR)) {
            for (ULONG i = 0; i < pv.calpwstr.cElems; ++i)
                if (pv.calpwstr.pElems[i]) raw.push_back(toUtf8(pv.calpwstr.pElems[i]));
        } else {
            PWSTR s = nullptr;
            if (SUCCEEDED(PropVariantToStringAlloc(pv, &s)) && s) raw.push_back(toUtf8(s));
            CoTaskMemFree(s);
        }
    }
    PropVariantClear(&pv);
    std::vector<std::string> out;
    for (const auto& r : raw) {
        size_t start = 0;
        while (start <= r.size()) {
            const size_t semi = r.find(';', start);
            std::string part = trim(r.substr(start, semi == std::string::npos ? std::string::npos : semi - start));
            if (!part.empty() && std::find(out.begin(), out.end(), part) == out.end()) out.push_back(std::move(part));
            if (semi == std::string::npos) break;
            start = semi + 1;
        }
    }
    return out;
}

uint64_t propUInt(IPropertyStore* ps, REFPROPERTYKEY key) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    ULONGLONG v = 0;
    if (SUCCEEDED(ps->GetValue(key, &pv)) && pv.vt != VT_EMPTY) PropVariantToUInt64(pv, &v);
    PropVariantClear(&pv);
    return v;
}
#endif

const wchar_t* imageExt(const std::string& b) {
    auto starts = [&](std::string_view sig, size_t at = 0) { return b.size() >= at + sig.size() && b.compare(at, sig.size(), sig) == 0; };
    if (starts("\xFF\xD8\xFF")) return L".jpg";
    if (starts("\x89PNG")) return L".png";
    if (starts("GIF8")) return L".gif";
    if (starts("BM")) return L".bmp";
    if (starts("RIFF") && starts("WEBP", 8)) return L".webp";
    return nullptr;   // not an image WIC decodes: ignore it
}

// ID3v2 APIC / PIC of an MP3, read directly: Windows' handler drops pictures whose frame doesn't follow the tag
// version to the letter (e.g. a v2.3 APIC with UTF-8 = encoding 3, which only v2.4 defines). Front cover preferred.
std::string id3Picture(const std::wstring& path) {
    std::ifstream f(fs::path(path), std::ios::binary);
    unsigned char h[10];
    if (!f.read(reinterpret_cast<char*>(h), 10) || h[0] != 'I' || h[1] != 'D' || h[2] != '3' || h[3] < 2 || h[3] > 4) return {};
    const int ver = h[3];
    const uint32_t tagSize = (h[6] & 0x7Fu) << 21 | (h[7] & 0x7Fu) << 14 | (h[8] & 0x7Fu) << 7 | (h[9] & 0x7Fu);
    if (tagSize == 0 || tagSize > 32u * 1024 * 1024) return {};
    std::string tag(tagSize, '\0');
    if (!f.read(tag.data(), tagSize)) return {};
    auto deunsync = [](std::string& s) {   // 0xFF 0x00 -> 0xFF
        size_t o = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            s[o++] = s[i];
            if (static_cast<unsigned char>(s[i]) == 0xFF && i + 1 < s.size() && s[i + 1] == 0) ++i;
        }
        s.resize(o);
    };
    if ((h[5] & 0x80) && ver < 4) deunsync(tag);
    auto be = [&](size_t at, int n, bool syncsafe) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) v = syncsafe ? (v << 7) | (static_cast<unsigned char>(tag[at + i]) & 0x7Fu) : (v << 8) | static_cast<unsigned char>(tag[at + i]);
        return v;
    };
    size_t pos = 0;
    if ((h[5] & 0x40) && ver >= 3 && tag.size() >= 4)   // extended header
        pos = ver == 4 ? be(0, 4, true) : be(0, 4, false) + 4;
    const size_t headLen = ver == 2 ? 6 : 10;
    std::string best;
    while (pos + headLen <= tag.size() && tag[pos] != 0) {
        const std::string id = tag.substr(pos, ver == 2 ? 3 : 4);
        const uint32_t size = ver == 2 ? be(pos + 3, 3, false) : be(pos + 4, 4, ver == 4);
        const int fmtFlags = ver == 2 ? 0 : static_cast<unsigned char>(tag[pos + 9]);
        pos += headLen;
        if (size == 0 || size > tag.size() - pos) break;
        if (id == "APIC" || id == "PIC") {
            std::string d = tag.substr(pos, size);
            if (ver == 4 && (fmtFlags & 0x02)) deunsync(d);
            if (ver == 4 && (fmtFlags & 0x01) && d.size() >= 4) d.erase(0, 4);   // data length indicator
            if (ver == 4 && (fmtFlags & 0x0C)) {   // compressed / encrypted: not supported
                pos += size;
                continue;
            }
            const int enc = d.empty() ? 0 : static_cast<unsigned char>(d[0]);
            size_t p = 1;
            if (id == "PIC") p += 3;                                  // "JPG" / "PNG"
            else p = d.find('\0', 1) == std::string::npos ? d.size() : d.find('\0', 1) + 1;   // mime
            const int type = p < d.size() ? static_cast<unsigned char>(d[p]) : 0;
            ++p;
            if (enc == 1 || enc == 2) {   // UTF-16 description: double-NUL terminated
                while (p + 1 < d.size() && !(d[p] == 0 && d[p + 1] == 0)) p += 2;
                p += 2;
            } else {
                while (p < d.size() && d[p] != 0) ++p;
                ++p;
            }
            if (p < d.size() && (best.empty() || type == 3)) {
                best = d.substr(p);
                if (type == 3) break;
            }
        }
        pos += size;
    }
    return best;
}

#ifdef _WIN32
// Embedded picture as the property handlers expose it (ID3 APIC / MP4 covr / FLAC PICTURE / WM/Picture).
std::string thumbnailBytes(IPropertyStore* ps) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::string bytes;
    if (SUCCEEDED(ps->GetValue(PKEY_ThumbnailStream, &pv)) && pv.vt == VT_STREAM && pv.pStream) {
        STATSTG st{};
        const uint64_t size = SUCCEEDED(pv.pStream->Stat(&st, STATFLAG_NONAME)) ? st.cbSize.QuadPart : 0;
        if (size > 0 && size <= 16u * 1024 * 1024) {
            LARGE_INTEGER zero{};
            pv.pStream->Seek(zero, STREAM_SEEK_SET, nullptr);
            bytes.resize(static_cast<size_t>(size));
            ULONG got = 0;
            if (FAILED(pv.pStream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &got))) got = 0;
            bytes.resize(got);
        }
    }
    PropVariantClear(&pv);
    return bytes;
}
#endif

// Written once as <hash of the bytes>.<ext>: an album's tracks share one file. "" when `bytes` isn't an image.
std::wstring saveCover(const std::string& bytes, const fs::path& coverDir) {
    const wchar_t* ext = imageExt(bytes);
    if (!ext) return {};
    const fs::path file = coverDir / (toWide(hex64(fnv1a(bytes.data(), bytes.size()))) + ext);
    std::error_code ec;
    if (fs::exists(file, ec)) return file.wstring();
    fs::create_directories(coverDir, ec);
    // Another reader thread may write the same cover: private temp name, then rename.
    fs::path tmp = file;
#ifdef _WIN32
    tmp += L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
#else
    tmp += L"." + std::to_wstring(std::hash<std::thread::id>{}(std::this_thread::get_id())) + L".tmp";
#endif
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return {};
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!f) return {};
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (!fs::exists(file, ec)) return {};
    }
    return file.wstring();
}

// ---- file name fallback ("01 - Artist - Title.mp3") ----------------------------------------------------

bool isDash(wchar_t c) { return c == L'-' || c == L'\u2013' || c == L'\u2014'; }

// Up to 3 ASCII digits after optional spaces ("2/2" -> 2); 0 when there are none. (iswdigit would also accept
// superscripts and other scripts' digits, which don't parse as numbers.)
int leadingNumber(std::wstring_view s) {
    size_t i = 0;
    while (i < s.size() && s[i] == L' ') ++i;
    int n = 0;
    for (size_t d = 0; i < s.size() && d < 3 && s[i] >= L'0' && s[i] <= L'9'; ++i, ++d) n = n * 10 + (s[i] - L'0');
    return n;
}

void fromFileName(Entry& e) {
    std::wstring stem = fs::path(e.path).stem().wstring();
    if (stem.find(L' ') == std::wstring::npos) std::replace(stem.begin(), stem.end(), L'_', L' ');
    // Leading track number: "01 - ", "01 – ", "1. ", "01) ", "07_", or a zero-padded "01 " ("50 Cent" stays).
    size_t d = 0;
    int number = 0;
    while (d < stem.size() && d < 3 && stem[d] >= L'0' && stem[d] <= L'9') number = number * 10 + (stem[d++] - L'0');
    if (d > 0 && d < stem.size()) {
        size_t rest = std::wstring::npos;
        const wchar_t c = stem[d];
        if (c == L'.' || c == L')' || c == L'_' || isDash(c)) rest = d + 1;
        else if (c == L' ' && d + 2 < stem.size() && isDash(stem[d + 1]) && stem[d + 2] == L' ') rest = d + 3;
        else if (c == L' ' && stem[0] == L'0') rest = d + 1;
        if (rest != std::wstring::npos) {
            while (rest < stem.size() && (stem[rest] == L' ' || isDash(stem[rest]))) ++rest;
            if (rest < stem.size()) {
                if (e.trackNumber == 0) e.trackNumber = number;
                stem = stem.substr(rest);
            }
        }
    }
    // "Artist - Title": split at the earliest " - " / " – " / " — ".
    std::wstring artist, title = stem;
    size_t at = std::wstring::npos, sepLen = 0;
    for (const wchar_t* sep : {L" - ", L" \u2013 ", L" \u2014 "}) {
        const size_t pos = stem.find(sep);
        if (pos != std::wstring::npos && pos > 0 && pos < at) {
            at = pos;
            sepLen = wcslen(sep);
        }
    }
    if (at != std::wstring::npos) {
        artist = stem.substr(0, at);
        title = stem.substr(at + sepLen);
    }
    if (e.title.empty()) e.title = trim(toUtf8(title.empty() ? stem : title));
    if (e.artists.empty() && e.albumArtist.empty() && !artist.empty()) e.artists.push_back(trim(toUtf8(artist)));
}

// Disc from the album's folder name: "CD2", "CD 2", "Disc 2", "Disk 2 - Bonus" -> 2; 0 otherwise.
int discFromFolder(const std::wstring& filePath) {
    const std::wstring name = lower(fs::path(filePath).parent_path().filename().wstring());
    for (const wchar_t* prefix : {L"cd", L"disc", L"disk"})
        if (name.starts_with(prefix)) return leadingNumber(std::wstring_view(name).substr(wcslen(prefix)));
    return 0;
}

// ---- paths ---------------------------------------------------------------------------------------------

#ifdef _WIN32
constexpr wchar_t kSep = L'\\';

// Names the UTF-8 model (index, ids, file URLs, settings) can hold: no unpaired UTF-16 surrogates.
bool validUtf16(std::wstring_view s) {
    return s.empty() || WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0,
                                            nullptr, nullptr) > 0;
}

// Folders the walk never enters: junctions / symlinks / mount points (name surrogates: loops; cloud placeholder
// folders such as OneDrive's ARE walked), hidden or system folders ($RECYCLE.BIN), "." folders (.git) and names the
// index can't store.
bool skipDir(DWORD attrs, DWORD reparseTag, std::wstring_view name) {
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(reparseTag)) return true;
    if (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) return true;
    return name.empty() || name.front() == L'.' || !validUtf16(name);
}

// "C:\" / "\\server\share\" of a path ("" when it has neither form).
std::wstring volumeRoot(const std::wstring& path) {
    if (path.size() >= 2 && path[1] == L':') return path.substr(0, 2) + L"\\";
    if (path.starts_with(L"\\\\")) {
        const size_t server = path.find(L'\\', 2);
        if (server == std::wstring::npos) return path + L"\\";
        const size_t share = path.find(L'\\', server + 1);
        return (share == std::wstring::npos ? path : path.substr(0, share)) + L"\\";
    }
    return {};
}

// Listing `dir` failed with `err`. true: it is only unreachable right now (volume / share offline, access denied,
// device error) and its indexed tracks must be kept; false: it is empty, or really gone from a reachable volume.
bool unreachable(const std::wstring& dir, DWORD err) {
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) return false;   // empty (a drive root has no ".")
    if (err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY || err == ERROR_INVALID_NAME) {
        const std::wstring root = volumeRoot(dir);
        return root.empty() || GetFileAttributesW(root.c_str()) == INVALID_FILE_ATTRIBUTES;
    }
    return true;
}
#else
constexpr wchar_t kSep = L'/';

// Linux names are bytes: the walk keeps those that are valid UTF-8 (checked before they become wide strings), which
// the UTF-8 model can hold. A wide path from elsewhere (a folder picker, the settings) always can.
bool validUtf16(std::wstring_view) { return true; }
bool validName(const char* name) {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    if (!name) return false;
    const auto* p = reinterpret_cast<const unsigned char*>(name);
    while (*p) {
        const unsigned char c = *p;
        if (c < 0x80) { ++p; continue; }
        int extra = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0 && c >= 0xC2) { extra = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) { extra = 3; cp = c & 0x07; }
        else return false;
        for (int k = 1; k <= extra; ++k) {
            const unsigned char d = p[k];
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if ((extra == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
            (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF))) return false;
        p += extra + 1;
    }
    return true;
#else
    return g_utf8_validate(name, -1, nullptr) != FALSE;
#endif
}

// Last write time as FILETIME ticks (100 ns since 1601), what Entry::mtime holds on Windows: toTrack's "added" date
// and the index read the same on both systems.
uint64_t fileTimeOf(const struct stat& st) {
    const int64_t secs = static_cast<int64_t>(st.st_mtim.tv_sec) + 11'644'473'600LL;
    return secs < 0 ? 0 : static_cast<uint64_t>(secs) * 10'000'000ULL + static_cast<uint64_t>(st.st_mtim.tv_nsec) / 100;
}

bool isRegularFile(const std::wstring& path) {
    struct stat st;
    return ::stat(toUtf8(path).c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

// Listing `dir` failed with `err` (errno). true: it is only unreachable right now (a removable drive or network
// share not mounted, access denied, an I/O error) and its indexed tracks must be kept; false: it is really gone.
// A missing folder counts as unreachable when what is left of its path is a mount base (/media/<user>,
// /run/media/<user>, /mnt, a gvfs folder): its volume is not mounted.
bool unreachable(const std::wstring& dir, int err) {
    if (err != ENOENT && err != ENOTDIR) return true;
    std::string p = toUtf8(dir);
    struct stat st;
    while (!p.empty() && p != "/") {
        const size_t slash = p.find_last_of('/');
        p = slash == std::string::npos || slash == 0 ? std::string("/") : p.substr(0, slash);
        if (::stat(p.c_str(), &st) == 0) break;
    }
    const auto parentOf = [](const std::string& s) {
        const size_t slash = s.find_last_of('/');
        return slash == std::string::npos || slash == 0 ? std::string("/") : s.substr(0, slash);
    };
    return p == "/media" || p == "/mnt" || p == "/run/media" || parentOf(p) == "/media" || parentOf(p) == "/run/media" ||
           p.ends_with("/gvfs");
}

#endif

// Both arguments already through pathKey().
bool underLower(const std::wstring& path, const std::wstring& folder) {
    if (folder.empty() || path.size() < folder.size() || path.compare(0, folder.size(), folder) != 0) return false;
    return path.size() == folder.size() || folder.back() == kSep || path[folder.size()] == kSep;
}

// The picture extensions folder art may have, by preference (lower case, with the dot); -1 = not a picture.
int pictureRank(std::wstring_view lowerExt) {
    constexpr std::wstring_view kExts[] = {L".jpg", L".jpeg", L".png", L".webp", L".bmp"};
    for (size_t i = 0; i < std::size(kExts); ++i)
        if (lowerExt == kExts[i]) return static_cast<int>(i);
    return -1;
}

bool pictureName(std::wstring_view name) {
    const size_t dot = name.find_last_of(L'.');
    return dot != std::wstring_view::npos && name.size() - dot <= 5 && pictureRank(lower(name.substr(dot))) >= 0;
}

// Folder images next to the files (pickFolderArt), the folder listed once per directory and scan.
class FolderArt {
public:
    std::wstring find(const std::wstring& filePath) {
        const std::wstring dir = fs::path(filePath).parent_path().wstring();
        const std::wstring key = pathKey(dir);
        if (auto it = cache_.find(key); it != cache_.end()) return it->second;
        std::vector<FolderFile> files;
#ifdef _WIN32
        const std::wstring prefix = dir.empty() || dir.back() == L'\\' ? dir : dir + L'\\';
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileExW(openablePath(prefix + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                          nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                const DWORD a = fd.dwFileAttributes;
                if (!(a & FILE_ATTRIBUTE_DIRECTORY) && pictureName(fd.cFileName))
                    files.push_back({fd.cFileName, (a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0});
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        const std::wstring name = pickFolderArt(files);
        std::wstring found = name.empty() ? name : openablePath(prefix + name);   // long: ImageCache opens it as is
#else
        const std::wstring prefix = dir.empty() || dir.back() == L'/' ? dir : dir + L'/';
        if (DIR* d = ::opendir(toUtf8(dir).c_str())) {
            while (const dirent* de = ::readdir(d)) {
                const char* raw = de->d_name;
                if (raw[0] == '.' || !validName(raw)) continue;   // ".", "..", hidden, macOS "._" forks, unstorable
                std::wstring name = toWide(raw);
                if (!pictureName(name)) continue;
                const bool unsure = de->d_type == DT_LNK || de->d_type == DT_UNKNOWN;   // a link, or the file system won't say
                if (de->d_type != DT_REG && !(unsure && isRegularFile(prefix + name))) continue;
                files.push_back({std::move(name)});
            }
            ::closedir(d);
        }
        const std::wstring name = pickFolderArt(files);
        std::wstring found = name.empty() ? name : prefix + name;
#endif
        cache_.emplace(key, found);
        return found;
    }

private:
    std::unordered_map<std::wstring, std::wstring> cache_;
};

bool canceled(const ScanOptions& o) { return o.cancel && o.cancel->requested(); }

bool isOggFile(const std::wstring& path) {
    const std::wstring ext = lower(fs::path(path).extension().wstring());
    return ext == L".ogg" || ext == L".oga" || ext == L".opus";
}

// "A; B" values split, duplicates dropped (as the property store's multi-valued artists).
std::vector<std::string> splitValues(const std::vector<std::string>& raw) {
    std::vector<std::string> out;
    for (const auto& r : raw) {
        size_t start = 0;
        while (start <= r.size()) {
            const size_t semi = r.find(';', start);
            std::string part = trim(r.substr(start, semi == std::string::npos ? std::string::npos : semi - start));
            if (!part.empty() && std::find(out.begin(), out.end(), part) == out.end()) out.push_back(std::move(part));
            if (semi == std::string::npos) break;
            start = semi + 1;
        }
    }
    return out;
}

// Ogg Opus / Vorbis: no property handler in Windows, so the comments, duration and cover come from the built-in reader
// (TITLE, ARTIST..., ALBUMARTIST / ALBUM ARTIST, ALBUM, DISCNUMBER, TRACKNUMBER, DATE / YEAR, GENRE,
// METADATA_BLOCK_PICTURE).
bool readOggTags(Entry& e, bool withPicture, std::string& picture) {
    const auto info = audio::xiph::readOggFile(fs::path(openablePath(e.path)), withPicture);
    if (!info) return false;
    e.title = trim(info->tag("TITLE"));
    e.artists = splitValues(info->tagValues("ARTIST"));
    e.albumArtist = trim(info->tag("ALBUMARTIST"));
    if (e.albumArtist.empty()) e.albumArtist = trim(info->tag("ALBUM ARTIST"));
    e.album = trim(info->tag("ALBUM"));
    e.discNumber = std::min(999, leadingNumber(toWide(info->tag("DISCNUMBER"))));
    e.trackNumber = std::min(9999, leadingNumber(toWide(info->tag("TRACKNUMBER"))));
    std::string date = info->tag("DATE");
    if (date.empty()) date = info->tag("YEAR");
    e.year = std::min(9999, leadingNumber(toWide(date)));
    e.durationMs = static_cast<int>(std::min<int64_t>(info->durationMs, INT32_MAX));
    e.tagged = !e.title.empty();
    e.genres = genres::splitAll(info->tagValues("GENRE"));
    picture = info->picture;
    return true;
}

int64_t unixNow() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

#ifndef _WIN32
struct Probe {
    int durationMs = 0;
    std::string title, artist, albumArtist, album, genre, disc, track, date;
    std::string picture;
};

#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
bool probeFile(const std::string& file, bool withPicture, Probe& out) {
    mac::AudioProbe p;
    if (!mac::probeAudioFile(file, withPicture, p)) return false;
    out.durationMs = p.durationMs;
    out.title = std::move(p.title);
    out.artist = std::move(p.artist);
    out.albumArtist = std::move(p.albumArtist);
    out.album = std::move(p.album);
    out.genre = std::move(p.genre);
    out.disc = std::move(p.disc);
    out.track = std::move(p.track);
    out.date = std::move(p.date);
    out.picture = std::move(p.picture);
    return true;
}
#else
// What FFmpeg's demuxer knows of a file from its headers: the duration, and the tags / attached picture of formats our
// own reader doesn't parse (WAV LIST INFO, WMA, ADTS AAC ID3). find_stream_info (which reads frames) only runs when the
// headers give no duration (an MP3 without a Xing header: estimated from the bit rate).
bool probeFile(const std::string& file, bool withPicture, Probe& out) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, file.c_str(), nullptr, nullptr) < 0) return false;
    const auto streamMs = [&]() -> int64_t {
        int64_t best = 0;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* s = fmt->streams[i];
            if (s->duration > 0 && s->duration != AV_NOPTS_VALUE)
                best = std::max(best, av_rescale_q(s->duration, s->time_base, AVRational{1, 1000}));
        }
        return best;
    };
    int64_t ms = fmt->duration > 0 && fmt->duration != AV_NOPTS_VALUE ? fmt->duration / 1000 : streamMs();
    if (ms <= 0 && avformat_find_stream_info(fmt, nullptr) >= 0)
        ms = fmt->duration > 0 && fmt->duration != AV_NOPTS_VALUE ? fmt->duration / 1000 : streamMs();
    out.durationMs = static_cast<int>(std::clamp<int64_t>(ms, 0, INT32_MAX));
    const auto tag = [&](const char* key) -> std::string {
        if (const AVDictionaryEntry* e = av_dict_get(fmt->metadata, key, nullptr, 0); e && e->value) return trim(e->value);
        for (unsigned i = 0; i < fmt->nb_streams; ++i)   // some formats keep them on the audio stream
            if (const AVDictionaryEntry* e = av_dict_get(fmt->streams[i]->metadata, key, nullptr, 0); e && e->value)
                return trim(e->value);
        return {};
    };
    out.title = tag("title");
    out.artist = tag("artist");
    out.albumArtist = tag("album_artist");
    out.album = tag("album");
    out.genre = tag("genre");
    out.disc = tag("disc");
    out.track = tag("track");
    out.date = tag("date");
    if (out.date.empty()) out.date = tag("year");
    if (withPicture)
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* s = fmt->streams[i];
            if ((s->disposition & AV_DISPOSITION_ATTACHED_PIC) && s->attached_pic.data && s->attached_pic.size > 0) {
                out.picture.assign(reinterpret_cast<const char*>(s->attached_pic.data), static_cast<size_t>(s->attached_pic.size));
                break;
            }
        }
    avformat_close_input(&fmt);
    return true;
}
#endif
#endif

} // namespace

// ---------------------------------------------------------------------------------------------------

const std::vector<std::wstring>& audioExtensions() {
    static const std::vector<std::wstring> exts = [] {
        // Ogg Opus / Vorbis play and scan with the built-in decoders on every Windows.
        return std::vector<std::wstring>{L".mp3", L".m4a", L".aac", L".flac", L".wav", L".wma", L".ogg", L".oga", L".opus"};
    }();
    return exts;
}

bool isAudioFile(const std::wstring& path) {
    const std::wstring ext = lower(fs::path(path).extension().wstring());
    const auto& all = audioExtensions();
    return std::find(all.begin(), all.end(), ext) != all.end();
}

std::string trackIdFor(const std::wstring& path) {
    const std::string key = toUtf8(pathKey(path));
    return "local:" + hex64(fnv1a(key.data(), key.size()));
}

std::string fileUrl(const std::wstring& path) {
    std::string p = toUtf8(path);
#ifdef _WIN32
    std::replace(p.begin(), p.end(), '\\', '/');
    std::string out = "file:///";
#else
    std::string out = "file://";   // the path's own leading '/' follows: "file:///home/u/a%20b.jpg"
#endif
    static const char* hexd = "0123456789ABCDEF";
    for (unsigned char c : p) {
        if (isalnum(c) || c == '/' || c == ':' || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hexd[c >> 4];
            out += hexd[c & 15];
        }
    }
    return out;
}

std::wstring openablePath(const std::wstring& path) {
#ifndef _WIN32
    return path;   // no length limit to work around
#endif
    constexpr size_t kPlainLimit = 240;   // under MAX_PATH with room for "\*" / a file name
    if (path.size() < kPlainLimit || path.starts_with(L"\\\\?\\")) return path;
    if (path.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

std::wstring pickFolderArt(const std::vector<FolderFile>& files) {
    // Name ranks: cover, folder, front, album, portada, caratula / carátula, AlbumArt*, AlbumArt*Small.
    const auto nameRank = [](std::wstring_view stem) {
        constexpr std::wstring_view kNames[] = {L"cover", L"folder", L"front", L"album", L"portada", L"caratula"};
        for (size_t i = 0; i < std::size(kNames); ++i)
            if (stem == kNames[i]) return static_cast<int>(i);
        if (stem == L"carátula") return 5;
        if (stem.starts_with(L"albumart")) return stem.ends_with(L"small") ? 7 : 6;
        return -1;
    };
    const FolderFile* best = nullptr;
    int bestName = 0, bestExt = 0;
    const FolderFile* only = nullptr;
    int visible = 0;
    for (const auto& f : files) {
        if (f.name.empty() || f.name[0] == L'.') continue;
        const std::wstring low = lower(f.name);
        const size_t dot = low.find_last_of(L'.');
        if (dot == std::wstring::npos) continue;
        const int ext = pictureRank(std::wstring_view(low).substr(dot));
        if (ext < 0) continue;
        if (!f.hidden && ++visible == 1) only = &f;
        const int name = nameRank(std::wstring_view(low).substr(0, dot));
        if (name < 0) continue;
        // The same name twice (Linux: Cover.jpg and cover.jpg): the first in code-point order, whatever the listing's.
        if (!best || name < bestName || (name == bestName && (ext < bestExt || (ext == bestExt && f.name < best->name)))) {
            best = &f;
            bestName = name;
            bestExt = ext;
        }
    }
    if (best) return best->name;
    return visible == 1 ? only->name : std::wstring();
}

std::wstring normalizeFolder(const std::wstring& path) {
    if (path.empty() || !validUtf16(path)) return {};
    std::error_code ec;
    fs::path p = fs::absolute(fs::path(path), ec);
    if (ec) return {};
    std::wstring s = p.lexically_normal().wstring();
#ifdef _WIN32
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
#else
    while (s.size() > 1 && s.back() == L'/') s.pop_back();   // "/" itself stays
#endif
    return s;
}

bool isUnder(const std::wstring& path, const std::wstring& folder) { return underLower(pathKey(path), pathKey(folder)); }

bool walkedFrom(const std::wstring& parent, const std::wstring& child) {
    const std::wstring p = normalizeFolder(parent), c = normalizeFolder(child);
    if (p.empty() || c.empty() || !isUnder(c, p)) return false;
#ifndef _WIN32
    // Every level below `parent`, down to `child` itself, must be a folder the walk enters: a real folder (not a link
    // to one), not hidden ("." prefixed), a valid UTF-8 name.
    for (size_t pos = p.size(); pos < c.size();) {
        if (c[pos] == L'/') ++pos;
        const size_t next = c.find(L'/', pos);
        const std::wstring level = c.substr(0, next);
        const std::string bytes = toUtf8(level);
        struct stat st;
        if (::lstat(bytes.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        const std::string name = toUtf8(level.substr(pos));
        if (name.empty() || name.front() == '.' || !validName(name.c_str())) return false;
        if (next == std::wstring::npos) break;
        pos = next;
    }
    return true;
#else
    // Every level below `parent`, down to `child` itself, must be a folder the walk enters.
    for (size_t pos = p.size(); pos < c.size();) {
        if (c[pos] == L'\\') ++pos;
        const size_t next = c.find(L'\\', pos);
        const std::wstring level = c.substr(0, next);
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileExW(openablePath(level).c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE) return false;
        FindClose(h);
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || skipDir(fd.dwFileAttributes, fd.dwReserved0, fd.cFileName)) return false;
        if (next == std::wstring::npos) break;
        pos = next;
    }
    return true;
#endif
}

void ScanCancel::request() {
    flag_.store(true);
#ifdef _WIN32
    std::lock_guard lock(mutex_);
    for (void* t : threads_) CancelSynchronousIo(static_cast<HANDLE>(t));   // a stalled CreateFile / listing / read
#endif
    // Linux: the flag only (no way to interrupt a blocked read of a stalled network mount; it ends with the mount's
    // own timeout).
}

ScanCancel::ThreadScope::ThreadScope(ScanCancel* cancel) : cancel_(cancel) {
#ifdef _WIN32
    if (!cancel_) return;
    HANDLE h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    thread_ = h;
    std::lock_guard lock(cancel_->mutex_);
    cancel_->threads_.push_back(thread_);
#endif
}

ScanCancel::ThreadScope::~ThreadScope() {
    if (!thread_) return;
    {
        std::lock_guard lock(cancel_->mutex_);
        std::erase(cancel_->threads_, thread_);
    }
#ifdef _WIN32
    CloseHandle(static_cast<HANDLE>(thread_));
#endif
}

#ifndef _WIN32
bool readFile(Entry& e, const fs::path& coverDir, const ScanCancel* cancel) {
    const auto stop = [cancel] { return cancel && cancel->requested(); };
    // Access denied / vanished: skip.
    const std::string file = toUtf8(e.path);
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ::close(fd);
    if (stop()) return false;

    e.title.clear();
    e.artists.clear();
    e.albumArtist.clear();
    e.album.clear();
    e.discNumber = e.trackNumber = e.year = e.durationMs = 0;
    e.tagged = false;
    e.cover.clear();
    e.embeddedCover = false;
    e.genres.clear();
    e.genresRead = true;

    std::string picture;
    const bool ogg = isOggFile(e.path) && readOggTags(e, !coverDir.empty(), picture);
    if (!ogg) {
        // MP3 / FLAC / MP4: the tag editor's own reader (what it writes is what the library shows).
        bool tagged = false;
        if (audio::tags::writableExtension(fs::path(e.path))) {
            const auto r = audio::tags::read(fs::path(e.path));
            if (r.ok) {
                const auto& t = r.tags;
                e.title = trim(t.title);
                e.artists = splitValues({t.artist});
                e.albumArtist = trim(t.albumArtist);
                e.album = trim(t.album);
                e.discNumber = std::clamp(t.disc, 0, 999);
                e.trackNumber = std::clamp(t.track, 0, 9999);
                e.year = std::clamp(t.year, 0, 9999);
                e.genres = genres::splitAll({t.genre});   // ID3v1 codes become names
                if (!coverDir.empty() && t.cover) picture.assign(t.cover->data.begin(), t.cover->data.end());
                tagged = true;
            }
        }
        if (stop()) return false;
        // The duration (every format), the tags of the others (WAV, WMA, ADTS AAC).
        Probe p;
        if (probeFile(file, !tagged && !coverDir.empty(), p)) {
            e.durationMs = p.durationMs;
            if (!tagged) {
                e.title = p.title;
                e.artists = splitValues({p.artist});
                e.albumArtist = p.albumArtist;
                e.album = p.album;
                e.discNumber = std::min(999, leadingNumber(toWide(p.disc)));    // "2/2"
                e.trackNumber = std::min(9999, leadingNumber(toWide(p.track)));
                e.year = std::min(9999, leadingNumber(toWide(p.date)));
                e.genres = genres::splitAll({p.genre});
                picture = std::move(p.picture);
            }
        }
        e.tagged = !e.title.empty();
    }
    if (stop()) return false;
    if (!coverDir.empty()) {
        if (!imageExt(picture) && lower(fs::path(e.path).extension().wstring()) == L".mp3") picture = id3Picture(e.path);
        if (stop()) return false;
        e.cover = saveCover(picture, coverDir);
        e.embeddedCover = !e.cover.empty();
    }
    if (e.discNumber == 0) e.discNumber = discFromFolder(e.path);
    if (e.artists.empty() && !e.albumArtist.empty()) e.artists.push_back(e.albumArtist);
    fromFileName(e);
    return true;
}
#else
bool readFile(Entry& e, const fs::path& coverDir, const ScanCancel* cancel) {
    const auto stop = [cancel] { return cancel && cancel->requested(); };
    // Locked / access denied / vanished: skip. Opened for reading only, sharing everything.
    const std::wstring open = openablePath(e.path);
    const HANDLE h = CreateFileW(open.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    if (stop()) return false;

    e.title.clear();
    e.artists.clear();
    e.albumArtist.clear();
    e.album.clear();
    e.discNumber = e.trackNumber = e.year = e.durationMs = 0;
    e.tagged = false;
    e.cover.clear();
    e.embeddedCover = false;
    e.genres.clear();
    e.genresRead = true;

    ComPtr<IPropertyStore> ps;
    std::string picture;
    const bool ogg = isOggFile(e.path) && readOggTags(e, !coverDir.empty(), picture);
    HRESULT hr = E_FAIL;
    if (!ogg) {
        hr = SHGetPropertyStoreFromParsingName(e.path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&ps));
        if (FAILED(hr) && open != e.path) hr = SHGetPropertyStoreFromParsingName(open.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&ps));
    }
    if (SUCCEEDED(hr)) {
        e.title = propString(ps.Get(), PKEY_Title);
        e.artists = propStrings(ps.Get(), PKEY_Music_Artist);
        e.albumArtist = propString(ps.Get(), PKEY_Music_AlbumArtist);
        e.album = propString(ps.Get(), PKEY_Music_AlbumTitle);
        e.discNumber = static_cast<int>(std::min<uint64_t>(propUInt(ps.Get(), PKEY_Music_DiscNumber), 999));
        if (e.discNumber == 0) e.discNumber = leadingNumber(toWide(propString(ps.Get(), PKEY_Music_PartOfSet)));   // "2/2"
        e.trackNumber = static_cast<int>(std::min<uint64_t>(propUInt(ps.Get(), PKEY_Music_TrackNumber), 9999));
        e.year = static_cast<int>(std::min<uint64_t>(propUInt(ps.Get(), PKEY_Media_Year), 9999));
        e.durationMs = static_cast<int>(std::min<uint64_t>(propUInt(ps.Get(), PKEY_Media_Duration) / 10'000, INT32_MAX));
        e.tagged = !e.title.empty();
        e.genres = genres::splitAll(propStrings(ps.Get(), PKEY_Music_Genre));   // ID3v1 codes become names
        if (!coverDir.empty()) picture = thumbnailBytes(ps.Get());
    }
    if (stop()) return false;
    if (!coverDir.empty()) {
        if (!imageExt(picture) && _wcsicmp(fs::path(e.path).extension().c_str(), L".mp3") == 0) picture = id3Picture(open);
        if (stop()) return false;
        e.cover = saveCover(picture, coverDir);
        e.embeddedCover = !e.cover.empty();
    }
    if (e.discNumber == 0) e.discNumber = discFromFolder(e.path);
    if (e.artists.empty() && !e.albumArtist.empty()) e.artists.push_back(e.albumArtist);
    fromFileName(e);
    return true;
}
#endif

std::vector<Entry> scan(const ScanOptions& o, const std::vector<Entry>& previous, ScanStats* statsOut) {
    ScanStats stats;
    const auto started = std::chrono::steady_clock::now();
    const ScanCancel::ThreadScope cancelScope(o.cancel.get());   // cancel() interrupts this thread's blocking I/O
    const auto giveUp = [&]() -> std::vector<Entry> {
        stats.cancelled = true;
        if (statsOut) *statsOut = stats;
        return {};
    };

    // 1. Walk the folders (Win32 directly: attributes, size and mtime come with the listing).
    struct Found {
        std::wstring path;
        int64_t size;
        uint64_t mtime;
        bool carried;   // its folder couldn't be listed: the previous entry is kept as is
    };
    std::vector<Found> found;
    std::vector<std::wstring> unlisted;      // folders that couldn't be listed (completely or partly)
    std::unordered_set<std::wstring> seen;   // pathKey()s (nested / duplicate folders)
#ifndef _WIN32
    const FstabMounts fstab;
#endif
    for (const auto& folder : o.folders) {
        if (stats.capped || canceled(o)) break;
        const std::wstring root = normalizeFolder(folder);
        if (root.empty()) continue;
        std::vector<std::wstring> dirs{root};
#ifndef _WIN32
        // Linux: readdir + fstatat. Links to folders are not followed (loops), links to files are read like files;
        // "." names are hidden (folders and files, macOS "._" forks included); names that aren't UTF-8 are skipped.
        while (!dirs.empty() && !stats.capped && !canceled(o)) {
            const std::wstring dir = std::move(dirs.back());
            dirs.pop_back();
            const std::wstring prefix = dir.back() == L'/' ? dir : dir + L'/';
            if (fstab.offline(dir)) {
                unlisted.push_back(dir);
                if (dir == root) stats.missingRoots.push_back(root);
                ST_LOG_WARN("local", "{} is on a drive that isn't mounted: its indexed tracks are kept", toUtf8(dir));
                continue;
            }
            DIR* d = ::opendir(toUtf8(dir).c_str());
            if (!d) {
                const int err = errno;
                if (!canceled(o) && unreachable(dir, err)) {
                    unlisted.push_back(dir);
                    if (dir == root) stats.missingRoots.push_back(root);
                    ST_LOG_WARN("local", "can't list {} (error {}): its indexed tracks are kept", toUtf8(dir), err);
                }
                continue;
            }
            const int dfd = ::dirfd(d);
            bool stopped = false;   // left early on purpose (cap / cancel), not a listing error
            int err = 0;
            for (;;) {
                if (canceled(o)) {
                    stopped = true;
                    break;
                }
                errno = 0;
                const dirent* de = ::readdir(d);
                if (!de) {
                    err = errno;
                    break;
                }
                const char* name = de->d_name;
                if (name[0] == '.' || !validName(name)) continue;   // ".", "..", hidden, unstorable
                bool isDir = de->d_type == DT_DIR;
                struct stat st{};
                bool statted = false;
                if (de->d_type == DT_LNK || de->d_type == DT_UNKNOWN) {
                    struct stat ls;
                    if (::fstatat(dfd, name, &ls, AT_SYMLINK_NOFOLLOW) != 0) continue;   // vanished meanwhile
                    if (S_ISLNK(ls.st_mode)) {
                        if (::fstatat(dfd, name, &st, 0) != 0) continue;   // a dangling link
                        if (S_ISDIR(st.st_mode)) {
                            ST_LOG_DEBUG("local", "link not followed: {}{}", toUtf8(prefix), name);
                            continue;
                        }
                    } else {
                        st = ls;
                    }
                    statted = true;
                    isDir = S_ISDIR(st.st_mode);
                }
                if (isDir) {
                    dirs.push_back(prefix + toWide(name));
                    continue;
                }
                std::wstring path = prefix + toWide(name);
                if (!isAudioFile(path)) continue;
                if (!statted && ::fstatat(dfd, name, &st, 0) != 0) continue;
                if (!S_ISREG(st.st_mode)) continue;
                const int64_t size = static_cast<int64_t>(st.st_size);
                if (size <= 0 || size > kMaxFileBytes) continue;
                if (!seen.insert(pathKey(path)).second) continue;
                if (found.size() >= o.maxFiles) {
                    stats.capped = stopped = true;
                    break;
                }
                found.push_back({std::move(path), size, fileTimeOf(st), false});
            }
            ::closedir(d);
            if (!stopped && err != 0 && !canceled(o)) {   // the listing broke off (I/O error): keep the rest
                unlisted.push_back(dir);
                ST_LOG_WARN("local", "listing {} stopped early (error {}): its indexed tracks are kept", toUtf8(dir), err);
            }
        }
#else
        while (!dirs.empty() && !stats.capped && !canceled(o)) {
            const std::wstring dir = std::move(dirs.back());
            dirs.pop_back();
            const std::wstring prefix = dir.back() == L'\\' ? dir : dir + L'\\';
            WIN32_FIND_DATAW fd;
            const HANDLE h = FindFirstFileExW(openablePath(prefix + L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                              nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if (!canceled(o) && unreachable(dir, err)) {
                    unlisted.push_back(dir);
                    if (dir == root) stats.missingRoots.push_back(root);
                    ST_LOG_WARN("local", "can't list {} (error {}): its indexed tracks are kept", toUtf8(dir), err);
                }
                continue;
            }
            bool stopped = false;   // left early on purpose (cap / cancel), not a listing error
            do {
                if (canceled(o)) {
                    stopped = true;
                    break;
                }
                const std::wstring_view name = fd.cFileName;
                if (name == L"." || name == L"..") continue;
                const DWORD a = fd.dwFileAttributes;
                if (a & FILE_ATTRIBUTE_DIRECTORY) {
                    if (!skipDir(a, fd.dwReserved0, name)) dirs.push_back(prefix + std::wstring(name));
                    else if (a & FILE_ATTRIBUTE_REPARSE_POINT) ST_LOG_DEBUG("local", "link not followed: {}{}", toUtf8(prefix), toUtf8(name));
                    continue;
                }
                if (a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
                if (name.starts_with(L"._") || !validUtf16(name)) continue;   // macOS resource forks / unstorable names
                std::wstring path = prefix + std::wstring(name);
                if (!isAudioFile(path)) continue;
                // Cloud placeholders (OneDrive "online-only"): reading tags would download every file.
                if (a & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) {
                    ++stats.onlineOnly;
                    continue;
                }
                const int64_t size = (static_cast<int64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                if (size <= 0 || size > kMaxFileBytes) continue;
                if (!seen.insert(pathKey(path)).second) continue;
                if (found.size() >= o.maxFiles) {
                    stats.capped = stopped = true;
                    break;
                }
                const uint64_t mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
                found.push_back({std::move(path), size, mtime, false});
            } while (FindNextFileW(h, &fd));
            const DWORD err = stopped ? ERROR_NO_MORE_FILES : GetLastError();
            FindClose(h);
            if (err != ERROR_NO_MORE_FILES && !canceled(o)) {   // the listing broke off (network error): keep the rest
                unlisted.push_back(dir);
                ST_LOG_WARN("local", "listing {} stopped early (error {}): its indexed tracks are kept", toUtf8(dir), err);
            }
        }
#endif
    }
    if (stats.capped) ST_LOG_WARN("local", "more than {} audio files in the music folders: the rest is skipped", o.maxFiles);
    if (stats.onlineOnly > 0) ST_LOG_INFO("local", "{} online-only (cloud) files skipped", stats.onlineOnly);
    if (canceled(o)) return giveUp();

    // A folder that couldn't be listed is not empty: its indexed files stay as they were.
    if (!unlisted.empty()) {
        stats.incomplete = true;
        std::vector<std::wstring> lowered;
        for (const auto& u : unlisted) lowered.push_back(pathKey(u));
        for (const auto& e : previous) {
            const std::wstring key = pathKey(e.path);
            if (seen.contains(key) ||
                std::none_of(lowered.begin(), lowered.end(), [&](const std::wstring& u) { return underLower(key, u); }))
                continue;
            seen.insert(key);
            found.push_back({e.path, e.size, e.mtime, true});
            ++stats.carried;
        }
    }

    // 2. Unchanged files keep their index entry; the rest is read.
    std::unordered_map<std::wstring, const Entry*> prev;
    prev.reserve(previous.size());
    for (const auto& e : previous) prev.emplace(pathKey(e.path), &e);
    std::vector<Entry> entries(found.size());
    std::vector<size_t> todo;
    for (size_t i = 0; i < found.size(); ++i) {
        auto& e = entries[i];
        const auto it = prev.find(pathKey(found[i].path));
        std::error_code ec;
        if (found[i].carried && it != prev.end()) {
            e = *it->second;
            if (e.embeddedCover && !fs::exists(e.cover, ec)) {   // can't re-extract it now
                e.cover.clear();
                e.embeddedCover = false;
            }
        } else if (it != prev.end() && it->second->size == found[i].size && it->second->mtime == found[i].mtime &&
                   it->second->genresRead && (!it->second->embeddedCover || fs::exists(it->second->cover, ec))) {
            e = *it->second;
            e.path = found[i].path;
            ++stats.reused;
        } else {
            e.path = found[i].path;
            e.size = found[i].size;
            e.mtime = found[i].mtime;
            todo.push_back(i);
        }
    }
    stats.removed = static_cast<int>(std::count_if(previous.begin(), previous.end(), [&](const Entry& e) {
        return !seen.contains(pathKey(e.path));
    }));

    // 3. Read tags (+ covers) of new / changed files on a few threads.
    std::vector<char> ok(entries.size(), 1);
    if (!todo.empty()) {
        std::atomic<size_t> next{0};
        std::atomic<int> done{0};
        const int total = static_cast<int>(todo.size());
        if (o.progress) o.progress(0, total);
        auto reader = [&] {
#ifdef _WIN32
            ComScope com;
#endif
            const ScanCancel::ThreadScope scope(o.cancel.get());
            for (size_t k; (k = next.fetch_add(1)) < todo.size();) {
                if (canceled(o)) break;
                const size_t i = todo[k];
                try {
                    ok[i] = readFile(entries[i], o.coverDir, o.cancel.get()) ? 1 : 0;
                } catch (...) {
                    ok[i] = 0;
                }
                const int d = done.fetch_add(1) + 1;
                if (o.progress) o.progress(d, total);
            }
        };
        const int helpers = std::clamp(std::min(o.readThreads, total / 32 + 1), 1, 8) - 1;
        std::vector<std::jthread> threads;
        for (int t = 0; t < helpers; ++t) threads.emplace_back(reader);
        reader();
        threads.clear();   // joins
        if (canceled(o)) return giveUp();
        stats.read = total;
    }
    std::vector<Entry> out;
    out.reserve(entries.size());
    FolderArt folderArt;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!ok[i]) {
            ++stats.failed;
            ST_LOG_INFO("local", "unreadable, skipped: {}", toUtf8(entries[i].path));
            continue;
        }
        auto& e = entries[i];
        if (!e.embeddedCover && !found[i].carried) e.cover = folderArt.find(e.path);
        out.push_back(std::move(e));
    }
    stats.read -= std::min(stats.read, stats.failed);

    // 4. Artist (album artist first, so compilations stay together), album, disc, track, title.
    std::vector<Entry> sorted = std::move(out);
    sortLibrary(sorted);

    stats.files = static_cast<int>(sorted.size());
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    ST_LOG_INFO("local", "scan: {} files ({} unchanged, {} read, {} unreadable, {} removed, {} kept from unreachable folders) in {} ms",
                stats.files, stats.reused, stats.read, stats.failed, stats.removed, stats.carried, ms);
    if (statsOut) *statsOut = stats;
    return sorted;
}

void sortLibrary(std::vector<Entry>& entries) {
    struct Key {
        std::wstring artist, album, title;
    };
    std::vector<Key> keys(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        keys[i] = {toWide(!e.albumArtist.empty() ? e.albumArtist : e.artists.empty() ? std::string{} : e.artists[0]),
                   toWide(e.album), toWide(e.title)};
    }
    auto cmp = [](const std::wstring& a, const std::wstring& b) {
        if (a.empty() != b.empty()) return a.empty() ? 1 : -1;   // untagged last
#ifdef _WIN32
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, a.c_str(),
                               static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), nullptr, nullptr, 0) -
               CSTR_EQUAL;
#else
        return compareText(a, b, true);
#endif
    };
    std::vector<size_t> order(entries.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t x, size_t y) {
        if (int c = cmp(keys[x].artist, keys[y].artist)) return c < 0;
        if (int c = cmp(keys[x].album, keys[y].album)) return c < 0;
        const int dx = std::max(entries[x].discNumber, 1), dy = std::max(entries[y].discNumber, 1);   // untagged disc = disc 1
        if (dx != dy) return dx < dy;
        if (entries[x].trackNumber != entries[y].trackNumber) return entries[x].trackNumber < entries[y].trackNumber;
        if (int c = cmp(keys[x].title, keys[y].title)) return c < 0;
        return entries[x].path < entries[y].path;
    });
    std::vector<Entry> sorted;
    sorted.reserve(entries.size());
    for (size_t i : order) sorted.push_back(std::move(entries[i]));
    entries = std::move(sorted);
}

#ifndef _WIN32
bool fileInfo(const std::wstring& path, int64_t& size, uint64_t& mtime) {
    struct stat st;
    if (::stat(toUtf8(path).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    size = static_cast<int64_t>(st.st_size);
    mtime = fileTimeOf(st);
    return true;
}

namespace {
std::string withoutTrailingSlash(std::string s) {
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}
} // namespace

FstabMounts::FstabMounts(const char* fstab, const char* mounts) {
    std::unordered_set<std::string> mounted;
    if (FILE* m = ::setmntent(mounts, "r")) {
        while (const mntent* e = ::getmntent(m)) mounted.insert(withoutTrailingSlash(e->mnt_dir));
        ::endmntent(m);
    }
    if (FILE* m = ::setmntent(fstab, "r")) {
        while (const mntent* e = ::getmntent(m)) {
            std::string dir = withoutTrailingSlash(e->mnt_dir);
            if (dir.size() < 2 || dir[0] != '/') continue;   // "/" (always there), "none" / "swap"
            const bool on = mounted.contains(dir);
            points_.push_back({std::move(dir), on});
        }
        ::endmntent(m);
    }
    std::stable_sort(points_.begin(), points_.end(), [](const Point& a, const Point& b) { return a.dir.size() > b.dir.size(); });
}

bool FstabMounts::offline(const std::wstring& dir) const {
    if (points_.empty()) return false;
    const std::string p = toUtf8(dir);
    for (const auto& m : points_)
        if (p.starts_with(m.dir) && (p.size() == m.dir.size() || p[m.dir.size()] == '/')) return !m.mounted;
    return false;
}

bool isDirectory(const std::wstring& path) {
    struct stat st;
    return ::stat(toUtf8(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

bool refreshEntry(Entry& e, const fs::path& coverDir) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(openablePath(e.path).c_str(), GetFileExInfoStandard, &fa)) return false;
    e.size = (static_cast<int64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    e.mtime = (static_cast<uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
#else
    if (!fileInfo(e.path, e.size, e.mtime)) return false;
#endif
    if (!readFile(e, coverDir)) return false;
    if (!e.embeddedCover) e.cover = FolderArt().find(e.path);
    return true;
}

// ---- folder tree ----------------------------------------------------------------------------------------------

namespace {

int naturalCompare(std::wstring_view a, std::wstring_view b) {
#ifdef _WIN32
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE | SORT_DIGITSASNUMBERS, a.data(),
                           static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), nullptr, nullptr, 0) -
           CSTR_EQUAL;
#else
    return compareText(a, b, true);
#endif
}

// "C:\Music\Rock" -> "C:\Music"; "C:\Music" -> "C:\" (a drive root keeps its separator). Linux: "/home/u" -> "/home",
// "/home" -> "/".
std::wstring parentDir(const std::wstring& dir) {
    const size_t slash = dir.find_last_of(kSep);
    if (slash == std::wstring::npos) return {};
#ifdef _WIN32
    if (slash == 2 && dir[1] == L':') return dir.substr(0, 3);
#else
    if (slash == 0) return dir.size() > 1 ? std::wstring(L"/") : std::wstring();
#endif
    return dir.substr(0, slash);
}

std::wstring_view fileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(kSep);
    return slash == std::wstring::npos ? std::wstring_view(path) : std::wstring_view(path).substr(slash + 1);
}

} // namespace

int FolderTree::find(const std::wstring& path) const {
    std::wstring key = pathKey(path);
#ifdef _WIN32
    while (key.size() > 3 && key.back() == L'\\') key.pop_back();
#else
    while (key.size() > 1 && key.back() == L'/') key.pop_back();
#endif
    const auto it = index.find(key);
    return it == index.end() ? -1 : it->second;
}

std::vector<int> FolderTree::subtree(int node) const {
    std::vector<int> out;
    if (node < 0 || node >= static_cast<int>(nodes.size())) return out;
    out.reserve(static_cast<size_t>(nodes[static_cast<size_t>(node)].total));
    std::vector<int> stack{node};
    while (!stack.empty()) {
        const FolderNode& n = nodes[static_cast<size_t>(stack.back())];
        stack.pop_back();
        out.insert(out.end(), n.tracks.begin(), n.tracks.end());
        for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) stack.push_back(*it);   // first child next
    }
    return out;
}

FolderTree buildFolderTree(const std::vector<Entry>& entries, const std::vector<std::wstring>& rootsIn) {
    FolderTree t;
    struct Root {
        std::wstring path, low;
    };
    std::vector<Root> roots;
    for (const auto& r : rootsIn)
        if (std::wstring n = normalizeFolder(r); !n.empty()) roots.push_back({n, pathKey(n)});
    std::vector<size_t> deepest(roots.size());   // nested roots: the innermost one takes its files
    for (size_t i = 0; i < deepest.size(); ++i) deepest[i] = i;
    std::sort(deepest.begin(), deepest.end(), [&](size_t a, size_t b) { return roots[a].low.size() > roots[b].low.size(); });

    // The node of `dir` (lower-cased `low`) under `root`, creating it and its missing parents. A parent is always
    // created before its children, so children have higher indices.
    std::function<int(const std::wstring&, const std::wstring&, const Root&)> ensure;
    ensure = [&](const std::wstring& dir, const std::wstring& low, const Root& root) -> int {
        if (const auto it = t.index.find(low); it != t.index.end()) return it->second;
        FolderNode n;
        n.path = dir;
        if (low == root.low) {
            const std::wstring name = fs::path(dir).filename().wstring();
            n.name = name.empty() ? dir : name;
        } else {
            const std::wstring up = parentDir(dir);
            if (up.empty() || up.size() >= dir.size()) return -1;
            n.parent = ensure(up, pathKey(up), root);
            if (n.parent < 0) return -1;
            n.name = std::wstring(fileNameOf(dir));
        }
        const int id = static_cast<int>(t.nodes.size());
        if (n.parent >= 0) t.nodes[static_cast<size_t>(n.parent)].children.push_back(id);
        t.nodes.push_back(std::move(n));
        t.index.emplace(low, id);
        return id;
    };

    std::wstring lastLow;
    int lastNode = -1;
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const std::wstring dir = parentDir(entries[static_cast<size_t>(i)].path);
        if (dir.empty()) continue;
        std::wstring low = pathKey(dir);
        if (low != lastLow) {
            lastLow = low;
            lastNode = -1;
            if (const auto it = t.index.find(low); it != t.index.end()) {
                lastNode = it->second;
            } else {
                for (size_t r : deepest)
                    if (underLower(low, roots[r].low)) {
                        lastNode = ensure(dir, low, roots[r]);
                        break;
                    }
            }
        }
        if (lastNode >= 0) t.nodes[static_cast<size_t>(lastNode)].tracks.push_back(i);
    }
    for (const auto& r : roots)
        if (const auto it = t.index.find(r.low); it != t.index.end()) t.roots.push_back(it->second);

    // Order, then totals and covers bottom-up (children first: they have the higher indices).
    for (auto& n : t.nodes) {
        std::sort(n.children.begin(), n.children.end(), [&](int a, int b) {
            return naturalCompare(t.nodes[static_cast<size_t>(a)].name, t.nodes[static_cast<size_t>(b)].name) < 0;
        });
        std::sort(n.tracks.begin(), n.tracks.end(), [&](int a, int b) {
            const int c = naturalCompare(fileNameOf(entries[static_cast<size_t>(a)].path), fileNameOf(entries[static_cast<size_t>(b)].path));
            return c != 0 ? c < 0 : a < b;
        });
    }
    for (int i = static_cast<int>(t.nodes.size()) - 1; i >= 0; --i) {
        FolderNode& n = t.nodes[static_cast<size_t>(i)];
        n.total += static_cast<int>(n.tracks.size());
        for (int k : n.tracks) n.totalMs += entries[static_cast<size_t>(k)].durationMs;
        for (int k : n.tracks)
            if (!entries[static_cast<size_t>(k)].cover.empty()) {
                n.cover = k;
                break;
            }
        for (int c : n.children) {
            const FolderNode& child = t.nodes[static_cast<size_t>(c)];
            n.total += child.total;
            n.totalMs += child.totalMs;
            if (n.cover < 0 && child.cover >= 0) n.cover = child.cover;
        }
    }
    return t;
}

catalog::Track toTrack(const Entry& e) {
    catalog::Track t;
    t.id = trackIdFor(e.path);
    t.name = e.title;
    for (const auto& a : e.artists) t.artists.push_back({{}, a});   // no ids: local artists open nothing online
    t.album.name = e.album;
    if (!e.cover.empty()) t.album.images.push_back({fileUrl(e.cover), 0, 0});
    t.durationMs = e.durationMs;
    t.trackNumber = e.trackNumber;
    // FILETIME (100 ns since 1601) -> unix seconds: the file's date stands in for "added".
    if (e.mtime > 116444736000000000ULL) t.addedAt = static_cast<int64_t>((e.mtime - 116444736000000000ULL) / 10'000'000ULL);
    return t;
}

// ---- index ------------------------------------------------------------------------------------------
// {"version":2,"scannedAt":<unix>,"folders":[...],"capped":false,"files":[[path,size,mtime,title,[artists],albumArtist,
//  album,disc,track,year,durMs,tagged,cover,embeddedCover,[genres]], ...]} (arrays keep a large library's index small to
// parse). Version 1 (no disc column) is not read: every file is read once again and gets its disc number. A row without
// the genres column (written before genres were read) loads with genresRead = false: the next scan reads that file again.

std::vector<Entry> loadIndex(const fs::path& file, IndexMeta* meta) {
    std::vector<Entry> out;
    std::ifstream f(file, std::ios::binary);
    if (!f) return out;
    const json j = json::parse(f, nullptr, false);
    if (!j.is_object() || j.value("version", 0) != 2) return out;
    if (meta) {
        meta->scannedAt = j.value("scannedAt", int64_t{0});
        meta->capped = j.value("capped", false);
        meta->folders.clear();
        for (const auto& fo : j.value("folders", json::array()))
            if (fo.is_string()) meta->folders.push_back(toWide(fo.get<std::string>()));
    }
    const auto files = j.find("files");
    if (files == j.end() || !files->is_array()) return out;
    out.reserve(files->size());
    for (const auto& a : *files) {
        if (!a.is_array() || a.size() < 14 || !a[0].is_string()) continue;
        try {
            Entry e;
            e.path = toWide(a[0].get<std::string>());
            e.size = a[1].get<int64_t>();
            e.mtime = a[2].get<uint64_t>();
            e.title = a[3].get<std::string>();
            for (const auto& ar : a[4])
                if (ar.is_string()) e.artists.push_back(ar.get<std::string>());
            e.albumArtist = a[5].get<std::string>();
            e.album = a[6].get<std::string>();
            e.discNumber = a[7].get<int>();
            e.trackNumber = a[8].get<int>();
            e.year = a[9].get<int>();
            e.durationMs = a[10].get<int>();
            e.tagged = a[11].get<bool>();
            e.cover = toWide(a[12].get<std::string>());
            e.embeddedCover = a[13].get<bool>();
            e.genresRead = a.size() > 14 && a[14].is_array();
            if (e.genresRead)
                for (const auto& g : a[14])
                    if (g.is_string()) e.genres.push_back(g.get<std::string>());
            if (!e.path.empty()) out.push_back(std::move(e));
        } catch (const json::exception&) {
            // a malformed row: dropped (re-read by the next scan)
        }
    }
    return out;
}

bool saveIndex(const fs::path& file, const std::vector<Entry>& entries, const IndexMeta& meta) {
    json files = json::array();
    for (const auto& e : entries)
        files.push_back(json::array({toUtf8(e.path), e.size, e.mtime, e.title, e.artists, e.albumArtist, e.album, e.discNumber,
                                     e.trackNumber, e.year, e.durationMs, e.tagged, toUtf8(e.cover), e.embeddedCover,
                                     e.genres}));
    json folders = json::array();
    for (const auto& fo : meta.folders) folders.push_back(toUtf8(fo));
    const json j = {{"version", 2},
                    {"scannedAt", meta.scannedAt},
                    {"folders", std::move(folders)},
                    {"capped", meta.capped},
                    {"files", std::move(files)}};
    // core/SafeFile: flushed + renamed, one save of the file at a time (a scan and a tag edit may save at once). No
    // .old copy: a lost index is read again from the folders.
    return safefile::write(file, j.dump(-1, ' ', false, json::error_handler_t::replace), {.keepOld = false});
}

int pruneCovers(const fs::path& coverDir, const std::vector<Entry>& entries) {
    std::unordered_set<std::wstring> used;
    for (const auto& e : entries)
        if (e.embeddedCover) used.insert(pathKey(e.cover));
    int removed = 0;
    std::error_code ec;
    for (const auto& de : fs::directory_iterator(coverDir, ec)) {
        if (!de.is_regular_file(ec) || used.contains(pathKey(de.path().wstring()))) continue;
        if (fs::remove(de.path(), ec)) ++removed;
    }
    return removed;
}

} // namespace local

// ===================================================================================================
// LocalLibrary (UI thread)

namespace {

fs::path indexFile() { return paths::appData() / L"local-library.json"; }
fs::path coverDir() { return paths::cacheDir() / L"local-covers"; }

} // namespace

struct LocalLibrary::Snapshot {
    std::shared_ptr<const std::vector<local::Entry>> entries;
    std::vector<catalog::Track> tracks;
    std::unordered_map<std::string, size_t> positions;
    int64_t totalMs = 0;
    local::IndexMeta meta;       // of the index / of the scan that produced it
    local::ScanStats stats;
    bool changed = true;
};

namespace {

// `before` (optional): the snapshot being replaced, to tell whether anything changed.
std::shared_ptr<LocalLibrary::Snapshot> makeSnapshot(std::vector<local::Entry> entries, const std::vector<local::Entry>* before) {
    auto s = std::make_shared<LocalLibrary::Snapshot>();
    if (before && before->size() == entries.size()) {
        s->changed = false;
        for (size_t i = 0; i < entries.size() && !s->changed; ++i) {
            const auto &a = entries[i], &b = (*before)[i];
            s->changed = a.path != b.path || a.size != b.size || a.mtime != b.mtime || a.cover != b.cover;
        }
    }
    s->tracks.reserve(entries.size());
    s->positions.reserve(entries.size());
    for (const auto& e : entries) {
        s->tracks.push_back(local::toTrack(e));
        s->positions.emplace(s->tracks.back().id, s->tracks.size() - 1);
        s->totalMs += e.durationMs;
    }
    s->entries = std::make_shared<const std::vector<local::Entry>>(std::move(entries));
    return s;
}

std::vector<std::wstring> listedFolders() {
    std::vector<std::wstring> out;
    for (const auto& f : Settings::get().localFolders) out.push_back(toWide(f));
    return out;
}

bool sameFolder(const std::wstring& a, const std::wstring& b) { return local::isUnder(a, b) && local::isUnder(b, a); }

} // namespace

LocalLibrary& LocalLibrary::get() {
    static LocalLibrary instance;
    return instance;
}

void LocalLibrary::notify() {
    std::erase_if(listeners_, [](const auto& l) { return l.first.expired(); });
    auto snapshot = listeners_;
    for (auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
}

void LocalLibrary::apply(std::shared_ptr<Snapshot> s) {
    // Only what the folders listed NOW cover: an index or a scan from before a folder was removed must not bring its
    // tracks back.
    std::vector<std::wstring> roots;
    for (const auto& f : listedFolders()) roots.push_back(local::pathKey(f));
    const auto listed = [&](const local::Entry& e) {
        const std::wstring p = local::pathKey(e.path);
        return std::any_of(roots.begin(), roots.end(), [&](const std::wstring& r) { return local::underLower(p, r); });
    };
    if (!std::all_of(s->entries->begin(), s->entries->end(), listed)) {
        std::vector<local::Entry> keep;
        std::copy_if(s->entries->begin(), s->entries->end(), std::back_inserter(keep), listed);
        s = makeSnapshot(std::move(keep), entries_.get());
    }
    if (!s->changed) return;
    entries_ = s->entries;
    tracks_ = std::move(s->tracks);
    positions_ = std::move(s->positions);
    totalMs_ = s->totalMs;
    ++generation_;
}

void LocalLibrary::start() {
    if (started_) return;
    started_ = true;
    const fs::path file = indexFile();
    async(
        Priority::Normal, life_.ref(),
        [file] {
            local::IndexMeta meta;
            auto s = makeSnapshot(local::loadIndex(file, &meta), nullptr);
            s->meta = std::move(meta);
            return s;
        },
        [this](Result<std::shared_ptr<Snapshot>> r) {
            loaded_ = true;
            if (r) {
                const auto& meta = (*r)->meta;
                lastScanAt_ = meta.scannedAt;
                indexCapped_ = meta.capped;
                if (meta.scannedAt > 0 && scannedFolders_.empty()) scannedFolders_ = meta.folders;
                apply(*r);
                ST_LOG_INFO("local", "index: {} tracks", tracks_.size());
            }
            // A little after launch: pick up what changed on disk while the app was closed.
            if (!Settings::get().localFolders.empty() || !tracks_.empty()) startupScanDue_ = static_cast<int64_t>(GetTickCount64()) + 4000;
            if (rescanQueued_) {
                rescanQueued_ = false;
                startScan();
            }
            notify();
        });
}

void LocalLibrary::tick() {
    if (startupScanDue_ > 0 && static_cast<int64_t>(GetTickCount64()) >= startupScanDue_) {
        startupScanDue_ = 0;
        rescan();
    }
}

void LocalLibrary::rescan() {
    if (!loaded_ || scanning_) {
        rescanQueued_ = true;   // after the index loads / the running scan
        return;
    }
    startScan();
}

void LocalLibrary::cancel() {
    rescanQueued_ = false;
    startupScanDue_ = 0;
    if (cancel_) cancel_->request();
}

void LocalLibrary::startScan() {
    scanning_ = true;
    startupScanDue_ = 0;
    scanDone_ = scanTotal_ = 0;
    cancel_ = std::make_shared<local::ScanCancel>();

    local::ScanOptions o;
    for (const auto& f : listedFolders())
        if (std::wstring n = local::normalizeFolder(f); !n.empty()) o.folders.push_back(std::move(n));
    o.coverDir = coverDir();
    o.cancel = cancel_;
    // Progress: at most ~8 UI updates per second (plus the last one).
    auto lastPost = std::make_shared<std::atomic<uint64_t>>(0);
    o.progress = [this, ref = life_.ref(), lastPost](int done, int total) {
        const uint64_t now = GetTickCount64();
        if (done > 0 && done < total && now - lastPost->load() < 120) return;
        lastPost->store(now);
        Dispatcher::post([this, ref, done, total] {
            if (ref.expired() || !scanning_) return;
            scanDone_ = done;
            scanTotal_ = total;
            notify();
        });
    };
    const auto before = entries_;
    const fs::path file = indexFile();
    async(
        Priority::Low, life_.ref(),
        [o, before, file] {
            local::ScanStats st;
            auto entries = local::scan(o, *before, &st);
            if (st.cancelled) {
                auto s = std::make_shared<Snapshot>();
                s->stats = st;
                return s;
            }
            const local::IndexMeta meta{local::unixNow(), o.folders, st.capped};
            if (!local::saveIndex(file, entries, meta)) ST_LOG_WARN("local", "could not write {}", toUtf8(file.wstring()));
            // Covers of files the scan didn't see (capped / a folder that couldn't be listed) may still be in use.
            if (!st.capped && !st.incomplete) local::pruneCovers(o.coverDir, entries);
            auto s = makeSnapshot(std::move(entries), before.get());
            s->stats = st;
            s->meta = meta;
            return s;
        },
        [this](Result<std::shared_ptr<Snapshot>> r) {
            scanning_ = false;
            cancel_.reset();
            if (!r) {
                ST_LOG_WARN("local", "scan failed: {}", r.errorMessage());
            } else if (!(*r)->stats.cancelled) {
                stats_ = (*r)->stats;
                scanned_ = true;
                lastScanAt_ = (*r)->meta.scannedAt;
                scannedFolders_ = (*r)->meta.folders;
                apply(*r);
            }
            if (editedDuringScan_) {   // it may have read a file before its tags were rewritten
                editedDuringScan_ = false;
                rescanQueued_ = true;
            }
            if (rescanQueued_) {
                rescanQueued_ = false;
                startScan();   // notifies below with scanning_ = true again
            }
            notify();
        });
    notify();
}

std::wstring LocalLibrary::pathFor(const std::string& trackId) const {
    const local::Entry* e = entry(trackId);
    return e ? local::openablePath(e->path) : std::wstring{};
}

const local::Entry* LocalLibrary::entry(const std::string& trackId) const {
    const auto it = positions_.find(trackId);
    return it == positions_.end() || it->second >= entries_->size() ? nullptr : &(*entries_)[it->second];
}

fs::path LocalLibrary::coverFolder() { return coverDir(); }

std::shared_ptr<const local::FolderTree> LocalLibrary::folderTree() {
    if (folderTreeReady()) return tree_;
    if (treeBuilding_ != generation_ + 1) {
        treeBuilding_ = generation_ + 1;
        const uint64_t gen = generation_;
        async(
            Priority::Normal, life_.ref(),
            [entries = entries_, roots = listedFolders(), gen] {
                const auto started = std::chrono::steady_clock::now();
                auto tree = std::make_shared<local::FolderTree>(local::buildFolderTree(*entries, roots));
                tree->generation = gen;
                ST_LOG_INFO("local", "folder tree: {} folders for {} tracks in {} ms", tree->nodes.size(), entries->size(),
                            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
                return std::shared_ptr<const local::FolderTree>(std::move(tree));
            },
            [this, gen](Result<std::shared_ptr<const local::FolderTree>> r) {
                if (treeBuilding_ == gen + 1) treeBuilding_ = 0;
                if (!r || gen != generation_) return;   // the library changed meanwhile: the next request builds again
                tree_ = *r;
                notify();
            });
    }
    return nullptr;
}

void LocalLibrary::updateEntries(std::vector<local::Entry> fresh) {
    if (fresh.empty()) return;
    std::unordered_map<std::wstring, const local::Entry*> byPath;
    for (const auto& e : fresh) byPath.emplace(local::pathKey(e.path), &e);
    std::vector<local::Entry> next = *entries_;
    size_t changed = 0;
    for (auto& e : next) {
        const auto it = byPath.find(local::pathKey(e.path));
        if (it == byPath.end()) continue;
        const std::wstring path = e.path;   // the library's spelling (ids and the index use it)
        e = *it->second;
        e.path = path;
        ++changed;
    }
    if (changed == 0) return;
    local::sortLibrary(next);
    apply(makeSnapshot(std::move(next), nullptr));
    if (scanning_) editedDuringScan_ = true;
    ST_LOG_INFO("local", "{} entries updated after a tag edit", changed);
    saveIndexSoon();
    notify();
}

// The index as it is now, on a worker; one save at a time (a save asked for meanwhile follows).
void LocalLibrary::saveIndexSoon() {
    if (saving_) {
        saveAgain_ = true;
        return;
    }
    saving_ = true;
    const local::IndexMeta meta{lastScanAt_, scannedFolders_, capped()};
    async(
        Priority::Low, life_.ref(), [entries = entries_, meta, file = indexFile()] { return local::saveIndex(file, *entries, meta); },
        [this](Result<bool> r) {
            saving_ = false;
            if (!r || !*r) ST_LOG_WARN("local", "could not write {}", toUtf8(indexFile().wstring()));
            if (saveAgain_) {
                saveAgain_ = false;
                saveIndexSoon();
            }
        });
}

int LocalLibrary::countUnder(const std::wstring& folder) const {
    const std::wstring f = local::pathKey(folder);
    return static_cast<int>(std::count_if(entries_->begin(), entries_->end(),
                                          [&](const local::Entry& e) { return local::underLower(local::pathKey(e.path), f); }));
}

bool LocalLibrary::scannedFolder(const std::wstring& folder) const {
    return std::any_of(scannedFolders_.begin(), scannedFolders_.end(), [&](const std::wstring& s) { return local::isUnder(folder, s); });
}

bool LocalLibrary::folderUnavailable(const std::wstring& folder) const {
    return std::any_of(stats_.missingRoots.begin(), stats_.missingRoots.end(), [&](const std::wstring& m) { return sameFolder(m, folder); });
}

bool LocalLibrary::addFolder(const std::wstring& path) {
    const std::wstring n = local::normalizeFolder(path);
    if (n.empty()) return false;
    auto& folders = Settings::get().localFolders;
    for (const auto& f : folders) {
        const std::wstring w = toWide(f);
        if (sameFolder(n, w) || local::walkedFrom(w, n)) return false;   // a listed folder's scan already covers it
    }
    // Listed folders the new one walks into are covered by it now (a junction / hidden one inside stays listed).
    std::erase_if(folders, [&](const std::string& f) { return local::walkedFrom(n, toWide(f)); });
    folders.push_back(toUtf8(n));
    Settings::get().markDirty();
    ST_LOG_INFO("local", "folder added ({} total)", folders.size());
    rescan();
    notify();
    return true;
}

void LocalLibrary::removeFolder(const std::wstring& path) {
    // A running scan may be reading that folder: stop it (a cancelled scan is neither saved nor applied) and scan
    // the remaining folders again.
    if (scanning_ && cancel_) cancel_->request();
    const std::wstring n = local::normalizeFolder(path);
    auto& folders = Settings::get().localFolders;
    std::erase_if(folders, [&](const std::string& f) { return sameFolder(toWide(f), n); });
    Settings::get().markDirty();
    // Its tracks leave right away, unless another listed folder still scans them: one it is walked from, or a
    // listed folder inside it (the rescan confirms it and rewrites the index).
    bool coveredByOther = false;
    std::vector<std::wstring> inner;
    for (const auto& f : listedFolders()) {
        if (local::walkedFrom(f, n)) coveredByOther = true;
        else if (local::isUnder(f, n)) inner.push_back(local::pathKey(f));
    }
    if (!coveredByOther) {
        const std::wstring removed = local::pathKey(n);
        std::vector<local::Entry> keep;
        for (const auto& e : *entries_) {
            const std::wstring p = local::pathKey(e.path);
            if (!local::underLower(p, removed) ||
                std::any_of(inner.begin(), inner.end(), [&](const std::wstring& i) { return local::underLower(p, i); }))
                keep.push_back(e);
        }
        if (keep.size() != entries_->size()) apply(makeSnapshot(std::move(keep), nullptr));
    }
    rescan();
    notify();
}

} // namespace st::app
