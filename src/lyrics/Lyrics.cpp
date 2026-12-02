#include "lyrics/Lyrics.h"

#include "lyrics/WordSources.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string_view>

namespace st::lyrics {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kUserAgent = "ShadeTube/0.1 (https://github.com/shadesofdeath)";
constexpr int64_t kNegativeTtlSec = 7 * 24 * 3600;
constexpr int kCacheVersion = 2;   // 2: junk records (plausible()) are no longer cached as lyrics
constexpr int kDurationToleranceSec = 5;

int64_t nowUnix() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n\v\f");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n\v\f");
    return s.substr(b, e - b + 1);
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

// Parses "mm:ss", "mm:ss.x", "mm:ss.xx", "mm:ss.xxx" (also "mm:ss:xx") -> ms. -1 if not a timestamp.
int parseTimestamp(std::string_view t) {
    size_t i = 0;
    int minutes = 0, seconds = 0, frac = 0;
    size_t digits = 0;
    while (i < t.size() && isDigit(t[i]) && digits < 4) minutes = minutes * 10 + (t[i++] - '0'), ++digits;
    if (digits == 0 || i >= t.size() || t[i] != ':') return -1;
    ++i;
    digits = 0;
    while (i < t.size() && isDigit(t[i]) && digits < 2) seconds = seconds * 10 + (t[i++] - '0'), ++digits;
    if (digits == 0 || seconds > 59) return -1;
    if (i < t.size() && (t[i] == '.' || t[i] == ':')) {
        ++i;
        digits = 0;
        while (i < t.size() && isDigit(t[i])) {
            if (digits < 3) frac = frac * 10 + (t[i] - '0'), ++digits;
            ++i;
        }
        if (digits == 0) return -1;
        if (digits == 1) frac *= 100;
        else if (digits == 2) frac *= 10;
    }
    if (i != t.size()) return -1;
    return (minutes * 60 + seconds) * 1000 + frac;
}

// The text of a timed line and its enhanced-LRC words: "<mm:ss.xx>word <mm:ss.xx>word<mm:ss.xx>". A piece before the
// first word timestamp starts at the line's own time; a timestamp with no text after it (the closing one, or one
// before a pause) is where the word before it ends. Without word timestamps `words` stays empty. The words
// concatenate to the returned text (outer whitespace trimmed).
std::string parseWords(std::string_view s, int lineMs, std::vector<Word>& words) {
    struct Piece {
        int timeMs;
        std::string text;
        int endMs = -1;
    };
    std::vector<Piece> pieces{{lineMs, {}}};
    bool timed = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '<') {
            const auto close = s.find('>', i + 1);
            if (close != std::string_view::npos) {
                const int t = parseTimestamp(s.substr(i + 1, close - i - 1));
                if (t >= 0) {
                    timed = true;
                    pieces.push_back({t, {}});
                    i = close;
                    continue;
                }
            }
        }
        pieces.back().text.push_back(s[i]);
    }
    // End marks: an empty (or blank) piece after a word ends that word; its spaces join the word.
    if (timed) {
        for (size_t i = 1; i < pieces.size(); ++i) {
            if (!trim(pieces[i].text).empty()) continue;
            size_t j = i;
            while (j > 0 && trim(pieces[j - 1].text).empty()) --j;
            if (j == 0) continue;
            Piece& prev = pieces[j - 1];
            if (prev.endMs < 0 && pieces[i].timeMs >= prev.timeMs) prev.endMs = pieces[i].timeMs;
            if (i + 1 < pieces.size()) {
                prev.text += pieces[i].text;
                pieces[i].text.clear();
            }
        }
    }
    // Outer whitespace belongs to no word; pieces left empty (a closing "<mm:ss.xx>" end mark) are dropped.
    size_t first = 0;
    while (first < pieces.size() && trim(pieces[first].text).empty()) ++first;
    pieces.erase(pieces.begin(), pieces.begin() + static_cast<std::ptrdiff_t>(first));
    while (!pieces.empty() && trim(pieces.back().text).empty()) pieces.pop_back();
    if (!pieces.empty()) {
        auto& head = pieces.front().text;
        head.erase(0, head.find_first_not_of(" \t"));
        auto& tail = pieces.back().text;
        tail.erase(tail.find_last_not_of(" \t\r") + 1);
    }
    std::erase_if(pieces, [](const Piece& p) { return p.text.empty(); });
    std::string text;
    for (const auto& p : pieces) text += p.text;
    words.clear();
    if (timed && pieces.size() > 1)
        for (auto& p : pieces) words.push_back({p.timeMs, std::move(p.text), p.endMs});
    return text;
}

std::vector<std::string_view> splitLines(std::string_view s) {
    std::vector<std::string_view> out;
    size_t start = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n' || s[i] == '\r') {
            out.push_back(s.substr(start, i - start));
            if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') ++i;
            start = i + 1;
        }
    }
    if (start < s.size()) out.push_back(s.substr(start));
    return out;
}

Lyrics plainToLyrics(std::string_view text) {
    Lyrics l;
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    for (auto line : splitLines(text)) l.lines.push_back({-1, std::string(trim(line)), {}});
    // Trim leading/trailing blank lines; keep inner blanks as stanza breaks.
    while (!l.lines.empty() && l.lines.back().text.empty()) l.lines.pop_back();
    auto first = std::find_if(l.lines.begin(), l.lines.end(), [](const Line& x) { return !x.text.empty(); });
    l.lines.erase(l.lines.begin(), first);
    return l;
}

std::string formatTimestamp(int ms) {
    ms = std::max(0, ms);
    char buf[24];
    std::snprintf(buf, sizeof buf, "%02d:%02d.%02d", ms / 60000, ms / 1000 % 60, ms % 1000 / 10);
    return buf;
}

// ---- Disk cache ------------------------------------------------------------------------------
// {"v":2, "found":bool, "at":unix, "synced", "instrumental", "lines":[[ms,text]...], "words":{"<line>":[[ms,text]...]},
//  "src":"lrclib"|"spotify"|"apple"..., "tried":["lrclib","spotify"...], "lang":"tr", "tr":{"en":[text per line]}}.
//  Entries without "tried" were written by LRCLIB alone; "lang" / "tr" only when the source gave them. Word-level
//  sources add, only when they have them: "ends":[line end ms...], "wend":{"<line>":[word end ms...]},
//  "voice":{"<line>":1 (the other voice) | 2 (both)}, "bg":{"<line>":{"t":text, "w":[[ms,text,end]...]}} - beside the
//  old keys, so an older version still reads the lines and words.

struct CacheEntry {
    bool found = false;
    Lyrics lyrics;
    std::vector<std::string> tried;
    bool triedBy(const std::string& provider) const {
        return std::find(tried.begin(), tried.end(), provider) != tried.end();
    }
};

fs::path cachePath(const std::string& key) {
    if (key.empty()) return {};
    std::string safe;
    for (char c : key) safe.push_back((isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_') ? c : '_');
    auto dir = paths::cacheDir() / L"lyrics";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir / (safe + ".json");
}

// nullopt: no usable cache entry (missing, corrupt, other version, expired negative).
std::optional<CacheEntry> readCache(const fs::path& p) {
    if (p.empty()) return std::nullopt;
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    const std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const json j = json::parse(data, nullptr, false);
    if (!j.is_object() || j.value("v", 0) != kCacheVersion) return std::nullopt;
    CacheEntry e;
    if (auto it = j.find("tried"); it != j.end() && it->is_array()) {
        for (const auto& t : *it)
            if (t.is_string()) e.tried.push_back(t.get<std::string>());
    } else {
        e.tried.push_back(kSourceLrclib);
    }
    e.found = j.value("found", false);
    if (!e.found) {
        const auto at = j.contains("at") && j["at"].is_number_integer() ? j["at"].get<int64_t>() : 0;
        if (nowUnix() - at > kNegativeTtlSec) return std::nullopt;   // expired negative
        return e;
    }
    Lyrics& l = e.lyrics;
    l.synced = j.value("synced", false);
    l.instrumental = j.value("instrumental", false);
    l.source = j.value("src", std::string(kSourceLrclib));
    if (auto it = j.find("lid"); it != j.end() && it->is_number_integer()) l.lrclibId = it->get<int64_t>();
    if (auto it = j.find("lines"); it != j.end() && it->is_array()) {
        for (const auto& x : *it) {
            if (!x.is_array() || x.size() != 2 || !x[0].is_number_integer() || !x[1].is_string()) continue;
            l.lines.push_back({x[0].get<int>(), x[1].get<std::string>(), {}});
        }
    }
    // The per-line maps: {"<line index>": value}.
    auto perLine = [&](const char* key, auto fn) {
        const auto it = j.find(key);
        if (it == j.end() || !it->is_object()) return;
        for (const auto& [idx, v] : it->items()) {
            const size_t i = static_cast<size_t>(std::strtoul(idx.c_str(), nullptr, 10));
            if (i < l.lines.size()) fn(l.lines[i], v);
        }
    };
    auto readWords = [](const json& list, std::vector<Word>& out) {
        if (!list.is_array()) return;
        for (const auto& w : list)
            if (w.is_array() && (w.size() == 2 || w.size() == 3) && w[0].is_number_integer() && w[1].is_string())
                out.push_back({w[0].get<int>(), w[1].get<std::string>(),
                               w.size() == 3 && w[2].is_number_integer() ? w[2].get<int>() : -1});
    };
    perLine("words", [&](Line& line, const json& list) { readWords(list, line.words); });
    perLine("wend", [](Line& line, const json& list) {
        if (!list.is_array()) return;
        for (size_t k = 0; k < list.size() && k < line.words.size(); ++k)
            if (list[k].is_number_integer()) line.words[k].endMs = list[k].get<int>();
    });
    perLine("voice", [](Line& line, const json& v) {
        if (v.is_number_integer()) line.voice = v.get<int>() == 1 ? Voice::Two : v.get<int>() == 2 ? Voice::Both : Voice::One;
    });
    perLine("bg", [&](Line& line, const json& v) {
        if (!v.is_object()) return;
        line.bgText = v.value("t", std::string());
        if (const auto w = v.find("w"); w != v.end()) readWords(*w, line.bg);
    });
    if (auto it = j.find("ends"); it != j.end() && it->is_array())
        for (size_t i = 0; i < it->size() && i < l.lines.size(); ++i)
            if ((*it)[i].is_number_integer()) l.lines[i].endMs = (*it)[i].get<int>();
    l.language = j.value("lang", std::string());
    if (auto it = j.find("tr"); it != j.end() && it->is_object()) {
        for (const auto& [lang, list] : it->items()) {
            if (!list.is_array() || list.size() != l.lines.size()) continue;
            std::vector<std::string> lines;
            for (const auto& t : list) lines.push_back(t.is_string() ? t.get<std::string>() : std::string());
            l.translations[lang] = std::move(lines);
        }
    }
    return e;
}

void writeCache(const fs::path& p, const CacheEntry& e) {
    if (p.empty()) return;
    json j{{"v", kCacheVersion}, {"found", e.found}, {"at", nowUnix()}, {"tried", e.tried}};
    if (e.found) {
        const Lyrics& l = e.lyrics;
        j["synced"] = l.synced;
        j["instrumental"] = l.instrumental;
        j["src"] = l.source.empty() ? std::string(kSourceLrclib) : l.source;
        if (l.lrclibId > 0) j["lid"] = l.lrclibId;
        json lines = json::array(), ends = json::array();
        json words = json::object(), wend = json::object(), voice = json::object(), bg = json::object();
        bool anyEnd = false;
        for (size_t i = 0; i < l.lines.size(); ++i) {
            const auto& x = l.lines[i];
            const std::string key = std::to_string(i);
            lines.push_back(json::array({x.timeMs, x.text}));
            ends.push_back(x.endMs);
            anyEnd = anyEnd || x.endMs >= 0;
            if (x.voice != Voice::One) voice[key] = x.voice == Voice::Two ? 1 : 2;
            if (!x.bgText.empty()) {
                json w = json::array();
                for (const auto& b : x.bg) w.push_back(json::array({b.timeMs, b.text, b.endMs}));
                bg[key] = {{"t", x.bgText}, {"w", std::move(w)}};
            }
            if (x.words.empty()) continue;
            json list = json::array(), endList = json::array();
            bool wordEnds = false;
            for (const auto& w : x.words) {
                list.push_back(json::array({w.timeMs, w.text}));
                endList.push_back(w.endMs);
                wordEnds = wordEnds || w.endMs >= 0;
            }
            words[key] = std::move(list);
            if (wordEnds) wend[key] = std::move(endList);
        }
        j["lines"] = std::move(lines);
        if (!words.empty()) j["words"] = std::move(words);
        if (!wend.empty()) j["wend"] = std::move(wend);
        if (anyEnd) j["ends"] = std::move(ends);
        if (!voice.empty()) j["voice"] = std::move(voice);
        if (!bg.empty()) j["bg"] = std::move(bg);
        if (!l.language.empty()) j["lang"] = l.language;
        if (!l.translations.empty()) j["tr"] = l.translations;
    }
    // Write to a temp file then rename, so a crash never leaves a truncated cache entry.
    auto tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        const std::string s = j.dump();
        f.write(s.data(), static_cast<std::streamsize>(s.size()));
        if (!f) return;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) fs::remove(tmp, ec);
}

// ---- LRCLIB ----------------------------------------------------------------------------------

std::string jstr(const json& j, const char* key) {
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// LRCLIB is user-edited: some records are junk (Rick Astley "Never Gonna Give You Up", id 1009665, is
// "[00:00.00]probe"). Real lyrics have at least two lines or a sentence.
bool plausible(const Lyrics& l) {
    size_t lines = 0, chars = 0;
    for (const auto& x : l.lines) {
        if (trim(x.text).empty()) continue;
        ++lines;
        chars += x.text.size();
    }
    return lines >= 2 || chars >= 24;
}

int64_t recordId(const json& r) {
    auto it = r.find("id");
    if (it == r.end()) return 0;
    if (it->is_number_integer()) return it->get<int64_t>();
    if (it->is_number()) return static_cast<int64_t>(it->get<double>());
    return 0;
}

// Converts an LRCLIB record to Lyrics; nullopt if it carries nothing usable.
std::optional<Lyrics> fromRecord(const json& r) {
    if (!r.is_object()) return std::nullopt;
    const int64_t id = recordId(r);
    if (auto it = r.find("instrumental"); it != r.end() && it->is_boolean() && it->get<bool>()) {
        Lyrics l;
        l.instrumental = true;
        l.source = kSourceLrclib;
        l.lrclibId = id;
        return l;
    }
    if (auto synced = jstr(r, "syncedLyrics"); !trim(synced).empty()) {
        auto l = parseLrc(synced);
        l.source = kSourceLrclib;
        l.lrclibId = id;
        if (!l.lines.empty() && plausible(l)) return l;
    }
    if (auto plain = jstr(r, "plainLyrics"); !trim(plain).empty()) {
        auto l = plainToLyrics(plain);
        l.source = kSourceLrclib;
        l.lrclibId = id;
        if (!l.lines.empty() && plausible(l)) return l;
    }
    return std::nullopt;
}

double recordDuration(const json& r) {
    auto it = r.find("duration");
    return it != r.end() && it->is_number() ? it->get<double>() : -1.0;
}

// Picks the best search result: synced within tolerance (closest duration) > instrumental/plain within
// tolerance. Without a known duration, the first synced (else first usable) result wins.
std::optional<Lyrics> pickFromSearch(const json& results, int durationSec) {
    if (!results.is_array()) return std::nullopt;
    const json* bestSynced = nullptr;
    const json* bestOther = nullptr;
    double bestSyncedDiff = 1e9, bestOtherDiff = 1e9;
    for (const auto& r : results) {
        if (!r.is_object()) continue;
        double diff = 0;
        if (durationSec > 0) {
            const double d = recordDuration(r);
            if (d < 0) continue;
            diff = std::abs(d - durationSec);
            if (diff > kDurationToleranceSec) continue;
        }
        if (!fromRecord(r)) continue;   // junk / empty record
        const bool hasSynced = !trim(jstr(r, "syncedLyrics")).empty();
        if (hasSynced && diff < bestSyncedDiff) bestSynced = &r, bestSyncedDiff = diff;
        else if (!hasSynced && diff < bestOtherDiff && fromRecord(r)) bestOther = &r, bestOtherDiff = diff;
    }
    if (bestSynced) return fromRecord(*bestSynced);
    if (bestOther) return fromRecord(*bestOther);
    return std::nullopt;
}

http::HttpResponse lrclibGet(const std::string& url, const YoutubeExplode::CancellationToken& ct) {
    return sourceGet(url, {{"User-Agent", kUserAgent}, {"Accept", "application/json"}}, ct);
}

ProviderResult lrclib(const Query& q, const YoutubeExplode::CancellationToken& ct) {
    ProviderResult out;
    try {
        // 1) exact lookup
        std::string url = "https://lrclib.net/api/get?track_name=" + http::urlEncode(q.title) +
                          "&artist_name=" + http::urlEncode(q.artist);
        if (!q.album.empty()) url += "&album_name=" + http::urlEncode(q.album);
        if (q.durationSec > 0) url += "&duration=" + std::to_string(q.durationSec);
        auto resp = lrclibGet(url, ct);

        if (resp.statusCode == 200) {
            const json j = json::parse(resp.body, nullptr, false);
            if (auto l = fromRecord(j)) return {ProviderResult::Kind::Found, std::move(*l)};
            // Record exists but is empty: fall through to search.
        } else if (resp.statusCode != 404 && resp.statusCode != 400) {   // 400: incomplete query -> search
            ST_LOG_WARN("lyrics", "lrclib get HTTP {} for '{}'", resp.statusCode, q.title);
            return out;   // transient: don't cache
        }

        // 2) fuzzy search
        std::string surl = "https://lrclib.net/api/search?track_name=" + http::urlEncode(q.title);
        if (!q.artist.empty()) surl += "&artist_name=" + http::urlEncode(q.artist);
        resp = lrclibGet(surl, ct);
        if (resp.statusCode == 200) {
            const json j = json::parse(resp.body, nullptr, false);
            if (auto l = pickFromSearch(j, q.durationSec)) return {ProviderResult::Kind::Found, std::move(*l)};
            if (!j.is_discarded()) out.kind = ProviderResult::Kind::NotFound;
        } else if (resp.statusCode == 404) {
            out.kind = ProviderResult::Kind::NotFound;
        } else {
            ST_LOG_WARN("lyrics", "lrclib search HTTP {} for '{}'", resp.statusCode, q.title);
        }
        return out;
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "lrclib request failed: {}", e.what());
        return out;
    }
}

// One source of the chain: LRCLIB, the app's own provider (Spotify) or a word-level one (lyrics/WordSources).
// Failed when it can't be asked now (the app's provider not plugged in: asked once it is).
ProviderResult askSource(const std::string& id, const Query& q, const YoutubeExplode::CancellationToken& ct) {
    if (id == kSourceLrclib) return lrclib(q, ct);
    if (id == q.fallbackName) return q.fallback ? q.fallback(ct) : ProviderResult{};
    if (isWordSource(id)) return askWordSource(id, q, ct);
    return {};
}

bool skipSource(const std::string& id, const Query& q) {
    if (id == kSourceLrclib || isWordSource(id)) return false;
    return id != q.fallbackName || !q.fallback;   // Spotify without a session
}

// One walk of a track's sources at a time: the views that show lyrics ask for the same track together, and the second
// one then finds the first one's answer in the cache instead of asking every source again.
std::mutex& trackLock(const std::string& key) {
    static std::mutex locks[64];
    return locks[std::hash<std::string>{}(key) % 64];
}

// How good an answer is: word by word (or instrumental) 3, synced lines 2, plain text 1.
int answerRank(const Lyrics& l) {
    if (l.instrumental || l.wordSynced()) return 3;
    return l.synced ? 2 : 1;
}

// The online chain for one track: the sources in the user's order, each asked once (what was asked is remembered with
// the result). The first word-by-word (or instrumental) answer wins. Synced lines are kept while the word-level sources
// after them are asked (the line-only ones after them could not do better), plain text while any are; an answer is
// replaced only by a better one, so among equals the user's order decides.
std::optional<Lyrics> fetchOnline(const Query& q, const YoutubeExplode::CancellationToken& ct) {
    const std::vector<std::string> order = q.order ? *q.order : defaultOrder();
    std::lock_guard lock(trackLock(q.cacheKey));
    const fs::path cache = cachePath(q.cacheKey);
    CacheEntry entry = readCache(cache).value_or(CacheEntry{});
    // The cached lyrics come from a source the user switched off: start over with the ones left. (The source of
    // cached lyrics counts as asked, also in entries written before "tried" named it.)
    if (entry.found && std::find(order.begin(), order.end(), entry.lyrics.source) == order.end()) entry = {};
    if (entry.found && !entry.triedBy(entry.lyrics.source)) entry.tried.push_back(entry.lyrics.source);

    std::optional<Lyrics> best;
    int bestRank = 0;
    const auto offer = [&](Lyrics l) {
        if (const int r = answerRank(l); r > bestRank) {
            best = std::move(l);
            bestRank = r;
        }
    };
    // The cached answer is the best of the sources it names as asked; only a source not asked yet that could beat it
    // is asked (one switched on or added since).
    if (entry.found) offer(entry.lyrics);
    bool changed = false;
    for (const auto& id : order) {
        if (bestRank >= 3) break;
        if (bestRank == 2 && !isWordSource(id)) continue;
        if (entry.triedBy(id)) continue;
        if (skipSource(id, q)) continue;
        auto r = askSource(id, q, ct);
        if (r.kind != ProviderResult::Kind::Failed) {
            entry.tried.push_back(id);
            changed = true;
        }
        if (r.kind != ProviderResult::Kind::Found || (r.lyrics.lines.empty() && !r.lyrics.instrumental)) continue;
        if (r.lyrics.source.empty()) r.lyrics.source = id;
        offer(std::move(r.lyrics));
    }
    if (changed) {
        entry.found = best.has_value();
        if (best) entry.lyrics = *best;
        if (!best) ST_LOG_INFO("lyrics", "no lyrics for '{}' - '{}'", q.artist, q.title);
        writeCache(cache, entry);
    }
    return best;
}

// ---- The user's pick ("Yanlış sözler mi?") -------------------------------------------------------------------------

fs::path recordCachePath(int64_t id) { return id > 0 ? cachePath("lrclib-" + std::to_string(id)) : fs::path(); }

// A picked LRCLIB record: cached once picked (rememberRecord), else asked by id. nullopt = can't be had now (offline,
// the record gone): the chain answers instead.
std::optional<Lyrics> chosenRecord(int64_t id, const YoutubeExplode::CancellationToken& ct) {
    const fs::path cache = recordCachePath(id);
    if (cache.empty()) return std::nullopt;
    if (auto e = readCache(cache); e && e->found) return e->lyrics;
    try {
        const auto resp = lrclibGet("https://lrclib.net/api/get/" + std::to_string(id), ct);
        if (resp.statusCode != 200) {
            ST_LOG_WARN("lyrics", "lrclib record {}: HTTP {}", id, resp.statusCode);
            return std::nullopt;
        }
        auto l = fromRecord(json::parse(resp.body, nullptr, false));
        if (!l) return std::nullopt;
        writeCache(cache, CacheEntry{true, *l, {kSourceLrclib}});
        return l;
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "lrclib record {} failed: {}", id, e.what());
        return std::nullopt;
    }
}

// The fallback provider's lyrics as the pick (Spotify's for a Spotify track), cached apart from the chain's answer.
// `none`: the provider said it has none (cached for kNegativeTtlSec like the chain's "none").
std::optional<Lyrics> chosenFallback(const Query& q, const YoutubeExplode::CancellationToken& ct, bool& none) {
    none = false;
    if (!q.fallback || q.fallbackName.empty()) return std::nullopt;
    const fs::path cache = cachePath(q.cacheKey + "~" + q.fallbackName);
    if (auto e = readCache(cache)) {
        if (e->found) return e->lyrics;
        none = true;
        return std::nullopt;
    }
    auto r = q.fallback(ct);
    if (r.kind == ProviderResult::Kind::Failed) return std::nullopt;
    if (r.kind == ProviderResult::Kind::Found && !r.lyrics.lines.empty()) {
        if (r.lyrics.source.empty()) r.lyrics.source = q.fallbackName;
        writeCache(cache, CacheEntry{true, r.lyrics, {q.fallbackName}});
        return std::move(r.lyrics);
    }
    writeCache(cache, CacheEntry{false, {}, {q.fallbackName}});
    none = true;
    return std::nullopt;
}

fs::path sourcePickPath(const std::string& cacheKey, const std::string& source) {
    return cacheKey.empty() || source.empty() ? fs::path() : cachePath(cacheKey + "~" + source);
}

// A word-level source's lyrics as the pick: as they were picked (rememberSourcePick), else that source asked again.
// nullopt = not to be had now: the chain answers.
std::optional<Lyrics> chosenSource(const Query& q, const YoutubeExplode::CancellationToken& ct) {
    const std::string& id = q.choice.source;
    if (!isWordSource(id)) return std::nullopt;
    const fs::path cache = sourcePickPath(q.cacheKey, id);
    if (auto e = readCache(cache); e && e->found) return e->lyrics;
    auto r = askWordSource(id, q, ct);
    if (r.kind != ProviderResult::Kind::Found || (r.lyrics.lines.empty() && !r.lyrics.instrumental)) return std::nullopt;
    r.lyrics.source = id;
    writeCache(cache, CacheEntry{true, r.lyrics, {id}});
    return std::move(r.lyrics);
}

} // namespace

// ---- Public API ------------------------------------------------------------------------------

Lyrics parseLrc(const std::string& lrcIn) {
    std::string_view lrc = lrcIn;
    if (lrc.size() >= 3 && lrc.substr(0, 3) == "\xEF\xBB\xBF") lrc.remove_prefix(3);

    Lyrics out;
    std::vector<std::string_view> untimed;   // text lines without timestamps (plain fallback)
    int offsetMs = 0;
    std::vector<int> times;

    for (auto raw : splitLines(lrc)) {
        std::string_view line = trim(raw);
        times.clear();
        bool metadata = false;
        while (!line.empty() && line.front() == '[') {
            const auto close = line.find(']');
            if (close == std::string_view::npos) break;
            const std::string_view tag = line.substr(1, close - 1);
            const int t = parseTimestamp(trim(tag));
            if (t >= 0) {
                times.push_back(t);
            } else if (times.empty()) {
                // [ar:..] [ti:..] [al:..] [by:..] [length:..] [offset:+/-ms] ...
                const auto colon = tag.find(':');
                if (colon == std::string_view::npos) break;   // "[Chorus]" etc. -> treat as text
                std::string key(trim(tag.substr(0, colon)));
                std::transform(key.begin(), key.end(), key.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
                if (key == "offset") {
                    const std::string v(trim(tag.substr(colon + 1)));
                    offsetMs = std::atoi(v.c_str());   // atoi handles leading '+'/'-'
                }
                metadata = true;
            } else {
                break;   // non-time tag after timestamps: part of the text
            }
            line.remove_prefix(close + 1);
        }
        if (!times.empty()) {
            std::vector<Word> words;
            const std::string text = parseWords(line, times.front(), words);
            // Word times are absolute: a line repeated at several timestamps keeps them only for its first one.
            for (size_t i = 0; i < times.size(); ++i)
                out.lines.push_back({times[i], text, i == 0 ? words : std::vector<Word>{}});
        } else if (!metadata) {
            untimed.push_back(line);
        }
    }

    if (out.lines.empty()) {
        // No timestamps at all: unsynced lyrics.
        std::string joined;
        for (auto l : untimed) {
            joined.append(l);
            joined.push_back('\n');
        }
        return plainToLyrics(joined);
    }

    // LRC semantics: a positive offset makes lyrics appear sooner.
    for (auto& l : out.lines) {
        l.timeMs = std::max(0, l.timeMs - offsetMs);
        for (auto& w : l.words) w.timeMs = std::max(0, w.timeMs - offsetMs);
    }
    std::stable_sort(out.lines.begin(), out.lines.end(), [](const Line& a, const Line& b) { return a.timeMs < b.timeMs; });
    out.synced = true;
    return out;
}

std::string toLrc(const Lyrics& l, const std::string& title, const std::string& artist, const std::string& album) {
    std::string out;
    auto tag = [&](const char* key, const std::string& v) {
        if (v.empty()) return;
        std::string clean = v;
        std::replace(clean.begin(), clean.end(), '\n', ' ');
        std::replace(clean.begin(), clean.end(), ']', ')');
        out += std::string("[") + key + ":" + clean + "]\n";
    };
    tag("ti", title);
    tag("ar", artist);
    tag("al", album);
    if (!out.empty()) out += "[by:ShadeTube]\n";
    for (const auto& line : l.lines) {
        if (!l.synced || line.timeMs < 0) {
            out += line.text + "\n";
            continue;
        }
        out += "[" + formatTimestamp(line.timeMs) + "]";
        if (line.words.empty()) {
            out += line.text;
        } else {
            for (const auto& w : line.words) out += "<" + formatTimestamp(w.timeMs) + ">" + w.text;
            // The closing mark: when the last word is sung to the end (players that read word times stop there).
            if (const int end = line.words.back().endMs; end > line.words.back().timeMs) out += "<" + formatTimestamp(end) + ">";
        }
        out += "\n";
    }
    return out;
}

std::string toPlainText(const Lyrics& l) {
    std::string out;
    for (size_t i = 0; i < l.lines.size(); ++i) {
        if (i) out += "\n";
        out += l.lines[i].text;
    }
    return out;
}

std::optional<Lyrics> parseSpotify(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object()) return std::nullopt;
    const auto lit = j.find("lyrics");
    if (lit == j.end() || !lit->is_object()) return std::nullopt;
    const std::string syncType = jstr(*lit, "syncType");
    const bool synced = syncType == "LINE_SYNCED" || syncType == "SYLLABLE_SYNCED";
    Lyrics l;
    l.synced = synced;
    l.source = kSourceSpotify;
    l.language = jstr(*lit, "language");
    if (l.language == "und") l.language.clear();   // "undetermined"
    // Each kept line remembers its index in "lines": the alternatives' lines are indexed like that.
    std::vector<std::pair<Line, size_t>> kept;
    if (auto it = lit->find("lines"); it != lit->end() && it->is_array()) {
        for (size_t i = 0; i < it->size(); ++i) {
            const auto& x = (*it)[i];
            if (!x.is_object()) continue;
            int ms = -1;
            if (synced) {
                if (auto t = x.find("startTimeMs"); t != x.end()) {
                    if (t->is_string()) ms = std::atoi(t->get<std::string>().c_str());
                    else if (t->is_number_integer()) ms = t->get<int>();
                }
                if (ms < 0) continue;
            }
            std::string text(trim(jstr(x, "words")));
            if (text == "\xE2\x99\xAA") text.clear();   // "♪": an instrumental gap
            kept.push_back({{ms, std::move(text), {}}, i});
        }
    }
    if (synced) {
        std::stable_sort(kept.begin(), kept.end(), [](const auto& a, const auto& b) { return a.first.timeMs < b.first.timeMs; });
    } else {
        while (!kept.empty() && kept.back().first.text.empty()) kept.pop_back();
        auto first = std::find_if(kept.begin(), kept.end(), [](const auto& x) { return !x.first.text.empty(); });
        kept.erase(kept.begin(), first);
    }
    if (std::none_of(kept.begin(), kept.end(), [](const auto& x) { return !x.first.text.empty(); })) return std::nullopt;
    if (auto alts = lit->find("alternatives"); alts != lit->end() && alts->is_array()) {
        for (const auto& a : *alts) {
            if (!a.is_object()) continue;
            const std::string lang = jstr(a, "language");
            const auto al = a.find("lines");
            if (lang.empty() || al == a.end() || !al->is_array()) continue;
            std::vector<std::string> lines;
            bool any = false;
            for (const auto& [line, src] : kept) {
                std::string t = !line.text.empty() && src < al->size() && (*al)[src].is_string()
                                    ? std::string(trim((*al)[src].get<std::string>()))
                                    : std::string();
                if (t == "\xE2\x99\xAA") t.clear();
                any |= !t.empty();
                lines.push_back(std::move(t));
            }
            if (any) l.translations[lang] = std::move(lines);
        }
    }
    l.lines.reserve(kept.size());
    for (auto& k : kept) l.lines.push_back(std::move(k.first));
    return l;
}

int activeLine(const Lyrics& l, int positionMs) {
    if (!l.synced || l.lines.empty()) return -1;
    auto it = std::upper_bound(l.lines.begin(), l.lines.end(), positionMs,
                               [](int pos, const Line& line) { return pos < line.timeMs; });
    return static_cast<int>(it - l.lines.begin()) - 1;
}

int64_t songTime(int64_t mediaMs, const Ranges& extra) {
    int64_t removed = 0;
    for (const auto& [start, end] : extra) {
        if (mediaMs <= start) break;
        removed += std::min(mediaMs, end) - start;
    }
    return std::max<int64_t>(0, mediaMs - removed);
}

int64_t mediaTime(int64_t songMs, const Ranges& extra) {
    int64_t t = std::max<int64_t>(0, songMs);
    for (const auto& [start, end] : extra) {
        if (start > t) break;
        t += end - start;
    }
    return t;
}

std::string userAgent() { return kUserAgent; }

bool Lyrics::wordSynced() const {
    return synced && std::any_of(lines.begin(), lines.end(), [](const Line& l) { return !l.words.empty(); });
}

bool Lyrics::duet() const {
    return std::any_of(lines.begin(), lines.end(), [](const Line& l) { return l.voice == Voice::Two; });
}

std::optional<Lyrics> fetch(const Query& q, const YoutubeExplode::CancellationToken& ct) {
    // The user's pick wins; one that can't be had right now leaves it to the chain below.
    switch (q.choice.kind) {
    case Choice::Kind::None: return std::nullopt;
    case Choice::Kind::Lrclib:
        if (auto l = chosenRecord(q.choice.lrclibId, ct)) return l;
        break;
    case Choice::Kind::File:
        if (auto l = readLyricsFile(q.choiceFile)) return l;
        ST_LOG_WARN("lyrics", "the picked lyrics file of '{}' is gone", q.title);
        break;
    case Choice::Kind::Spotify: {
        bool none = false;
        if (auto l = chosenFallback(q, ct, none)) return l;
        if (none) return std::nullopt;
        break;
    }
    case Choice::Kind::Source:
        if (auto l = chosenSource(q, ct)) return l;
        break;
    case Choice::Kind::Auto: break;
    }
    std::optional<Lyrics> local;
    if (!q.audioPath.empty()) {
        local = readLocal(q.audioPath);
        if (local && local->synced) return local;
    }
    if (q.title.empty()) return local;
    auto online = fetchOnline(q, ct);
    if (online && (online->synced || online->instrumental)) return online;
    if (local) return local;   // the user's own unsynced text beats an unsynced online one
    return online;
}

// ---- "Yanlış sözler mi?" ---------------------------------------------------------------------------------------

std::vector<SearchHit> parseSearch(const std::string& body) {
    std::vector<SearchHit> out;
    const json j = json::parse(body, nullptr, false);
    if (!j.is_array()) return out;
    for (const auto& r : j) {
        auto l = fromRecord(r);
        if (!l) continue;   // junk or empty
        SearchHit h;
        h.id = recordId(r);
        if (h.id <= 0) continue;
        h.title = jstr(r, "trackName");
        if (h.title.empty()) h.title = jstr(r, "name");
        h.artist = jstr(r, "artistName");
        h.album = jstr(r, "albumName");
        const double d = recordDuration(r);
        h.durationSec = d > 0 ? static_cast<int>(std::lround(d)) : 0;
        h.instrumental = l->instrumental;
        h.synced = l->synced;
        h.lyrics = std::move(*l);
        out.push_back(std::move(h));
    }
    return out;
}

std::optional<std::vector<SearchHit>> search(const std::string& text, const YoutubeExplode::CancellationToken& ct) {
    if (trim(text).empty()) return std::vector<SearchHit>{};
    try {
        const auto resp = lrclibGet("https://lrclib.net/api/search?q=" + http::urlEncode(std::string(trim(text))), ct);
        if (resp.statusCode == 404) return std::vector<SearchHit>{};
        if (resp.statusCode != 200) {
            ST_LOG_WARN("lyrics", "lrclib search HTTP {}", resp.statusCode);
            return std::nullopt;
        }
        return parseSearch(resp.body);
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "lrclib search failed: {}", e.what());
        return std::nullopt;
    }
}

void rankHits(std::vector<SearchHit>& hits, int durationSec) {
    if (durationSec <= 0) return;
    auto diff = [durationSec](const SearchHit& h) { return h.durationSec > 0 ? std::abs(h.durationSec - durationSec) : 1 << 20; };
    std::stable_sort(hits.begin(), hits.end(), [&](const SearchHit& a, const SearchHit& b) {
        const int da = diff(a), db = diff(b);
        const bool ia = da <= kDurationToleranceSec, ib = db <= kDurationToleranceSec;
        if (ia != ib) return ia;
        if (ia && a.synced != b.synced) return a.synced;
        return da < db;
    });
}

void rememberRecord(const SearchHit& hit) {
    if (hit.id <= 0) return;
    Lyrics l = hit.lyrics;
    l.lrclibId = hit.id;
    if (l.source.empty()) l.source = kSourceLrclib;
    writeCache(recordCachePath(hit.id), CacheEntry{true, std::move(l), {kSourceLrclib}});
}

void rememberSourcePick(const std::string& cacheKey, const SearchHit& hit) {
    const std::string& id = hit.lyrics.source;
    if (!isWordSource(id)) return;
    writeCache(sourcePickPath(cacheKey, id), CacheEntry{true, hit.lyrics, {id}});
}

std::string previewText(const Lyrics& l, size_t lines) {
    std::string out;
    size_t n = 0;
    for (const auto& line : l.lines) {
        if (n >= lines) break;
        const auto t = trim(line.text);
        if (t.empty()) continue;
        if (!out.empty()) out += " / ";
        out += t;
        ++n;
    }
    return out;
}

std::optional<Lyrics> readLyricsFile(const fs::path& path) {
    constexpr uintmax_t kMaxBytes = 1u << 20;
    if (path.empty()) return std::nullopt;
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > kMaxBytes) return std::nullopt;
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    const std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    Lyrics l = parseLrc(decodeText(bytes));
    if (l.lines.empty() || !plausible(l)) return std::nullopt;
    l.source = kSourceUserFile;
    return l;
}

// ---- Offsets ---------------------------------------------------------------------------------

Offsets& Offsets::get() {
    static Offsets store(paths::appData() / L"lyrics-offsets.json");
    return store;
}

Offsets::Offsets(fs::path file) : file_(std::move(file)) {}

void Offsets::loadLocked() {
    if (loaded_) return;
    loaded_ = true;
    std::ifstream f(file_, std::ios::binary);
    if (!f) return;
    const std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const json j = json::parse(data, nullptr, false);
    if (!j.is_object()) return;
    if (const auto it = j.find("offsets"); it != j.end() && it->is_object()) {
        for (const auto& [id, v] : it->items()) {
            if (!v.is_array() || v.size() != 2 || !v[0].is_number_integer() || !v[1].is_number_integer()) continue;
            const int ms = std::clamp(v[0].get<int>(), -kMaxMs, kMaxMs);
            if (ms != 0) entries_[id] = {ms, v[1].get<int64_t>()};
        }
    }
    if (const auto it = j.find("choices"); it != j.end() && it->is_object()) {
        for (const auto& [id, v] : it->items()) {
            if (!v.is_object()) continue;
            const std::string k = v.value("k", std::string());
            ChoiceEntry e;
            e.at = v.contains("at") && v["at"].is_number_integer() ? v["at"].get<int64_t>() : 0;
            if (k == "lrclib") {
                e.choice.kind = Choice::Kind::Lrclib;
                e.choice.lrclibId = v.contains("id") && v["id"].is_number_integer() ? v["id"].get<int64_t>() : 0;
                if (e.choice.lrclibId <= 0) continue;
            } else if (k == "spotify") {
                e.choice.kind = Choice::Kind::Spotify;
            } else if (k == "file") {
                e.choice.kind = Choice::Kind::File;
                e.choice.file = v.value("f", std::string());
                // Only a plain name inside fileDir(): never a path out of it.
                if (e.choice.file.empty() || e.choice.file.find_first_of("/\\:") != std::string::npos ||
                    e.choice.file.find("..") != std::string::npos)
                    continue;
            } else if (k == "none") {
                e.choice.kind = Choice::Kind::None;
            } else if (k == "source") {
                e.choice.kind = Choice::Kind::Source;
                e.choice.source = v.value("s", std::string());
                if (!isWordSource(e.choice.source)) continue;
            } else {
                continue;
            }
            choices_[id] = std::move(e);
        }
    }
}

void Offsets::saveLocked() {
    json offsets = json::object();
    for (const auto& [id, e] : entries_) offsets[id] = json::array({e.ms, e.at});
    json choices = json::object();
    for (const auto& [id, e] : choices_) {
        json v{{"at", e.at}};
        switch (e.choice.kind) {
        case Choice::Kind::Lrclib:
            v["k"] = "lrclib";
            v["id"] = e.choice.lrclibId;
            break;
        case Choice::Kind::Spotify: v["k"] = "spotify"; break;
        case Choice::Kind::File:
            v["k"] = "file";
            v["f"] = e.choice.file;
            break;
        case Choice::Kind::None: v["k"] = "none"; break;
        case Choice::Kind::Source:
            v["k"] = "source";
            v["s"] = e.choice.source;
            break;
        case Choice::Kind::Auto: continue;
        }
        choices[id] = std::move(v);
    }
    json root{{"v", 1}, {"offsets", std::move(offsets)}};
    if (!choices.empty()) root["choices"] = std::move(choices);
    const std::string s = root.dump();
    std::error_code ec;
    fs::create_directories(file_.parent_path(), ec);
    auto tmp = file_;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f.write(s.data(), static_cast<std::streamsize>(s.size()));
        if (!f) return;
    }
    fs::rename(tmp, file_, ec);
    if (ec) {
        ST_LOG_WARN("lyrics", "could not write lyrics offsets: {}", ec.message());
        fs::remove(tmp, ec);
    }
}

int Offsets::offsetMs(const std::string& trackId) {
    std::lock_guard lock(mutex_);
    loadLocked();
    const auto it = entries_.find(trackId);
    return it == entries_.end() ? 0 : it->second.ms;
}

int Offsets::set(const std::string& trackId, int ms) {
    if (trackId.empty()) return 0;
    std::lock_guard lock(mutex_);
    loadLocked();
    ms = std::clamp(ms, -kMaxMs, kMaxMs);
    if (ms == 0) entries_.erase(trackId);
    else entries_[trackId] = {ms, nowUnix()};
    while (entries_.size() > kMaxEntries) {
        auto oldest = std::min_element(entries_.begin(), entries_.end(),
                                       [](const auto& a, const auto& b) { return a.second.at < b.second.at; });
        entries_.erase(oldest);
    }
    saveLocked();
    return ms;
}

fs::path Offsets::fileDir() const { return file_.parent_path() / L"lyrics"; }

Choice Offsets::choice(const std::string& trackId) {
    std::lock_guard lock(mutex_);
    loadLocked();
    const auto it = choices_.find(trackId);
    return it == choices_.end() ? Choice{} : it->second.choice;
}

void Offsets::setChoice(const std::string& trackId, const Choice& c) {
    if (trackId.empty()) return;
    std::lock_guard lock(mutex_);
    loadLocked();
    std::string dropFile;   // a picked file nothing uses any more
    if (const auto it = choices_.find(trackId); it != choices_.end() && it->second.choice.kind == Choice::Kind::File &&
                                                 !(c.kind == Choice::Kind::File && c.file == it->second.choice.file))
        dropFile = it->second.choice.file;
    if (c.kind == Choice::Kind::Auto) choices_.erase(trackId);
    else choices_[trackId] = {c, nowUnix()};
    while (choices_.size() > kMaxEntries) {
        auto oldest = std::min_element(choices_.begin(), choices_.end(),
                                       [](const auto& a, const auto& b) { return a.second.at < b.second.at; });
        if (oldest->second.choice.kind == Choice::Kind::File) {
            std::error_code ec;
            fs::remove(fileDir() / oldest->second.choice.file, ec);
        }
        choices_.erase(oldest);
    }
    saveLocked();
    if (!dropFile.empty()) {
        std::error_code ec;
        fs::remove(fileDir() / dropFile, ec);
    }
}

std::string Offsets::importFile(const std::string& trackId, const fs::path& source) {
    if (trackId.empty() || !readLyricsFile(source)) return {};
    std::ifstream in(source, std::ios::binary);
    if (!in) return {};
    return storeText(trackId, decodeText(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>())));
}

std::string Offsets::storeText(const std::string& trackId, const std::string& text) {
    if (trackId.empty() || text.size() > (1u << 20)) return {};
    if (const Lyrics l = parseLrc(text); l.lines.empty() || !plausible(l)) return {};
    std::string name;
    for (char c : trackId)
        name.push_back((isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_') ? c : '_');
    name += ".lrc";
    const fs::path dir = fileDir();
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path target = dir / name;
    auto tmp = target;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return {};
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) return {};
    }
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return {};
    }
    return name;
}

} // namespace st::lyrics
