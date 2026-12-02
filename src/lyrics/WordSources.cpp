// Word-level lyrics sources: TTML / KRC / YRC parsers, matching, the sources' order and the requests. See WordSources.h.
#include "lyrics/WordSources.h"

#include "core/Http.h"
#include "core/Inflate.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "lyrics/LyricSearch.h"

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace st::lyrics {

using json = nlohmann::json;
namespace yh = YoutubeExplode::Http;
using YoutubeExplode::CancellationToken;
using Kind = ProviderResult::Kind;

namespace {

constexpr const char* kUa = "ShadeTube/0.13";

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n\v\f");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n\v\f");
    return s.substr(b, e - b + 1);
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool blank(std::string_view s) { return trim(s).empty(); }

// Runs of whitespace -> one space (TTML text nodes; the outer ones are trimmed by the caller).
std::string collapse(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool space = false;
    for (char c : s) {
        if (isSpace(c)) {
            space = true;
            continue;
        }
        if (space) out.push_back(' ');
        space = false;
        out.push_back(c);
    }
    if (space) out.push_back(' ');
    return out;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | cp >> 6));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | cp >> 12));
        out.push_back(static_cast<char>(0x80 | (cp >> 6 & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | cp >> 18));
        out.push_back(static_cast<char>(0x80 | (cp >> 12 & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp >> 6 & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// XML / HTML character references: the five named ones and numeric ones; anything else stays as written.
std::string decodeEntities(std::string_view s) {
    if (s.find('&') == std::string_view::npos) return std::string(s);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        const auto semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 10) {
            out.push_back('&');
            continue;
        }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (ent == "nbsp") out.push_back(' ');
        else if (ent.size() > 1 && ent[0] == '#') {
            const bool hex = ent[1] == 'x' || ent[1] == 'X';
            const std::string digits(ent.substr(hex ? 2 : 1));
            char* end = nullptr;
            const unsigned long cp = std::strtoul(digits.c_str(), &end, hex ? 16 : 10);
            if (digits.empty() || *end) {
                out.append(s.substr(i, semi - i + 1));
            } else {
                appendUtf8(out, static_cast<uint32_t>(cp));
            }
        } else {
            out.append(s.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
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

// ---- A small XML scanner (enough for TTML: tags, attributes, text, comments, CDATA) -----------------------------

struct XmlTok {
    enum Kind { Start, End, Text, Eof } kind = Eof;
    std::string_view name;    // with its prefix ("ttm:agent")
    std::string_view attrs;   // the raw attribute text
    bool selfClosing = false;
    std::string text;         // Text: decoded
};

class XmlScan {
public:
    explicit XmlScan(std::string_view s) : s_(s) {}

    XmlTok next() {
        XmlTok t;
        while (p_ < s_.size()) {
            if (s_[p_] != '<') {
                auto e = s_.find('<', p_);
                if (e == std::string_view::npos) e = s_.size();
                t.kind = XmlTok::Text;
                t.text = decodeEntities(s_.substr(p_, e - p_));
                p_ = e;
                return t;
            }
            if (s_.compare(p_, 4, "<!--") == 0) {
                skipPast("-->", 4);
                continue;
            }
            if (s_.compare(p_, 9, "<![CDATA[") == 0) {
                const auto e = s_.find("]]>", p_ + 9);
                t.kind = XmlTok::Text;
                t.text = std::string(s_.substr(p_ + 9, (e == std::string_view::npos ? s_.size() : e) - p_ - 9));
                p_ = e == std::string_view::npos ? s_.size() : e + 3;
                return t;
            }
            if (p_ + 1 < s_.size() && (s_[p_ + 1] == '?' || s_[p_ + 1] == '!')) {
                skipPast(">", 1);
                continue;
            }
            // A tag: up to the '>' outside quoted attribute values.
            size_t e = p_ + 1;
            char quote = 0;
            for (; e < s_.size(); ++e) {
                if (quote) {
                    if (s_[e] == quote) quote = 0;
                } else if (s_[e] == '"' || s_[e] == '\'') {
                    quote = s_[e];
                } else if (s_[e] == '>') {
                    break;
                }
            }
            std::string_view inner = s_.substr(p_ + 1, std::min(e, s_.size()) - p_ - 1);
            p_ = e < s_.size() ? e + 1 : s_.size();
            if (!inner.empty() && inner[0] == '/') {
                t.kind = XmlTok::End;
                t.name = trim(inner.substr(1));
                return t;
            }
            if (!inner.empty() && inner.back() == '/') {
                t.selfClosing = true;
                inner.remove_suffix(1);
            }
            size_t n = 0;
            while (n < inner.size() && !isSpace(inner[n])) ++n;
            t.kind = XmlTok::Start;
            t.name = inner.substr(0, n);
            t.attrs = inner.substr(n);
            return t;
        }
        return t;
    }

private:
    void skipPast(std::string_view end, size_t from) {
        const auto e = s_.find(end, p_ + from);
        p_ = e == std::string_view::npos ? s_.size() : e + end.size();
    }
    std::string_view s_;
    size_t p_ = 0;
};

// The attribute `key` ("begin", "ttm:agent") of a tag's attribute text; nullopt when it has none.
std::optional<std::string> attr(std::string_view attrs, std::string_view key) {
    size_t i = 0;
    while (i < attrs.size()) {
        while (i < attrs.size() && isSpace(attrs[i])) ++i;
        const size_t ns = i;
        while (i < attrs.size() && attrs[i] != '=' && !isSpace(attrs[i])) ++i;
        const std::string_view name = attrs.substr(ns, i - ns);
        while (i < attrs.size() && isSpace(attrs[i])) ++i;
        if (i >= attrs.size() || attrs[i] != '=') {
            if (name.empty()) ++i;
            continue;
        }
        ++i;
        while (i < attrs.size() && isSpace(attrs[i])) ++i;
        if (i >= attrs.size()) break;
        const char q = attrs[i];
        size_t vs = i, ve = i;
        if (q == '"' || q == '\'') {
            vs = i + 1;
            ve = attrs.find(q, vs);
            if (ve == std::string_view::npos) ve = attrs.size();
            i = ve + 1;
        } else {
            while (ve < attrs.size() && !isSpace(attrs[ve])) ++ve;
            i = ve;
        }
        if (name == key) return decodeEntities(attrs.substr(vs, ve - vs));
    }
    return std::nullopt;
}

// TTML clock times: "h:mm:ss.fff", "m:ss.fff", "ss.fff", optionally with an "s" ("12.5s") -> ms; -1 = none / bad.
int clockMs(const std::optional<std::string>& v) {
    if (!v) return -1;
    std::string_view s = trim(*v);
    if (!s.empty() && s.back() == 's' && s.find(':') == std::string_view::npos) s.remove_suffix(1);
    if (s.empty()) return -1;
    double total = 0;
    size_t start = 0;
    int parts = 0;
    while (true) {
        const auto colon = s.find(':', start);
        const std::string part(s.substr(start, colon == std::string_view::npos ? std::string_view::npos : colon - start));
        if (part.empty()) return -1;
        for (char c : part)
            if (!isDigit(c) && c != '.') return -1;
        total = total * 60 + std::atof(part.c_str());
        if (++parts > 3) return -1;
        if (colon == std::string_view::npos) break;
        start = colon + 1;
    }
    return static_cast<int>(std::lround(total * 1000));
}

// The words of a line or a background part: whitespace collapsed, empty pieces dropped, outer spaces trimmed.
void tidyWords(std::vector<Word>& words) {
    for (auto& w : words) w.text = collapse(w.text);
    std::erase_if(words, [](const Word& w) { return w.text.empty(); });
    // A piece that is only a space belongs to the word before it.
    for (size_t i = 1; i < words.size();) {
        if (blank(words[i].text)) {
            words[i - 1].text += ' ';
            words.erase(words.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    if (!words.empty() && blank(words.front().text)) words.erase(words.begin());
    if (words.empty()) return;
    auto& head = words.front().text;
    head.erase(0, head.find_first_not_of(' '));
    auto& tail = words.back().text;
    tail.erase(tail.find_last_not_of(' ') + 1);
    std::erase_if(words, [](const Word& w) { return w.text.empty(); });
}

std::string joinWords(const std::vector<Word>& words) {
    std::string s;
    for (const auto& w : words) s += w.text;
    return s;
}

// "(Back to let you know)" -> "Back to let you know": the parentheses the sources put around background vocals.
void stripParens(std::vector<Word>& words) {
    if (words.empty()) return;
    auto& head = words.front().text;
    auto& tail = words.back().text;
    if (!head.empty() && head.front() == '(' && !tail.empty() && tail.back() == ')') {
        head.erase(0, 1);
        words.back().text.pop_back();
        std::erase_if(words, [](const Word& w) { return w.text.empty(); });
    }
}

std::string stripParens(std::string s) {
    const std::string_view t = trim(s);
    if (t.size() >= 2 && t.front() == '(' && t.back() == ')') return std::string(trim(t.substr(1, t.size() - 2)));
    return std::string(t);
}

// ---- KRC / YRC lines -------------------------------------------------------------------------------------------

// "<a,b,c>" (KRC) or "(a,b,c)" (YRC) at s[i]: the first two numbers and the tag's length; nullopt = not such a tag.
struct WordTag {
    int a = 0, b = 0;
    size_t len = 0;
};
std::optional<WordTag> wordTag(std::string_view s, size_t i, char open, char close) {
    if (i >= s.size() || s[i] != open) return std::nullopt;
    WordTag t;
    int nums[3] = {0, 0, 0};
    int n = 0;
    size_t j = i + 1;
    bool digits = false;
    for (; j < s.size() && j - i < 40; ++j) {
        const char c = s[j];
        if (isDigit(c)) {
            if (n < 3) nums[n] = nums[n] * 10 + (c - '0');
            digits = true;
        } else if (c == ',' && digits) {
            ++n;
            digits = false;
        } else if (c == '-' && !digits) {
            continue;   // a negative third field ("<0,100,-1>") happens
        } else if (c == close && digits && n >= 1) {
            t.a = nums[0];
            t.b = nums[1];
            t.len = j - i + 1;
            return t;
        } else {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// One "[start,dur]..." line of KRC / YRC: words between word tags; `relative` = word times count from the line start.
std::optional<Line> wordLine(std::string_view l, char open, char close, bool relative) {
    if (l.empty() || l[0] != '[') return std::nullopt;
    const auto end = l.find(']');
    if (end == std::string_view::npos) return std::nullopt;
    const auto head = wordTag(l.substr(0, end + 1), 0, '[', ']');
    if (!head) return std::nullopt;
    Line line;
    line.timeMs = head->a;
    line.endMs = head->a + head->b;
    std::string_view rest = l.substr(end + 1);
    std::string loose;   // text before the first word tag
    size_t i = 0;
    while (i < rest.size()) {
        if (auto t = wordTag(rest, i, open, close)) {
            const int start = relative ? line.timeMs + t->a : t->a;
            line.words.push_back({start, {}, start + t->b});
            i += t->len;
            continue;
        }
        if (line.words.empty()) loose.push_back(rest[i]);
        else line.words.back().text.push_back(rest[i]);
        ++i;
    }
    for (auto& w : line.words) w.text = decodeEntities(w.text);
    if (!blank(loose)) line.words.insert(line.words.begin(), Word{line.timeMs, decodeEntities(loose), -1});
    tidyWords(line.words);
    line.text = joinWords(line.words);
    if (line.words.size() == 1 && line.words[0].endMs < 0) line.words.clear();
    return line;
}

bool hasAsciiLetter(std::string_view s) {
    return std::any_of(s.begin(), s.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); });
}

std::vector<std::string> words(const std::string& folded) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < folded.size()) {
        const auto sp = folded.find(' ', i);
        const auto e = sp == std::string::npos ? folded.size() : sp;
        if (e > i) out.push_back(folded.substr(i, e - i));
        i = e + 1;
    }
    return out;
}

// `shorter` is `longer`, or the start of it by whole words.
bool wordPrefix(const std::string& shorter, const std::string& longer) {
    if (shorter.empty() || shorter.size() > longer.size()) return false;
    return longer.compare(0, shorter.size(), shorter) == 0 && (longer.size() == shorter.size() || longer[shorter.size()] == ' ');
}

// `needle` appears in `hay` as whole words.
bool wordContains(const std::string& hay, const std::string& needle) {
    if (needle.empty()) return false;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) {
        const bool startOk = at == 0 || hay[at - 1] == ' ';
        const size_t e = at + needle.size();
        if (startOk && (e == hay.size() || hay[e] == ' ')) return true;
    }
    return false;
}

std::string dropThe(std::string s) {
    if (s.rfind("the ", 0) == 0) s.erase(0, 4);
    return s;
}

// Version words: a candidate and the song must agree on them ("Blinding Lights" is not "Blinding Lights (Live)").
unsigned versionFlags(const std::string& title) {
    static const std::vector<std::pair<const char*, unsigned>> kWords = {
        {"live", 1},      {"remix", 2},     {"remixed", 2},  {"rmx", 2},       {"acoustic", 4}, {"unplugged", 4},
        {"instrumental", 8}, {"karaoke", 8}, {"inst", 8},    {"cover", 16},    {"sped", 32},    {"speed", 32},
        {"nightcore", 32}, {"slowed", 64},  {"reverb", 64},  {"acapella", 128}, {"cappella", 128}, {"8d", 256},
    };
    unsigned f = 0;
    for (const auto& w : words(foldTitle(title, false)))
        for (const auto& [k, bit] : kWords)
            if (w == k) f |= bit;
    return f;
}

std::vector<std::string> splitArtists(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        const auto t = trim(cur);
        if (!t.empty()) out.emplace_back(t);
        cur.clear();
    };
    for (size_t i = 0; i < s.size(); ++i) {
        const std::string_view rest = std::string_view(s).substr(i);
        bool sep = false;
        for (std::string_view w : {",", "&", ";", "/", "\xE3\x80\x81" /* 、 */, " feat. ", " feat ", " ft. ", " featuring ",
                                   " x ", " X ", " with ", " vs. "}) {
            if (rest.substr(0, w.size()) == w) {
                flush();
                i += w.size() - 1;
                sep = true;
                break;
            }
        }
        if (!sep) cur.push_back(s[i]);
    }
    flush();
    return out;
}

// ---- Requests ------------------------------------------------------------------------------------------------

std::mutex g_transportMutex;
Transport g_transport;

Transport transport() {
    std::lock_guard lock(g_transportMutex);
    return g_transport;
}

// Spaces out the requests to one source (a planted transport: no waiting).
void pace(const std::string& key, int gapMs, const CancellationToken& ct) {
    if (transport()) return;
    using Clock = std::chrono::steady_clock;
    static std::mutex m;
    static std::map<std::string, Clock::time_point> nextAt;
    Clock::time_point at;
    {
        std::lock_guard lock(m);
        auto& n = nextAt[key];
        at = std::max(Clock::now(), n);
        n = at + std::chrono::milliseconds(gapMs);
    }
    while (Clock::now() < at) {
        ct.throwIfCancellationRequested();
        std::this_thread::sleep_for(std::min<Clock::duration>(at - Clock::now(), std::chrono::milliseconds(50)));
    }
}

yh::Headers jsonHeaders() { return {{"User-Agent", kUa}, {"Accept", "application/json"}}; }

std::string jstr(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
    return {};
}

int64_t jint(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) return 0;
    if (it->is_number_integer()) return it->get<int64_t>();
    if (it->is_number()) return static_cast<int64_t>(it->get<double>());
    if (it->is_string()) return std::atoll(it->get<std::string>().c_str());
    return 0;
}

// An HTTP status -> what it means for the chain: an answer to read, "none" (cached as tried) or a failure (asked again).
enum class Status { Ok, None, Fail };
Status classify(int code, std::initializer_list<int> none = {404}) {
    if (code == 200) return Status::Ok;
    for (int n : none)
        if (code == n) return Status::None;
    return Status::Fail;
}

std::string base64Decode(std::string_view in) {
    static const auto table = [] {
        std::array<int8_t, 256> t{};
        t.fill(-1);
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) t[static_cast<uint8_t>(a[i])] = static_cast<int8_t>(i);
        t['-'] = 62;
        t['_'] = 63;
        return t;
    }();
    std::string out;
    out.reserve(in.size() * 3 / 4);
    uint32_t buf = 0;
    int bits = 0;
    for (char c : in) {
        const int v = table[static_cast<uint8_t>(c)];
        if (v < 0) continue;   // '=', whitespace
        buf = buf << 6 | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>(buf >> bits & 0xFF));
        }
    }
    return out;
}

// ---- The sources ---------------------------------------------------------------------------------------------

ProviderResult found(Lyrics l, const char* source) {
    l.source = source;
    return {Kind::Found, std::move(l)};
}

// BetterLyrics: Apple's TTML for songs in its cache. 401 = not cached (only clients with a key may fill it).
ProviderResult betterLyrics(const Query& q, const CancellationToken& ct, SearchHit* hit = nullptr) {
    if (q.title.empty()) return {Kind::NotFound, {}};
    std::string query = "s=" + http::urlEncode(q.title) + "&a=" + http::urlEncode(q.artist);
    if (!q.album.empty()) query += "&al=" + http::urlEncode(q.album);
    if (q.durationSec > 0) query += "&d=" + std::to_string(q.durationSec);
    yh::HttpResponse resp;
    for (const char* host : {"https://api.betterlyrics.org", "https://lyrics-api.boidu.dev"}) {
        pace(kSourceBetterLyrics, 1000, ct);
        try {
            resp = sourceGet(std::string(host) + "/getLyrics?" + query, jsonHeaders(), ct);
        } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
            ST_LOG_WARN("lyrics", "betterlyrics ({}) failed: {}", host, e.what());
            resp = {};
        }
        if (resp.statusCode != 0 && resp.statusCode < 500) break;   // an answer; else the other host
    }
    switch (classify(resp.statusCode, {404, 401})) {
    case Status::None: return {Kind::NotFound, {}};
    case Status::Fail:
        ST_LOG_WARN("lyrics", "betterlyrics HTTP {} for '{}'", resp.statusCode, q.title);
        return {Kind::Failed, {}};
    case Status::Ok: break;
    }
    const json j = json::parse(resp.body, nullptr, false);
    const std::string ttml = j.is_object() ? jstr(j, "ttml") : std::string();
    int durMs = 0;
    auto l = ttml.empty() ? std::nullopt : parseTtml(ttml, &durMs);
    if (!l) return {Kind::NotFound, {}};
    // The cache is looked up by name: a recording of another length is another version.
    if (q.durationSec > 0 && durMs > 0 && std::abs(durMs - q.durationSec * 1000) > (kMatchToleranceSec + 2) * 1000) {
        ST_LOG_INFO("lyrics", "betterlyrics: '{}' is {} ms long, the track {} s", q.title, durMs, q.durationSec);
        return {Kind::NotFound, {}};
    }
    if (hit) {
        hit->title = q.title;
        hit->artist = q.artist;
        hit->album = q.album;
        hit->durationSec = durMs > 0 ? (durMs + 500) / 1000 : q.durationSec;
    }
    return found(std::move(*l), kSourceBetterLyrics);
}

struct AppleSong {
    int64_t id = 0;
    Candidate c;
};

// `country`: the catalog ("" = the US one).
std::optional<std::vector<AppleSong>> itunesSearch(const std::string& term, const std::string& country,
                                                   const CancellationToken& ct) {
    pace("itunes", 500, ct);
    std::string url = "https://itunes.apple.com/search?term=" + http::urlEncode(term) + "&entity=song&limit=10";
    if (!country.empty()) url += "&country=" + country;
    const auto resp = sourceGet(url, jsonHeaders(), ct);
    if (classify(resp.statusCode) != Status::Ok) {
        ST_LOG_WARN("lyrics", "itunes search HTTP {}", resp.statusCode);
        return std::nullopt;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object()) return std::nullopt;
    std::vector<AppleSong> out;
    if (const auto it = j.find("results"); it != j.end() && it->is_array()) {
        for (const auto& r : *it) {
            if (!r.is_object() || jstr(r, "kind") != "song") continue;
            AppleSong s;
            s.id = jint(r, "trackId");
            s.c = {jstr(r, "trackName"), jstr(r, "artistName"), jstr(r, "collectionName"), static_cast<int>(jint(r, "trackTimeMillis"))};
            if (s.id > 0) out.push_back(std::move(s));
        }
    }
    return out;
}

// The catalog the song's letters point to: kana = Japan, Hangul = Korea, Han alone = Taiwan, Cyrillic = Russia,
// Turkish letters = Turkey; "" = nothing particular.
std::string scriptStorefront(const std::string& text) {
    bool han = false, cyr = false;
    for (const wchar_t cp : toWide(text)) {   // every range below is in the BMP
        if ((cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF)) return "jp";
        if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F)) return "kr";
        if (cp >= 0x4E00 && cp <= 0x9FFF) han = true;
        if (cp >= 0x0400 && cp <= 0x04FF) cyr = true;
        if (cp == 0x011E || cp == 0x011F || cp == 0x0130 || cp == 0x0131 || cp == 0x015E || cp == 0x015F) return "tr";
    }
    return han ? "tw" : cyr ? "ru" : "";
}

// The catalogs to look in, in order: the song's letters', the US one, the app language's.
std::vector<std::string> storefronts(const Query& q) {
    std::vector<std::string> out;
    for (std::string c : {scriptStorefront(q.title + " " + q.artist), std::string(), q.storefront}) {
        if (c == "us") c.clear();
        if (std::find(out.begin(), out.end(), c) == out.end()) out.push_back(c);
    }
    return out;
}

// Paxsenix: Apple Music's TTML by the song's Apple id.
ProviderResult paxsenix(int64_t appleId, const CancellationToken& ct) {
    pace(kSourceApple, 2000, ct);
    const auto resp = sourceGet("https://lyrics.paxsenix.org/apple-music/lyrics?id=" + std::to_string(appleId), jsonHeaders(), ct);
    switch (classify(resp.statusCode)) {
    case Status::None: return {Kind::NotFound, {}};
    case Status::Fail:
        ST_LOG_WARN("lyrics", "paxsenix HTTP {} for {}", resp.statusCode, appleId);
        return {Kind::Failed, {}};
    case Status::Ok: break;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object()) return {Kind::Failed, {}};
    const std::string ttml = jstr(j, "ttmlContent");
    auto l = ttml.empty() ? std::nullopt : parseTtml(ttml);
    if (!l) return {Kind::NotFound, {}};
    return found(std::move(*l), kSourceApple);
}

struct KugouCandidate {
    std::string id, key;
    Candidate c, swapped;   // KuGou often names the song as the singer and the other way round
};

std::optional<std::vector<KugouCandidate>> kugouSearch(const std::string& keyword, int durationSec, const CancellationToken& ct) {
    pace(kSourceKugou, 500, ct);
    std::string url = "https://lyrics.kugou.com/search?ver=1&man=yes&client=pc&keyword=" + http::urlEncode(keyword);
    if (durationSec > 0) url += "&duration=" + std::to_string(durationSec * 1000);
    url += "&hash=";
    const auto resp = sourceGet(url, jsonHeaders(), ct);
    if (classify(resp.statusCode) != Status::Ok) {
        ST_LOG_WARN("lyrics", "kugou search HTTP {}", resp.statusCode);
        return std::nullopt;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object()) return std::nullopt;
    std::vector<KugouCandidate> out;
    if (const auto it = j.find("candidates"); it != j.end() && it->is_array()) {
        for (const auto& r : *it) {
            if (!r.is_object()) continue;
            KugouCandidate k;
            k.id = jstr(r, "id");
            k.key = jstr(r, "accesskey");
            int64_t d = jint(r, "duration");
            if (d > 0 && d < 10000) d *= 1000;   // seconds in this API, milliseconds in others
            k.c = {jstr(r, "song"), jstr(r, "singer"), {}, static_cast<int>(d)};
            k.swapped = {k.c.artist, k.c.title, {}, k.c.durationMs};
            if (!k.id.empty() && !k.key.empty()) out.push_back(std::move(k));
        }
    }
    return out;
}

ProviderResult kugouDownload(const KugouCandidate& k, const CancellationToken& ct) {
    pace(kSourceKugou, 500, ct);
    const auto resp = sourceGet("https://lyrics.kugou.com/download?ver=1&client=pc&id=" + http::urlEncode(k.id) +
                                    "&accesskey=" + http::urlEncode(k.key) + "&fmt=krc&charset=utf8",
                                jsonHeaders(), ct);
    switch (classify(resp.statusCode)) {
    case Status::None: return {Kind::NotFound, {}};
    case Status::Fail: return {Kind::Failed, {}};
    case Status::Ok: break;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object()) return {Kind::Failed, {}};
    const std::string bytes = base64Decode(jstr(j, "content"));
    std::optional<Lyrics> l;
    if (auto text = decryptKrc(bytes)) l = parseKrc(*text);
    else if (jstr(j, "fmt") == "lrc" && !bytes.empty()) l = parseLrc(bytes);
    if (!l || (l->lines.empty() && !l->instrumental)) return {Kind::NotFound, {}};
    return found(std::move(*l), kSourceKugou);
}

struct NeteaseSong {
    int64_t id = 0;
    Candidate c;
    std::vector<std::string> otherTitles;   // its aliases / translated names
};

std::optional<std::vector<NeteaseSong>> neteaseSearch(const std::string& text, const CancellationToken& ct) {
    pace(kSourceNetease, 1000, ct);
    auto headers = jsonHeaders();
    headers.push_back({"Referer", "https://music.163.com/"});
    const auto resp = sourceGet("https://music.163.com/api/cloudsearch/pc?s=" + http::urlEncode(text) + "&type=1&limit=10&offset=0",
                                headers, ct);
    if (classify(resp.statusCode) != Status::Ok) {
        ST_LOG_WARN("lyrics", "netease search HTTP {}", resp.statusCode);
        return std::nullopt;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object() || jint(j, "code") != 200) {
        ST_LOG_WARN("lyrics", "netease search refused (code {})", j.is_object() ? jint(j, "code") : 0);
        return std::nullopt;
    }
    std::vector<NeteaseSong> out;
    const auto res = j.find("result");
    if (res == j.end() || !res->is_object()) return out;
    const auto songs = res->find("songs");
    if (songs == res->end() || !songs->is_array()) return out;
    for (const auto& s : *songs) {
        if (!s.is_object()) continue;
        NeteaseSong n;
        n.id = jint(s, "id");
        n.c.title = jstr(s, "name");
        if (const auto ar = s.find("ar"); ar != s.end() && ar->is_array()) {
            for (const auto& a : *ar)
                if (a.is_object()) n.c.artist += (n.c.artist.empty() ? "" : ", ") + jstr(a, "name");
        }
        if (const auto al = s.find("al"); al != s.end() && al->is_object()) n.c.album = jstr(*al, "name");
        n.c.durationMs = static_cast<int>(jint(s, "dt"));
        for (const char* key : {"alia", "tns"}) {
            if (const auto a = s.find(key); a != s.end() && a->is_array())
                for (const auto& t : *a)
                    if (t.is_string()) n.otherTitles.push_back(t.get<std::string>());
        }
        if (n.id > 0) out.push_back(std::move(n));
    }
    return out;
}

ProviderResult neteaseLyrics(const NeteaseSong& song, const CancellationToken& ct) {
    pace(kSourceNetease, 1000, ct);
    auto headers = jsonHeaders();
    headers.push_back({"Referer", "https://music.163.com/"});
    const auto resp = sourceGet("https://music.163.com/api/song/lyric/v1?id=" + std::to_string(song.id) +
                                    "&lv=-1&kv=-1&tv=-1&rv=-1&yv=-1&ytv=-1&yrv=-1",
                                headers, ct);
    switch (classify(resp.statusCode)) {
    case Status::None: return {Kind::NotFound, {}};
    case Status::Fail: return {Kind::Failed, {}};
    case Status::Ok: break;
    }
    const json j = json::parse(resp.body, nullptr, false);
    if (!j.is_object()) return {Kind::Failed, {}};
    if (j.value("pureMusic", false)) {
        Lyrics l;
        l.instrumental = true;
        return found(std::move(l), kSourceNetease);
    }
    auto text = [&](const char* key) {
        const auto it = j.find(key);
        return it != j.end() && it->is_object() ? jstr(*it, "lyric") : std::string();
    };
    std::optional<Lyrics> l;
    if (const std::string yrc = text("yrc"); !blank(yrc)) l = parseYrc(yrc);
    if (!l) {
        if (const std::string lrc = text("lrc"); !blank(lrc)) {
            Lyrics line = parseLrc(lrc);
            dropCredits(line, song.c.title, song.c.artist);
            if (!line.lines.empty() || line.instrumental) l = std::move(line);
        }
    }
    if (!l) return {Kind::NotFound, {}};
    return found(std::move(*l), kSourceNetease);
}

int neteaseScore(const Query& q, const NeteaseSong& s) {
    int best = matchScore(q, s.c);
    for (const auto& t : s.otherTitles) best = std::max(best, matchScore(q, {t, s.c.artist, s.c.album, s.c.durationMs}));
    return best;
}

// The candidates in order: the closest match first (`text` empty: the song itself, others dropped), else by how close
// their length is to the song's.
template <class T, class Score>
std::vector<size_t> rank(const std::vector<T>& list, const std::string& text, int durationSec, Score score) {
    std::vector<std::pair<int, size_t>> order;
    for (size_t i = 0; i < list.size(); ++i) {
        int s = 0;
        if (text.empty()) {
            s = score(list[i]);
            if (s < 0) continue;
        } else if (durationSec > 0) {
            const int d = list[i].c.durationMs;
            s = d > 0 ? -std::abs(d - durationSec * 1000) / 1000 : -1000;
        }
        order.push_back({s, i});
    }
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<size_t> out;
    for (const auto& [s, i] : order) out.push_back(i);
    return out;
}

} // namespace

// ---- Sources and order -------------------------------------------------------------------------------------------

const std::vector<SourceInfo>& knownSources() {
    static const std::vector<SourceInfo> v{
        {kSourceBetterLyrics, true, true}, {kSourceApple, true, true}, {kSourceLrclib, false, true},
        {kSourceSpotify, false, true},     {kSourceKugou, true, true}, {kSourceNetease, true, false},
    };
    return v;
}

bool isWordSource(std::string_view id) {
    return id == kSourceBetterLyrics || id == kSourceApple || id == kSourceKugou || id == kSourceNetease;
}

std::vector<SourceSetting> parseSourceOrder(std::string_view setting) {
    const auto& known = knownSources();
    auto knownIndex = [&](std::string_view id) -> int {
        for (size_t i = 0; i < known.size(); ++i)
            if (id == known[i].id) return static_cast<int>(i);
        return -1;
    };
    std::vector<SourceSetting> out;
    size_t start = 0;
    while (start <= setting.size()) {
        auto comma = setting.find(',', start);
        if (comma == std::string_view::npos) comma = setting.size();
        std::string_view tok = trim(setting.substr(start, comma - start));
        start = comma + 1;
        if (tok.empty()) continue;
        const bool on = tok[0] != '-';
        if (!on) tok = trim(tok.substr(1));
        if (knownIndex(tok) < 0) continue;
        if (std::any_of(out.begin(), out.end(), [&](const SourceSetting& s) { return s.id == tok; })) continue;
        out.push_back({std::string(tok), on});
    }
    for (size_t i = 0; i < known.size(); ++i) {
        if (std::any_of(out.begin(), out.end(), [&](const SourceSetting& s) { return s.id == known[i].id; })) continue;
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(std::min(i, out.size())), {known[i].id, known[i].defaultOn});
    }
    return out;
}

std::string formatSourceOrder(const std::vector<SourceSetting>& order) {
    std::string s;
    for (const auto& o : order) {
        if (!s.empty()) s += ',';
        if (!o.on) s += '-';
        s += o.id;
    }
    return s;
}

std::vector<std::string> enabledSources(std::string_view setting) {
    std::vector<std::string> out;
    for (const auto& s : parseSourceOrder(setting))
        if (s.on) out.push_back(s.id);
    return out;
}

std::vector<std::string> defaultOrder() { return enabledSources({}); }

// ---- TTML ----------------------------------------------------------------------------------------------------------

std::optional<Lyrics> parseTtml(std::string_view xml, int* durationMs) {
    if (durationMs) *durationMs = 0;
    XmlScan sc(xml);
    Lyrics out;
    std::string timing = "Word";
    std::map<std::string, Voice> agents;
    int persons = 0;
    // Translations in the head: language -> line key -> text.
    std::map<std::string, std::map<std::string, std::string>> trans;
    std::string transLang, textKey, textBuf;
    bool inTranslation = false, inText = false;
    int textSkip = 0;   // depth of background spans inside a translation's text

    enum class Frame { Other, Word, Bg, BgWord, Skip };
    bool inP = false;
    std::string divAgent;
    Line line;
    std::string loose, bgLoose, key;
    std::vector<Frame> frames;
    std::vector<std::string> keys;   // itunes:key of each line

    auto inSkip = [&] { return std::find(frames.begin(), frames.end(), Frame::Skip) != frames.end(); };
    auto inBg = [&] { return std::find(frames.begin(), frames.end(), Frame::Bg) != frames.end(); };
    auto inWord = [&] {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            if (*it == Frame::Word || *it == Frame::BgWord) return *it;
        return Frame::Other;
    };

    auto voiceOf = [&](const std::string& id) {
        if (const auto it = agents.find(id); it != agents.end()) return it->second;
        if (id == "v2") return Voice::Two;
        if (id == "v1000") return Voice::Both;
        return Voice::One;
    };

    auto finishLine = [&] {
        tidyWords(line.words);
        tidyWords(line.bg);
        stripParens(line.bg);
        line.text = line.words.empty() ? std::string(trim(collapse(loose))) : joinWords(line.words);
        line.bgText = line.bg.empty() ? stripParens(collapse(bgLoose)) : joinWords(line.bg);
        if (line.timeMs < 0 && !line.words.empty()) line.timeMs = line.words.front().timeMs;
        if (!line.text.empty() || !line.bgText.empty()) {
            if (line.text.empty()) {   // only background vocals: they become the line
                line.text = std::move(line.bgText);
                line.words = std::move(line.bg);
                line.bgText.clear();
                line.bg.clear();
            }
            out.lines.push_back(std::move(line));
            keys.push_back(key);
        }
        line = {};
        loose.clear();
        bgLoose.clear();
        key.clear();
        frames.clear();
        inP = false;
    };

    for (XmlTok t = sc.next(); t.kind != XmlTok::Eof; t = sc.next()) {
        if (t.kind == XmlTok::Start) {
            const std::string_view n = t.name;
            if (n == "tt") {
                timing = attr(t.attrs, "itunes:timing").value_or("Word");
                out.language = attr(t.attrs, "xml:lang").value_or("");
            } else if (n == "ttm:agent") {
                const std::string id = attr(t.attrs, "xml:id").value_or("");
                const std::string type = attr(t.attrs, "type").value_or("person");
                if (!id.empty() && !agents.count(id)) {
                    if (type == "group") agents[id] = Voice::Both;
                    else if (type == "person") agents[id] = persons++ % 2 == 0 ? Voice::One : Voice::Two;
                    else agents[id] = Voice::One;
                }
            } else if (n == "body") {
                if (durationMs) *durationMs = std::max(0, clockMs(attr(t.attrs, "dur")));
            } else if (n == "translation") {
                inTranslation = !t.selfClosing;
                transLang = attr(t.attrs, "xml:lang").value_or("");
            } else if (n == "text" && inTranslation && !t.selfClosing) {
                inText = true;
                textKey = attr(t.attrs, "for").value_or("");
                textBuf.clear();
                textSkip = 0;
            } else if (n == "span" && inText) {
                if (textSkip || attr(t.attrs, "ttm:role").value_or("") == "x-bg") ++textSkip;
                if (t.selfClosing && textSkip) --textSkip;
            } else if (n == "div") {
                divAgent = attr(t.attrs, "ttm:agent").value_or("");
            } else if (n == "p") {
                if (inP) finishLine();
                inP = !t.selfClosing;
                line = {};
                line.timeMs = clockMs(attr(t.attrs, "begin"));
                line.endMs = clockMs(attr(t.attrs, "end"));
                line.voice = voiceOf(attr(t.attrs, "ttm:agent").value_or(divAgent));
                key = attr(t.attrs, "itunes:key").value_or("");
            } else if (n == "span" && inP) {
                const std::string role = attr(t.attrs, "ttm:role").value_or("");
                const auto begin = attr(t.attrs, "begin");
                Frame f = Frame::Other;
                if (inSkip()) f = Frame::Skip;
                else if (role == "x-bg") f = Frame::Bg;
                else if (role.rfind("x-", 0) == 0) f = Frame::Skip;   // x-translation, x-roman...
                else if (begin && inWord() == Frame::Other) {
                    const bool bg = inBg();
                    (bg ? line.bg : line.words).push_back({clockMs(begin), {}, clockMs(attr(t.attrs, "end"))});
                    f = bg ? Frame::BgWord : Frame::Word;
                }
                if (!t.selfClosing) frames.push_back(f);
            } else if (n == "br" && inP && !inSkip()) {
                if (const Frame w = inWord(); w != Frame::Other) (w == Frame::Word ? line.words : line.bg).back().text += ' ';
                else if (inBg()) bgLoose += ' ';
                else if (!line.words.empty()) line.words.back().text += ' ';
                else loose += ' ';
            }
        } else if (t.kind == XmlTok::End) {
            const std::string_view n = t.name;
            if (n == "p" && inP) finishLine();
            else if (n == "span" && inText && textSkip) --textSkip;
            else if (n == "span" && inP && !frames.empty()) frames.pop_back();
            else if (n == "div") divAgent.clear();
            else if (n == "text" && inText) {
                inText = false;
                if (!transLang.empty() && !textKey.empty()) trans[transLang][textKey] = std::string(trim(collapse(textBuf)));
            } else if (n == "translation") inTranslation = false;
        } else if (t.kind == XmlTok::Text) {
            if (inText) {
                if (!textSkip) textBuf += t.text;
                continue;
            }
            if (!inP || inSkip()) continue;
            const Frame w = inWord();
            if (w == Frame::Word) line.words.back().text += t.text;
            else if (w == Frame::BgWord) line.bg.back().text += t.text;
            else if (inBg()) {
                if (blank(t.text) && !line.bg.empty()) line.bg.back().text += ' ';
                else bgLoose += t.text;
            } else if (!line.words.empty()) {
                line.words.back().text += blank(t.text) ? std::string(" ") : t.text;
            } else {
                loose += t.text;
            }
        }
    }
    if (inP) finishLine();
    if (out.lines.empty()) return std::nullopt;

    if (timing == "None") {
        for (auto& l : out.lines) {
            l.timeMs = l.endMs = -1;
            l.words.clear();
            l.bg.clear();
        }
        out.synced = false;
    } else {
        if (timing == "Line") {   // spans, if any, are not word times
            for (auto& l : out.lines) {
                l.words.clear();
                l.bg.clear();
            }
        }
        // In time order (the background-only lines of some songs come late in the file).
        std::vector<size_t> idx(out.lines.size());
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return out.lines[a].timeMs < out.lines[b].timeMs; });
        std::vector<Line> lines;
        std::vector<std::string> sortedKeys;
        for (size_t i : idx) {
            lines.push_back(std::move(out.lines[i]));
            sortedKeys.push_back(keys[i]);
        }
        out.lines = std::move(lines);
        keys = std::move(sortedKeys);
        out.synced = std::all_of(out.lines.begin(), out.lines.end(), [](const Line& l) { return l.timeMs >= 0; });
        if (!out.synced)
            for (auto& l : out.lines) l.timeMs = -1;
    }
    for (auto& [lang, byKey] : trans) {
        std::vector<std::string> list;
        bool any = false;
        for (const auto& k : keys) {
            const auto it = byKey.find(k);
            list.push_back(it == byKey.end() ? std::string() : it->second);
            any = any || !list.back().empty();
        }
        if (any) out.translations[lang.substr(0, lang.find('-'))] = std::move(list);
    }
    return out;
}

// ---- KRC / YRC -----------------------------------------------------------------------------------------------------

std::optional<std::string> decryptKrc(std::string_view bytes) {
    static constexpr uint8_t kKey[16] = {0x40, 0x47, 0x61, 0x77, 0x5e, 0x32, 0x74, 0x47,
                                         0x51, 0x36, 0x31, 0x2d, 0xce, 0xd2, 0x6e, 0x69};
    if (bytes.size() < 10 || bytes.substr(0, 4) != "krc1") return std::nullopt;
    std::string z(bytes.substr(4));
    for (size_t i = 0; i < z.size(); ++i) z[i] = static_cast<char>(static_cast<uint8_t>(z[i]) ^ kKey[i % 16]);
    try {
        return inflateZlib(z, 4u << 20);
    } catch (const InflateError& e) {
        ST_LOG_WARN("lyrics", "krc: {}", e.what());
        return std::nullopt;
    }
}

std::optional<Lyrics> parseKrc(std::string_view text, std::string* title, std::string* artist) {
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    Lyrics out;
    std::string ti, ar;
    int offset = 0;
    for (auto raw : splitLines(text)) {
        const std::string_view l = trim(raw);
        if (l.size() < 3 || l[0] != '[') continue;
        if (auto line = wordLine(l, '<', '>', true)) {
            out.lines.push_back(std::move(*line));
            continue;
        }
        const auto close = l.find(']');
        const auto colon = l.find(':');
        if (close == std::string_view::npos || colon == std::string_view::npos || colon > close) continue;
        const std::string_view k = trim(l.substr(1, colon - 1)), v = trim(l.substr(colon + 1, close - colon - 1));
        if (k == "ti") ti = decodeEntities(v);
        else if (k == "ar") ar = decodeEntities(v);
        else if (k == "offset") offset = std::atoi(std::string(v).c_str());
    }
    if (title) *title = ti;
    if (artist) *artist = ar;
    for (auto& l : out.lines) {   // like LRC: a positive offset shows the lyrics sooner
        l.timeMs = std::max(0, l.timeMs - offset);
        if (l.endMs >= 0) l.endMs = std::max(0, l.endMs - offset);
        for (auto& w : l.words) {
            w.timeMs = std::max(0, w.timeMs - offset);
            if (w.endMs >= 0) w.endMs = std::max(0, w.endMs - offset);
        }
    }
    dropCredits(out, ti, ar);
    if (out.lines.empty() && !out.instrumental) return std::nullopt;
    std::stable_sort(out.lines.begin(), out.lines.end(), [](const Line& a, const Line& b) { return a.timeMs < b.timeMs; });
    out.synced = !out.lines.empty();
    return out;
}

std::optional<Lyrics> parseYrc(std::string_view text) {
    Lyrics out;
    for (auto raw : splitLines(text)) {
        const std::string_view l = trim(raw);
        if (l.empty() || l[0] == '{') continue;   // {"t":0,"c":[{"tx":"作词: "}...]}: credits
        if (auto line = wordLine(l, '(', ')', false)) out.lines.push_back(std::move(*line));
    }
    dropCredits(out, {}, {});
    if (out.lines.empty() && !out.instrumental) return std::nullopt;
    std::stable_sort(out.lines.begin(), out.lines.end(), [](const Line& a, const Line& b) { return a.timeMs < b.timeMs; });
    out.synced = !out.lines.empty();
    return out;
}

void dropCredits(Lyrics& l, const std::string& title, const std::string& artist) {
    static const char* kCjk[] = {"作词", "作曲", "编曲", "制作", "词", "曲", "演唱", "原唱", "翻唱", "混音", "母带", "和声",
                                 "录音", "监制", "出品", "发行", "企划", "统筹", "吉他", "贝斯", "鼓", "键盘", "弦乐", "人声",
                                 "配唱", "后期", "封面", "文案", "推广", "版权", "作詞", "編曲", "製作", "監製", "歌", "词曲"};
    static const char* kLatin[] = {"lyrics", "lyricist", "lyric", "composer", "composed", "written", "writer", "writers",
                                   "producer", "produced", "production", "arranger", "arranged", "arrangement", "mix",
                                   "mixed", "mixing", "master", "mastered", "mastering", "vocal", "vocals", "guitar",
                                   "bass", "drums", "keyboard", "keyboards", "recorded", "recording", "engineer",
                                   "programming", "publisher", "published", "music", "words", "op", "sp", "isrc",
                                   "copyright", "label", "executive", "a&r"};
    auto isCredit = [&](const std::string& text) {
        size_t colon = text.find(':');
        const size_t wide = text.find("\xEF\xBC\x9A");   // "："
        if (wide != std::string::npos && (colon == std::string::npos || wide < colon)) colon = wide;
        if (colon == std::string::npos || colon == 0 || colon > 40) return false;
        const std::string head(trim(std::string_view(text).substr(0, colon)));
        for (const char* k : kCjk)
            if (head.find(k) != std::string::npos) return true;
        std::string low;
        for (char c : head) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        for (const auto& w : words(low))
            for (const char* k : kLatin)
                if (w == k) return true;
        return false;
    };
    auto isTitleLine = [&](const std::string& text) {
        if (title.empty() && artist.empty()) return false;
        const std::string f = foldTitle(text, false), t = foldTitle(title, false), a = foldTitle(artist, false);
        if (f.empty()) return false;
        return f == t + " " + a || f == a + " " + t || (!t.empty() && f == t && text.find(" - ") != std::string::npos);
    };
    auto& lines = l.lines;
    // Leading credits (and the "title - artist" line KuGou opens with), then trailing ones.
    size_t first = 0;
    while (first < lines.size() &&
           (blank(lines[first].text) || isCredit(lines[first].text) || (first < 2 && isTitleLine(lines[first].text))))
        ++first;
    lines.erase(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(first));
    while (!lines.empty() && (blank(lines.back().text) || isCredit(lines.back().text))) lines.pop_back();
    // "纯音乐，请欣赏" ("instrumental, enjoy"): no lyrics.
    size_t textLines = 0;
    bool pure = false;
    for (const auto& x : lines) {
        if (blank(x.text)) continue;
        ++textLines;
        pure = pure || x.text.find("\xE7\xBA\xAF\xE9\x9F\xB3\xE4\xB9\x90") != std::string::npos;   // 纯音乐
    }
    if (pure && textLines <= 2) {
        lines.clear();
        l.instrumental = true;
    }
}

// ---- Matching ------------------------------------------------------------------------------------------------------

int matchScore(const Query& q, const Candidate& c) {
    // Title.
    std::string a = foldTitle(q.title, true), b = foldTitle(c.title, true);
    if (a.empty()) a = foldTitle(q.title, false);
    if (b.empty()) b = foldTitle(c.title, false);
    if (a.empty() || b.empty()) return -1;
    if (versionFlags(q.title) != versionFlags(c.title)) return -1;
    int title = -1;
    if (a == b) {
        title = 50;
    } else if (wordPrefix(a, b) || wordPrefix(b, a)) {
        title = 35;
    } else {
        const auto wa = words(a), wb = words(b);
        const std::set<std::string> sa(wa.begin(), wa.end()), sb(wb.begin(), wb.end());
        size_t common = 0;
        for (const auto& w : sa) common += sb.count(w);
        if (!sa.empty() && !sb.empty() && 2.0 * static_cast<double>(common) / static_cast<double>(sa.size() + sb.size()) >= 0.6)
            title = 25;
    }
    if (title < 0) return -1;

    // Length.
    int length = 5;
    if (q.durationSec > 0 && c.durationMs > 0) {
        const int diff = std::abs(q.durationSec * 1000 - c.durationMs);
        if (diff <= 1000) length = 20;
        else if (diff <= 2000) length = 15;
        else if (diff <= kMatchToleranceSec * 1000) length = 10;
        else return -1;
    }

    // Artist.
    std::vector<std::string> mine;
    for (const auto& x : q.artists.empty() ? std::vector<std::string>{q.artist} : q.artists)
        if (!foldTitle(x, false).empty()) mine.push_back(dropThe(foldTitle(x, false)));
    if (mine.empty()) return title + 10 + length;
    const std::string theirs = dropThe(foldTitle(c.artist, false));
    // A source without the artist, or writing it in another script ("米津玄師" / "Kenshi Yonezu"): only with the very
    // title and a close length.
    const bool weakOk = title == 50 && length >= 15;
    if (theirs.empty()) return weakOk ? title + 10 + length : -1;
    std::vector<std::string> parts{theirs};
    for (const auto& p : splitArtists(c.artist))
        if (auto f = dropThe(foldTitle(p, false)); !f.empty()) parts.push_back(std::move(f));
    for (const auto& m : mine) {
        if (wordContains(theirs, m)) return title + 30 + length;
        for (const auto& p : parts)
            if (p == m || wordPrefix(p, m) || wordPrefix(m, p)) return title + 30 + length;
    }
    const bool myLatin = std::any_of(mine.begin(), mine.end(), [](const std::string& m) { return hasAsciiLetter(m); });
    if (myLatin != hasAsciiLetter(theirs)) return weakOk ? title + 10 + length : -1;
    return -1;
}

// ---- Asking ----------------------------------------------------------------------------------------------------------

void setTransport(Transport t) {
    std::lock_guard lock(g_transportMutex);
    g_transport = std::move(t);
}

yh::HttpResponse sourceGet(const std::string& url, yh::Headers headers, const CancellationToken& ct) {
    if (auto t = transport()) return t(url, headers, ct);
    return http::get(url, std::move(headers), ct);
}

namespace {

// The song in the first catalog that has it (an Apple id is the same song in every catalog).
ProviderResult apple(const Query& q, const CancellationToken& ct) {
    bool failed = false;
    for (const auto& country : storefronts(q)) {
        const auto songs = itunesSearch(q.title + " " + q.artist, country, ct);
        if (!songs) {
            failed = true;
            continue;
        }
        const auto order = rank(*songs, {}, q.durationSec, [&](const AppleSong& s) { return matchScore(q, s.c); });
        if (!order.empty()) return paxsenix((*songs)[order.front()].id, ct);
    }
    return {failed ? Kind::Failed : Kind::NotFound, {}};
}

ProviderResult kugou(const Query& q, const CancellationToken& ct) {
    const auto list = kugouSearch(q.artist + " - " + q.title, q.durationSec, ct);   // KuGou wants "artist - title"
    if (!list) return {Kind::Failed, {}};
    const auto order = rank(*list, {}, q.durationSec,
                            [&](const KugouCandidate& k) { return std::max(matchScore(q, k.c), matchScore(q, k.swapped)); });
    bool failed = false;
    for (size_t n = 0; n < std::min<size_t>(order.size(), 2); ++n) {
        auto r = kugouDownload((*list)[order[n]], ct);
        if (r.kind == Kind::Found) return r;
        failed = failed || r.kind == Kind::Failed;
    }
    return {failed ? Kind::Failed : Kind::NotFound, {}};
}

ProviderResult netease(const Query& q, const CancellationToken& ct) {
    const auto list = neteaseSearch(q.title + " " + q.artist, ct);
    if (!list) return {Kind::Failed, {}};
    const auto order = rank(*list, {}, q.durationSec, [&](const NeteaseSong& s) { return neteaseScore(q, s); });
    if (order.empty()) return {Kind::NotFound, {}};
    return neteaseLyrics((*list)[order.front()], ct);
}

SearchHit hitOf(const Candidate& c, Lyrics l) {
    SearchHit h;
    h.title = c.title;
    h.artist = c.artist;
    h.album = c.album;
    h.durationSec = c.durationMs > 0 ? (c.durationMs + 500) / 1000 : 0;
    h.synced = l.synced;
    h.instrumental = l.instrumental;
    h.lyrics = std::move(l);
    return h;
}

} // namespace

ProviderResult askWordSource(std::string_view id, const Query& q, const CancellationToken& ct) {
    if (q.title.empty()) return {Kind::NotFound, {}};
    try {
        if (id == kSourceBetterLyrics) return betterLyrics(q, ct);
        if (id == kSourceApple) return apple(q, ct);
        if (id == kSourceKugou) return kugou(q, ct);
        if (id == kSourceNetease) return netease(q, ct);
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "{} request failed: {}", id, e.what());
    }
    return {Kind::Failed, {}};
}

std::optional<std::vector<SearchHit>> searchWordSource(std::string_view id, const Query& q, const std::string& textIn,
                                                       const CancellationToken& ct) {
    const std::string text(trim(textIn));
    std::vector<SearchHit> out;
    constexpr size_t kMax = 2;
    try {
        if (id == kSourceBetterLyrics) {
            if (!text.empty()) return out;   // looked up by name, no free-text search
            SearchHit h;
            auto r = betterLyrics(q, ct, &h);
            if (r.kind == Kind::Failed) return std::nullopt;
            if (r.kind == Kind::Found) {
                h.synced = r.lyrics.synced;
                h.instrumental = r.lyrics.instrumental;
                h.lyrics = std::move(r.lyrics);
                out.push_back(std::move(h));
            }
            return out;
        }
        if (id == kSourceApple) {
            Query sq = q;
            if (!text.empty()) sq.title = text, sq.artist.clear();   // the catalogs the typed words point to
            bool failed = false;
            for (const auto& country : storefronts(sq)) {
                const auto songs = itunesSearch(text.empty() ? q.title + " " + q.artist : text, country, ct);
                if (!songs) {
                    failed = true;
                    continue;
                }
                for (size_t i : rank(*songs, text, q.durationSec, [&](const AppleSong& s) { return matchScore(q, s.c); })) {
                    if (out.size() >= kMax) break;
                    auto r = paxsenix((*songs)[i].id, ct);
                    if (r.kind == Kind::Failed && out.empty()) return std::nullopt;
                    if (r.kind == Kind::Found) out.push_back(hitOf((*songs)[i].c, std::move(r.lyrics)));
                }
                if (!out.empty()) return out;
            }
            if (failed) return std::nullopt;
            return out;
        }
        if (id == kSourceKugou) {
            const auto list = kugouSearch(text.empty() ? q.artist + " - " + q.title : text, text.empty() ? q.durationSec : 0, ct);
            if (!list) return std::nullopt;
            for (size_t i : rank(*list, text, q.durationSec, [&](const KugouCandidate& k) {
                     return std::max(matchScore(q, k.c), matchScore(q, k.swapped));
                 })) {
                if (out.size() >= kMax) break;
                const auto& k = (*list)[i];
                auto r = kugouDownload(k, ct);
                if (r.kind != Kind::Found) continue;
                // Name it the way round that matches the song (KuGou swaps singer and song).
                const bool swap = matchScore(q, k.swapped) > matchScore(q, k.c);
                out.push_back(hitOf(swap ? k.swapped : k.c, std::move(r.lyrics)));
            }
            return out;
        }
        if (id == kSourceNetease) {
            const auto list = neteaseSearch(text.empty() ? q.title + " " + q.artist : text, ct);
            if (!list) return std::nullopt;
            for (size_t i : rank(*list, text, q.durationSec, [&](const NeteaseSong& s) { return neteaseScore(q, s); })) {
                if (out.size() >= kMax) break;
                auto r = neteaseLyrics((*list)[i], ct);
                if (r.kind == Kind::Found) out.push_back(hitOf((*list)[i].c, std::move(r.lyrics)));
            }
            return out;
        }
    } catch (const YoutubeExplode::Exceptions::HttpRequestException& e) {
        ST_LOG_WARN("lyrics", "{} search failed: {}", id, e.what());
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace st::lyrics
