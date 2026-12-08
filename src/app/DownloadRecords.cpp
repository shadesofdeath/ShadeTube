#include "app/DownloadRecords.h"

#include "app/CatalogJson.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#include <algorithm>

namespace st::app::dlrec {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

#ifdef _WIN32
bool isHigh(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }
bool isLow(wchar_t c) { return c >= 0xDC00 && c <= 0xDFFF; }

bool hasUnpaired(std::wstring_view s) {
    for (size_t i = 0; i < s.size(); ++i) {
        if (isHigh(s[i]) && i + 1 < s.size() && isLow(s[i + 1])) {
            ++i;
            continue;
        }
        if (isHigh(s[i]) || isLow(s[i])) return true;
    }
    return false;
}

std::wstring withoutUnpaired(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (isHigh(s[i]) && i + 1 < s.size() && isLow(s[i + 1])) {
            out += s[i];
            out += s[++i];
        } else if (!isHigh(s[i]) && !isLow(s[i])) {
            out += s[i];
        }
    }
    return out;
}

// Windows compares file names case-insensitively (ordinal, upper-cased).
bool samePath(std::wstring_view a, std::wstring_view b) {
    return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool present(const fs::path& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
#else
// Linux file systems tell names apart by case.
bool samePath(std::wstring_view a, std::wstring_view b) { return a == b; }

bool present(const fs::path& p) {
    struct stat st{};
    return ::lstat(p.c_str(), &st) == 0;
}

// The length of the well-formed UTF-8 sequence at s[i] (RFC 3629: no overlong forms, no surrogates), 0 if none is.
size_t sequenceAt(std::string_view s, size_t i) {
    const auto at = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
    const unsigned char c = at(i);
    if (c < 0x80) return 1;
    size_t n = 0;
    unsigned char lo = 0x80, hi = 0xBF;   // the second byte's range
    if (c >= 0xC2 && c <= 0xDF) n = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        n = 3;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        n = 4;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;
    } else {
        return 0;
    }
    if (i + n > s.size() || at(i + 1) < lo || at(i + 1) > hi) return 0;
    for (size_t k = 2; k < n; ++k)
        if (at(i + k) < 0x80 || at(i + k) > 0xBF) return 0;
    return n;
}

// A name that isn't valid UTF-8 (another tool wrote it, or a Windows name cut inside an emoji on a shared drive).
bool notUtf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const size_t n = sequenceAt(s, i);
        if (n == 0) return true;
        i += n;
    }
    return false;
}

std::string withoutInvalid(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (const size_t n = sequenceAt(s, i); n > 0) {
            out.append(s.substr(i, n));
            i += n;
        } else {
            ++i;
        }
    }
    return out;
}
#endif

} // namespace

json toJson(const std::vector<DownloadItem>& items, const std::vector<Collection>& collections) {
    json list = json::array();
    for (const auto& d : items) {
        const bool queued = d.state == DlState::Queued || d.state == DlState::Downloading;
        if (queued && d.synced) continue;   // the sync queues its songs again
        json e = {{"t", app::toJson(d.track)},
                  {"s", queued ? "queued" : d.state == DlState::Failed ? "failed" : "done"},
                  {"f", queued ? std::string{} : d.filePath},
                  {"z", queued ? int64_t{0} : d.sizeBytes},
                  {"at", d.addedAt},
                  {"e", queued ? std::string{} : d.error}};
        if (!queued && d.cutSegments > 0) {
            e["cs"] = d.cutSegments;
            e["cm"] = d.cutMs;
        }
        if (!queued && !d.videoId.empty()) e["v"] = d.videoId;
        if (!queued && !d.sponsorJson.empty()) {
            e["sk"] = d.sponsorKey;
            e["sj"] = d.sponsorJson;
        }
        if (d.synced) e["sy"] = true;
        list.push_back(std::move(e));
    }
    json cols = json::array();
    for (const auto& c : collections) cols.push_back({{"id", c.id}, {"n", c.name}, {"at", c.createdAt}, {"tracks", c.trackIds}});
    json j;
    j["version"] = 1;
    j["items"] = std::move(list);
    j["collections"] = std::move(cols);
    return j;
}

Records fromJson(const json& j) {
    Records r;
    if (!j.is_object()) return r;
    const auto str = [](const json& o, const char* key) {
        const auto it = o.find(key);
        return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    const auto num = [](const json& o, const char* key) {
        const auto it = o.find(key);
        return it != o.end() && it->is_number() ? it->get<int64_t>() : int64_t{0};
    };
    if (const auto items = j.find("items"); items != j.end() && items->is_array()) {
        for (const auto& e : *items) {
            if (!e.is_object()) continue;
            DownloadItem d;
            try {
                d.track = trackFromJson(e.value("t", json::object()));
            } catch (const std::exception&) {
                continue;
            }
            if (d.track.id.empty()) continue;
            const std::string st = e.contains("s") ? str(e, "s") : std::string("done");
            if (st == "done") d.state = DlState::Done;
            else if (st == "failed") d.state = DlState::Failed;
            else if (st == "queued") d.state = DlState::Queued;   // a quit / crash before it was downloaded
            else continue;
            d.filePath = str(e, "f");
            d.sizeBytes = std::max<int64_t>(0, num(e, "z"));
            d.addedAt = num(e, "at");
            d.error = str(e, "e");
            d.cutSegments = static_cast<int>(std::clamp<int64_t>(num(e, "cs"), 0, 1 << 20));   // absent in older files
            d.cutMs = std::max<int64_t>(0, num(e, "cm"));
            d.videoId = str(e, "v");
            d.sponsorKey = str(e, "sk");
            d.sponsorJson = str(e, "sj");
            if (const auto sy = e.find("sy"); sy != e.end() && sy->is_boolean()) d.synced = sy->get<bool>();
            if (d.state == DlState::Queued) {
                if (d.synced) continue;   // not written; an older or edited file: the sync queues it again
                d.filePath.clear();
            }
            if (d.state == DlState::Done) d.progress = 1.f;
            if (std::any_of(r.items.begin(), r.items.end(), [&](const DownloadItem& x) { return x.track.id == d.track.id; }))
                continue;
            r.items.push_back(std::move(d));
        }
    }
    if (const auto cols = j.find("collections"); cols != j.end() && cols->is_array()) {
        for (const auto& e : *cols) {
            if (!e.is_object()) continue;
            Collection c;
            c.id = str(e, "id");
            c.name = str(e, "n");
            c.createdAt = num(e, "at");
            if (c.id.empty()) continue;
            if (const auto tracks = e.find("tracks"); tracks != e.end() && tracks->is_array())
                for (const auto& tid : *tracks)
                    if (tid.is_string()) c.trackIds.push_back(tid.get<std::string>());
            r.collections.push_back(std::move(c));
        }
    }
    return r;
}

bool fileShared(const std::vector<DownloadItem>& items, const std::string& path, const std::string& exceptId) {
    if (path.empty()) return false;
    const std::wstring w = toWide(path);
    return std::any_of(items.begin(), items.end(), [&](const DownloadItem& d) {
        return d.track.id != exceptId && !d.filePath.empty() && samePath(toWide(d.filePath), w);
    });
}

const DownloadItem* doneWithFile(const std::vector<DownloadItem>& items, const std::wstring& path, const std::string& exceptId) {
    for (const auto& d : items)
        if (d.state == DlState::Done && d.track.id != exceptId && !d.filePath.empty() && samePath(toWide(d.filePath), path))
            return &d;
    return nullptr;
}

std::optional<fs::path> findLossyPath(const std::string& utf8Path) {
#ifndef _WIN32
    // Linux: names are bytes. A record that holds a name not valid as UTF-8 the way it reads back (U+FFFD for each bad
    // sequence) names no file; the entry that reads back as it is the one.
    const fs::path stored(utf8Path);
    if (utf8Path.find("\xEF\xBF\xBD") == std::string::npos || !stored.is_absolute() || present(stored)) return std::nullopt;
    fs::path at = stored.root_path();
    for (const auto& part : stored.relative_path()) {
        const std::string& name = part.native();
        if (name.empty()) continue;
        if (present(at / part)) {
            at /= part;
            continue;
        }
        if (name.find("\xEF\xBF\xBD") == std::string::npos) return std::nullopt;
        DIR* dir = ::opendir(at.c_str());
        if (!dir) return std::nullopt;
        bool found = false;
        while (const dirent* e = ::readdir(dir)) {
            const std::string_view entry = e->d_name;
            if (entry == "." || entry == "..") continue;
            if (notUtf8(entry) && toUtf8(toWide(entry)) == name) {
                at /= std::string(entry);
                found = true;
                break;
            }
        }
        ::closedir(dir);
        if (!found) return std::nullopt;
    }
    return at;
#else
    const fs::path stored(toWide(utf8Path));
    if (utf8Path.find("\xEF\xBF\xBD") == std::string::npos || !stored.is_absolute() || present(stored)) return std::nullopt;
    fs::path at = stored.root_path();
    for (const auto& part : stored.relative_path()) {
        const std::wstring name = part.wstring();
        if (name.empty()) continue;
        if (present(at / name)) {
            at /= name;
            continue;
        }
        if (name.find(L'�') == std::wstring::npos) return std::nullopt;
        // The entry whose name reads back (UTF-16 -> UTF-8, half pairs as U+FFFD) as the stored one.
        const std::string want = toUtf8(name);
        bool found = false;
        WIN32_FIND_DATAW fd{};
        const HANDLE h = FindFirstFileExW((at / L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
        if (h == INVALID_HANDLE_VALUE) return std::nullopt;
        do {
            const std::wstring entry = fd.cFileName;
            if (entry == L"." || entry == L"..") continue;
            if (hasUnpaired(entry) && toUtf8(entry) == want) {
                at /= entry;
                found = true;
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (!found) return std::nullopt;
    }
    return at;
#endif
}

fs::path cleanedPath(const fs::path& actual) {
    fs::path out = actual.root_path();
    const fs::path rel = actual.relative_path();
    size_t n = 0;
    const size_t count = static_cast<size_t>(std::distance(rel.begin(), rel.end()));
#ifndef _WIN32
    // The bytes as they are (a path's wide form throws on a name that isn't UTF-8); the bad sequences go.
    for (const auto& part : rel) {
        ++n;
        std::string name = part.native();
        if (notUtf8(name)) {
            const std::string ext = n < count ? std::string() : part.extension().native();
            std::string stem = withoutInvalid(std::string_view(name).substr(0, name.size() - ext.size()));
            while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.')) stem.pop_back();
            name = (stem.empty() ? "_" : stem) + withoutInvalid(ext);
        }
        out /= name;
    }
    return out;
#else
    for (const auto& part : rel) {
        ++n;
        std::wstring name = part.wstring();
        if (hasUnpaired(name)) {
            // A folder is the sanitized name; a file is the sanitized title + the extension, which stays.
            const std::wstring ext = n < count ? std::wstring() : fs::path(part).extension().wstring();
            std::wstring stem = withoutUnpaired(name.substr(0, name.size() - ext.size()));
            while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) stem.pop_back();
            name = (stem.empty() ? L"_" : stem) + ext;
        }
        out /= name;
    }
    return out;
#endif
}

} // namespace st::app::dlrec
