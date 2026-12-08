// Reading Spotify's data export (see app/SpotifyExport.h). The import itself (picker, matching, the library) is
// app/SpotifyExportUi.cpp.
#include "app/SpotifyExport.h"

#include "app/HistoryImport.h"   // history::zipEntries / zipRead
#include "core/Log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <system_error>
#include <unordered_map>

namespace st::app::spotify_export {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kTag = "spotify-export";

std::string str(const json& o, const char* key) {
    if (!o.is_object()) return {};
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The file name without its folders ("Spotify Account Data/Playlist1.json" -> "playlist1.json"), lower case.
std::string baseName(std::string_view path) {
    const size_t slash = path.find_last_of("/\\");
    return lower(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

bool isPlaylistDoc(const std::string& base) {
    // "playlist1.json", "playlist12.json"
    if (base.size() < 14 || base.rfind("playlist", 0) != 0 || base.substr(base.size() - 5) != ".json") return false;
    const std::string digits = base.substr(8, base.size() - 13);
    return !digits.empty() && std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// "2021-03-04" (a date, Spotify's addedDate) -> unix seconds at midnight UTC; 0 when it isn't one.
int64_t dateSeconds(const std::string& d) {
    int y = 0, m = 0, day = 0;
    if (d.size() < 10 || std::sscanf(d.c_str(), "%4d-%2d-%2d", &y, &m, &day) != 3 || m < 1 || m > 12 || day < 1 || day > 31)
        return 0;
    // Days from the civil date (Howard Hinnant's algorithm): no time zone involved.
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * static_cast<unsigned>(m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(day) - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468) * 86400;
}

std::string urlDecode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

svc::Song song(std::string title, std::string artist, std::string album, std::string uri) {
    svc::Song s;
    s.title = std::move(title);
    if (!artist.empty()) s.artists.push_back(std::move(artist));
    s.album = std::move(album);
    s.serviceId = std::move(uri);
    return s;
}

bool parseLibrary(const json& j, Library& into) {
    if (!j.is_object() || !(j.contains("tracks") || j.contains("albums") || j.contains("artists"))) return false;
    if (const auto t = j.find("tracks"); t != j.end() && t->is_array())
        for (const auto& o : *t) {
            std::string title = str(o, "track");
            if (title.empty()) continue;
            into.liked.push_back(song(std::move(title), str(o, "artist"), str(o, "album"), str(o, "uri")));
        }
    if (const auto a = j.find("albums"); a != j.end() && a->is_array())
        for (const auto& o : *a)
            if (std::string title = str(o, "album"); !title.empty()) into.albums.push_back({std::move(title), str(o, "artist"), str(o, "uri")});
    if (const auto a = j.find("artists"); a != j.end() && a->is_array())
        for (const auto& o : *a)
            if (std::string name = str(o, "name"); !name.empty()) into.artists.push_back({std::move(name), str(o, "uri")});
    return true;
}

bool parsePlaylists(const json& j, Library& into) {
    if (!j.is_object()) return false;
    const auto lists = j.find("playlists");
    if (lists == j.end() || !lists->is_array()) return false;
    for (const auto& o : *lists) {
        Playlist p;
        p.name = str(o, "name");
        p.description = str(o, "description");
        if (const auto items = o.find("items"); o.is_object() && items != o.end() && items->is_array()) {
            for (const auto& it : *items) {
                std::optional<svc::Song> s;
                if (const auto t = it.find("track"); it.is_object() && t != it.end() && t->is_object()) {
                    std::string title = str(*t, "trackName");
                    if (!title.empty())
                        s = song(std::move(title), str(*t, "artistName"), str(*t, "albumName"), str(*t, "trackUri"));
                } else if (const auto l = it.find("localTrack"); it.is_object() && l != it.end() && l->is_object()) {
                    s = localSong(str(*l, "uri"));
                }
                if (!s) {
                    ++p.skipped;
                    continue;
                }
                s->addedAt = dateSeconds(str(it, "addedDate"));
                p.songs.push_back(std::move(*s));
            }
        }
        if (p.name.empty() && p.songs.empty()) continue;
        into.playlists.push_back(std::move(p));
    }
    return true;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + p.filename().string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool isLibraryDoc(const std::string& base) { return base == "yourlibrary.json" || isPlaylistDoc(base); }

void readOne(const fs::path& file, Library& lib) {
    const std::string ext = lower(file.extension().string());
    if (ext == ".zip") {
        for (const auto& e : history::zipEntries(file)) {
            const std::string base = baseName(e.name);
            if (base.size() < 5 || base.substr(base.size() - 5) != ".json") continue;
            if (!isLibraryDoc(base)) {
                ++lib.otherFiles;
                continue;
            }
            if (!parse(e.name, history::zipRead(file, e), lib)) ++lib.otherFiles;
        }
        return;
    }
    if (ext == ".json") {
        if (!isLibraryDoc(baseName(file.filename().string())) || !parse(file.filename().string(), readFile(file), lib))
            ++lib.otherFiles;
    }
}

} // namespace

int Library::playlistSongs() const {
    int n = 0;
    for (const auto& p : playlists) n += static_cast<int>(p.songs.size());
    return n;
}

std::optional<svc::Song> localSong(std::string_view uri) {
    constexpr std::string_view prefix = "spotify:local:";
    if (uri.substr(0, prefix.size()) != prefix) return std::nullopt;
    std::vector<std::string> parts;
    std::string_view rest = uri.substr(prefix.size());
    while (true) {
        const size_t colon = rest.find(':');
        parts.push_back(urlDecode(rest.substr(0, colon)));
        if (colon == std::string_view::npos) break;
        rest.remove_prefix(colon + 1);
    }
    if (parts.size() < 3 || parts[2].empty()) return std::nullopt;
    svc::Song s = song(parts[2], parts[0], parts[1], {});
    if (parts.size() >= 4) {
        int seconds = 0;
        if (std::sscanf(parts[3].c_str(), "%d", &seconds) == 1 && seconds > 0) s.durationMs = seconds * 1000;
    }
    return s;
}

bool parse(std::string_view fileName, std::string_view text, Library& into) {
    const std::string base = baseName(fileName);
    if (!isLibraryDoc(base)) return false;
    const json j = json::parse(text, nullptr, false);
    if (j.is_discarded()) return false;
    const bool ok = base == "yourlibrary.json" ? parseLibrary(j, into) : parsePlaylists(j, into);
    if (ok) ++into.documents;
    return ok;
}

Library read(const std::vector<fs::path>& files) {
    Library lib;
    for (const auto& f : files) {
        std::error_code ec;
        if (fs::is_directory(f, ec)) {
            for (auto it = fs::recursive_directory_iterator(f, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (!it->is_regular_file(ec)) continue;
                const std::string ext = lower(it->path().extension().string());
                if (ext == ".json" || ext == ".zip") readOne(it->path(), lib);
            }
            continue;
        }
        readOne(f, lib);
    }
    ST_LOG_INFO(kTag, "{} document(s): {} liked, {} playlist(s) with {} song(s), {} album(s), {} artist(s); {} other file(s)",
                lib.documents, lib.liked.size(), lib.playlists.size(), lib.playlistSongs(), lib.albums.size(), lib.artists.size(),
                lib.otherFiles);
    if (lib.documents == 0) throw std::runtime_error("no library document (YourLibrary.json / PlaylistN.json)");
    return lib;
}

std::vector<svc::Song> distinctSongs(const Library& lib, std::vector<size_t>& liked, std::vector<std::vector<size_t>>& playlists) {
    std::vector<svc::Song> out;
    std::unordered_map<std::string, size_t> seen;
    auto key = [](const svc::Song& s) {
        return !s.serviceId.empty() ? s.serviceId : "local:" + lower(s.title) + "\n" + lower(s.artists.empty() ? "" : s.artists[0]);
    };
    auto index = [&](const svc::Song& s) {
        const auto [it, fresh] = seen.emplace(key(s), out.size());
        if (fresh) out.push_back(s);
        return it->second;
    };
    liked.clear();
    for (const auto& s : lib.liked) liked.push_back(index(s));
    playlists.assign(lib.playlists.size(), {});
    for (size_t p = 0; p < lib.playlists.size(); ++p)
        for (const auto& s : lib.playlists[p].songs) playlists[p].push_back(index(s));
    return out;
}

} // namespace st::app::spotify_export
