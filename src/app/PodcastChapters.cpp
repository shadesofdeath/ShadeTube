#include "app/PodcastChapters.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>

namespace st::app::podcast {

using json = nlohmann::json;

namespace {

bool isHttp(std::string_view u) { return u.starts_with("https://") || u.starts_with("http://"); }

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

// Runs of white space become one space; trimmed.
std::string collapse(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool space = false;
    for (char c : s) {
        if (isSpace(c)) {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

// HTML / XML character references (the common named ones and numeric ones); anything else stays as it is.
std::string decodeEntities(std::string_view s) {
    if (s.find('&') == std::string_view::npos) return std::string(s);
    static const std::map<std::string_view, uint32_t> named = {{"amp", '&'},     {"lt", '<'},       {"gt", '>'},      {"quot", '"'},
                                                              {"apos", '\''},    {"nbsp", ' '},     {"hellip", 0x2026}, {"mdash", 0x2014},
                                                              {"ndash", 0x2013}, {"rsquo", 0x2019}, {"lsquo", 0x2018}, {"rdquo", 0x201D},
                                                              {"ldquo", 0x201C}};
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12) {
            out += '&';
            continue;
        }
        const std::string_view name = s.substr(i + 1, semi - i - 1);
        std::optional<uint32_t> cp;
        if (name.size() > 1 && name[0] == '#') {
            uint32_t v = 0;
            bool ok = true;
            const bool hex = name[1] == 'x' || name[1] == 'X';
            for (char c : name.substr(hex ? 2 : 1)) {
                int d = -1;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                if (d < 0 || v > 0x10FFFF) {
                    ok = false;
                    break;
                }
                v = v * (hex ? 16 : 10) + static_cast<uint32_t>(d);
            }
            if (ok && name.size() > (hex ? 2u : 1u)) cp = v;
        } else if (auto it = named.find(name); it != named.end()) {
            cp = it->second;
        }
        if (!cp) {
            out += '&';
            continue;
        }
        appendUtf8(out, *cp);
        i = semi;
    }
    return out;
}

// Markup removed (each tag counts as a space), entities decoded, white space collapsed.
std::string stripTags(std::string_view s) {
    std::string plain;
    plain.reserve(s.size());
    bool inTag = false;
    for (char c : s) {
        if (c == '<') inTag = true;
        else if (c == '>' && inTag) {
            inTag = false;
            plain += ' ';
        } else if (!inTag) plain += c;
    }
    return collapse(decodeEntities(plain));
}

// "1:02:03.5", "02:03,500", "123.25", "1:05" -> ms; -1 when it isn't a time.
int64_t parseClock(std::string_view s) {
    while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
    if (s.empty() || s.size() > 20) return -1;
    double total = 0;
    int parts = 0;
    size_t i = 0;
    while (i <= s.size()) {
        size_t colon = s.find(':', i);
        if (colon == std::string_view::npos) colon = s.size();
        std::string_view part = s.substr(i, colon - i);
        if (part.empty()) return -1;
        double v = 0, frac = 0, scale = 0.1;
        bool dot = false;
        for (char c : part) {
            if (c == '.' || c == ',') {
                if (dot || colon != s.size()) return -1;   // a fraction only in the last part
                dot = true;
            } else if (c >= '0' && c <= '9') {
                if (dot) {
                    frac += (c - '0') * scale;
                    scale /= 10;
                } else {
                    v = v * 10 + (c - '0');
                }
            } else {
                return -1;
            }
        }
        total = total * 60 + v + frac;
        if (++parts > 3) return -1;
        i = colon + 1;
        if (colon == s.size()) break;
    }
    return static_cast<int64_t>(std::llround(total * 1000));
}

// ---- ID3 ----------------------------------------------------------------------------------------------------------

uint32_t be32(const unsigned char* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint32_t syncsafe(const unsigned char* p) {
    return ((p[0] & 0x7Fu) << 21) | ((p[1] & 0x7Fu) << 14) | ((p[2] & 0x7Fu) << 7) | (p[3] & 0x7Fu);
}

std::string unsync(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        out += s[i];
        if (static_cast<unsigned char>(s[i]) == 0xFF && i + 1 < s.size() && s[i + 1] == 0) ++i;
    }
    return out;
}

// Text in an ID3 encoding (0 Latin-1, 1 UTF-16 with BOM, 2 UTF-16BE, 3 UTF-8) up to its terminator; `used` = bytes
// taken including the terminator.
std::string id3Text(std::string_view s, int enc, size_t* used = nullptr) {
    std::string out;
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    size_t i = 0;
    if (enc == 1 || enc == 2) {
        bool big = enc == 2;
        if (enc == 1 && s.size() >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE) {
                big = false;
                i = 2;
            } else if (p[0] == 0xFE && p[1] == 0xFF) {
                big = true;
                i = 2;
            }
        }
        for (; i + 1 < s.size(); i += 2) {
            uint32_t u = big ? (uint32_t(p[i]) << 8 | p[i + 1]) : (uint32_t(p[i + 1]) << 8 | p[i]);
            if (u == 0) {
                i += 2;
                break;
            }
            if (u >= 0xD800 && u < 0xDC00 && i + 3 < s.size()) {
                const uint32_t lo = big ? (uint32_t(p[i + 2]) << 8 | p[i + 3]) : (uint32_t(p[i + 3]) << 8 | p[i + 2]);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
            }
            appendUtf8(out, u);
        }
        if (i > s.size()) i = s.size();
    } else {
        for (; i < s.size(); ++i) {
            if (p[i] == 0) {
                ++i;
                break;
            }
            if (enc == 3 || p[i] < 0x80) out += static_cast<char>(p[i]);
            else appendUtf8(out, p[i]);
        }
    }
    if (used) *used = i;
    return out;
}

struct Frame {
    std::string id;
    std::string body;
};

// The frames in `data` (a tag's frame area, or a CHAP / CTOC's sub-frames).
std::vector<Frame> id3Frames(std::string_view data, int version, bool tagUnsync) {
    std::vector<Frame> out;
    size_t i = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(data.data());
    while (i + 10 <= data.size() && out.size() < 4096) {
        if (p[i] == 0) break;   // padding
        std::string id(data.substr(i, 4));
        if (!std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); })) break;
        uint32_t size = version == 4 ? syncsafe(p + i + 4) : be32(p + i + 4);
        // Some v2.4 writers store plain sizes: take the plain one when the syncsafe reading doesn't land on a frame.
        if (version == 4 && size > 0x7F) {
            const uint32_t plain = be32(p + i + 4);
            auto lands = [&](uint32_t sz) {
                const size_t next = i + 10 + sz;
                return next == data.size() || (next + 4 <= data.size() && (p[next] == 0 || (p[next] >= 'A' && p[next] <= 'Z')));
            };
            if (!lands(size) && lands(plain)) size = plain;
        }
        const unsigned char f2 = p[i + 9];
        if (i + 10 + size > data.size()) break;
        std::string_view body = data.substr(i + 10, size);
        i += 10 + size;
        bool skip = false;
        if (version == 3) {
            if (f2 & 0xC0) skip = true;              // compressed / encrypted
            if (f2 & 0x20 && !body.empty()) body.remove_prefix(1);   // group id
        } else {
            if (f2 & 0x0C) skip = true;              // compressed / encrypted
            if (f2 & 0x40 && !body.empty()) body.remove_prefix(1);   // group id
            if (f2 & 0x01 && body.size() >= 4) body.remove_prefix(4);   // data length indicator
        }
        if (skip) continue;
        Frame f{std::move(id), std::string(body)};
        if (version == 4 && ((f2 & 0x02) || tagUnsync)) f.body = unsync(f.body);
        out.push_back(std::move(f));
    }
    return out;
}

// ---- MP4 ----------------------------------------------------------------------------------------------------------

// The body of the first box of `type` among the boxes in `data`.
std::optional<std::string_view> mp4Box(std::string_view data, std::string_view type) {
    size_t i = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(data.data());
    while (i + 8 <= data.size()) {
        uint64_t size = be32(p + i);
        size_t header = 8;
        if (size == 1) {
            if (i + 16 > data.size()) return std::nullopt;
            size = (uint64_t(be32(p + i + 8)) << 32) | be32(p + i + 12);
            header = 16;
        } else if (size == 0) {
            size = data.size() - i;
        }
        if (size < header) return std::nullopt;
        const std::string_view t = data.substr(i + 4, 4);
        const size_t avail = data.size() - i;
        if (t == type) return data.substr(i + header, static_cast<size_t>(std::min<uint64_t>(size, avail)) - header);
        if (size > avail) return std::nullopt;
        i += static_cast<size_t>(size);
    }
    return std::nullopt;
}

} // namespace

// ---- chapters ---------------------------------------------------------------------------------------------------------

std::vector<Chapter> parseChaptersJson(std::string_view text) {
    std::vector<Chapter> out;
    const json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (!j.is_object()) return out;
    const auto list = j.find("chapters");
    if (list == j.end() || !list->is_array()) return out;
    for (const auto& c : *list) {
        if (!c.is_object()) continue;
        const auto st = c.find("startTime");
        if (st == c.end() || !st->is_number()) continue;
        if (const auto toc = c.find("toc"); toc != c.end() && toc->is_boolean() && !toc->get<bool>()) continue;
        Chapter ch;
        const double s = st->get<double>();
        if (!std::isfinite(s) || s < 0) continue;
        ch.startMs = static_cast<int64_t>(std::llround(s * 1000));
        if (const auto en = c.find("endTime"); en != c.end() && en->is_number() && std::isfinite(en->get<double>()))
            ch.endMs = static_cast<int64_t>(std::llround(en->get<double>() * 1000));
        auto str = [&](const char* key) {
            const auto it = c.find(key);
            return it != c.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        ch.title = collapse(str("title"));
        if (std::string u = str("url"); isHttp(u)) ch.url = std::move(u);
        if (std::string u = str("img"); isHttp(u)) ch.image = std::move(u);
        out.push_back(std::move(ch));
    }
    return out;
}

size_t id3TagSize(std::string_view head) {
    if (head.size() < 10 || !head.starts_with("ID3")) return 0;
    const auto* p = reinterpret_cast<const unsigned char*>(head.data());
    if (p[3] < 2 || p[3] > 4 || (p[6] | p[7] | p[8] | p[9]) & 0x80) return 0;
    return 10 + syncsafe(p + 6) + ((p[3] == 4 && (p[5] & 0x10)) ? 10 : 0);
}

std::vector<Chapter> parseId3Chapters(std::string_view tag) {
    std::vector<Chapter> out;
    const size_t total = id3TagSize(tag);
    if (total == 0) return out;
    const auto* p = reinterpret_cast<const unsigned char*>(tag.data());
    const int version = p[3];
    if (version < 3) return out;   // v2.2 has no chapters
    const bool tagUnsync = (p[5] & 0x80) != 0;
    std::string area(tag.substr(10, std::min<size_t>(total, tag.size()) - 10));
    if (p[5] & 0x10 && area.size() >= 10 && version == 4) area.resize(area.size() - 10);   // footer
    if (tagUnsync && version == 3) area = unsync(area);
    if (p[5] & 0x40 && area.size() >= 4) {   // extended header
        const auto* e = reinterpret_cast<const unsigned char*>(area.data());
        const size_t ext = version == 4 ? syncsafe(e) : be32(e) + 4;
        area.erase(0, std::min(ext, area.size()));
    }
    struct Chap {
        std::string id;
        Chapter ch;
    };
    std::vector<Chap> chaps;
    std::vector<std::string> toc;   // the top-level table of contents' children
    for (const auto& f : id3Frames(area, version, tagUnsync)) {
        const size_t z = f.body.find('\0');
        if (z == std::string::npos) continue;
        if (f.id == "CHAP") {
            if (f.body.size() < z + 17) continue;
            const auto* b = reinterpret_cast<const unsigned char*>(f.body.data()) + z + 1;
            Chap c;
            c.id = f.body.substr(0, z);
            c.ch.startMs = be32(b);
            const uint32_t end = be32(b + 4);
            c.ch.endMs = end == 0xFFFFFFFFu ? -1 : static_cast<int64_t>(end);
            for (const auto& sub : id3Frames(std::string_view(f.body).substr(z + 17), version, tagUnsync)) {
                if (sub.body.empty()) continue;
                const int enc = static_cast<unsigned char>(sub.body[0]);
                if (sub.id == "TIT2") {
                    c.ch.title = collapse(id3Text(std::string_view(sub.body).substr(1), enc));
                } else if (sub.id == "WXXX") {
                    size_t used = 0;
                    id3Text(std::string_view(sub.body).substr(1), enc, &used);   // the description
                    std::string url = id3Text(std::string_view(sub.body).substr(1 + used), 0);
                    if (isHttp(url)) c.ch.url = std::move(url);
                }
            }
            chaps.push_back(std::move(c));
        } else if (f.id == "CTOC") {
            if (f.body.size() < z + 3) continue;
            const unsigned char flags = static_cast<unsigned char>(f.body[z + 1]);
            const int count = static_cast<unsigned char>(f.body[z + 2]);
            if (!(flags & 0x02) || !toc.empty()) continue;   // the top-level one only
            size_t at = z + 3;
            for (int k = 0; k < count && at < f.body.size(); ++k) {
                const size_t e = f.body.find('\0', at);
                if (e == std::string::npos) break;
                toc.push_back(f.body.substr(at, e - at));
                at = e + 1;
            }
        }
    }
    if (!toc.empty()) {
        for (const auto& id : toc)
            for (auto& c : chaps)
                if (c.id == id) out.push_back(c.ch);
    }
    if (out.empty())
        for (auto& c : chaps) out.push_back(std::move(c.ch));
    return out;
}

std::vector<Chapter> parseMp4Chapters(std::string_view data) {
    std::vector<Chapter> out;
    std::string_view moov = data;
    if (auto m = mp4Box(data, "moov")) moov = *m;
    const auto udta = mp4Box(moov, "udta");
    if (!udta) return out;
    const auto chpl = mp4Box(*udta, "chpl");
    if (!chpl || chpl->size() < 5) return out;
    const auto* p = reinterpret_cast<const unsigned char*>(chpl->data());
    size_t i = 4;
    if (p[0] != 0) i += 4;   // version 1: a reserved field
    if (i >= chpl->size()) return out;
    const int count = p[i++];
    for (int k = 0; k < count && i + 9 <= chpl->size(); ++k) {
        const uint64_t start = (uint64_t(be32(p + i)) << 32) | be32(p + i + 4);   // 100 ns units
        const size_t len = p[i + 8];
        i += 9;
        if (i + len > chpl->size()) break;
        Chapter ch;
        ch.startMs = static_cast<int64_t>(start / 10000);
        ch.title = collapse(chpl->substr(i, len));
        i += len;
        out.push_back(std::move(ch));
    }
    return out;
}

void finishChapters(std::vector<Chapter>& chapters, int64_t durationMs) {
    std::erase_if(chapters, [](const Chapter& c) { return c.startMs < 0; });
    std::stable_sort(chapters.begin(), chapters.end(), [](const Chapter& a, const Chapter& b) { return a.startMs < b.startMs; });
    std::vector<Chapter> out;
    for (auto& c : chapters) {
        if (!out.empty() && out.back().startMs == c.startMs) {
            if (out.back().title.empty()) out.back() = std::move(c);
            continue;
        }
        out.push_back(std::move(c));
    }
    for (size_t i = 0; i < out.size(); ++i) out[i].endMs = i + 1 < out.size() ? out[i + 1].startMs : (durationMs > 0 ? durationMs : -1);
    if (out.size() < 2) out.clear();
    chapters = std::move(out);
}

int chapterAt(const std::vector<Chapter>& chapters, int64_t posMs) {
    const auto it = std::upper_bound(chapters.begin(), chapters.end(), posMs, [](int64_t pos, const Chapter& c) { return pos < c.startMs; });
    return static_cast<int>(it - chapters.begin()) - 1;
}

// ---- transcripts ------------------------------------------------------------------------------------------------------

TranscriptFormat transcriptFormat(std::string_view mime, std::string_view url) {
    std::string m;
    for (char c : mime.substr(0, mime.find(';'))) m += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    while (!m.empty() && isSpace(m.back())) m.pop_back();
    if (m == "application/x-subrip" || m == "application/srt" || m == "text/srt" || m == "application/x-srt") return TranscriptFormat::Srt;
    if (m == "text/vtt") return TranscriptFormat::Vtt;
    if (m == "application/json" || m == "text/json") return TranscriptFormat::Json;
    if (m == "text/html") return TranscriptFormat::Html;
    if (m == "text/plain") return TranscriptFormat::Text;
    std::string path(url.substr(0, url.find_first_of("?#")));
    for (char& c : path) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (path.ends_with(".srt")) return TranscriptFormat::Srt;
    if (path.ends_with(".vtt")) return TranscriptFormat::Vtt;
    if (path.ends_with(".json")) return TranscriptFormat::Json;
    if (path.ends_with(".html") || path.ends_with(".htm")) return TranscriptFormat::Html;
    if (path.ends_with(".txt")) return TranscriptFormat::Text;
    return TranscriptFormat::None;
}

int transcriptPreference(TranscriptFormat f) {
    switch (f) {
    case TranscriptFormat::Vtt: return 5;
    case TranscriptFormat::Srt: return 4;
    case TranscriptFormat::Json: return 3;
    case TranscriptFormat::Html: return 2;
    case TranscriptFormat::Text: return 1;
    case TranscriptFormat::None: break;
    }
    return 0;
}

namespace {

// "Kevin: Hey" -> speaker "Kevin" (a short name before the colon), text "Hey".
void splitSpeaker(Cue& c) {
    const size_t colon = c.text.find(": ");
    if (colon == std::string::npos || colon == 0 || colon > 32) return;
    const std::string_view name(c.text.data(), colon);
    if (std::count(name.begin(), name.end(), ' ') > 3 || name.find_first_of(".?!,\"") != std::string_view::npos) return;
    if (std::all_of(name.begin(), name.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) return;   // "10: ..."
    c.speaker = std::string(name);
    c.text.erase(0, colon + 2);
}

std::vector<std::string_view> lines(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t e = s.find('\n', i);
        if (e == std::string_view::npos) e = s.size();
        std::string_view l = s.substr(i, e - i);
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        out.push_back(l);
        if (e == s.size()) break;
        i = e + 1;
    }
    return out;
}

std::vector<Cue> parseSubtitles(std::string_view text, bool vtt) {
    std::vector<Cue> out;
    const auto ls = lines(text);
    size_t i = 0;
    while (i < ls.size()) {
        // A block: lines up to a blank one; its timing line has "-->".
        size_t end = i;
        while (end < ls.size() && !collapse(ls[end]).empty()) ++end;
        size_t t = i;
        while (t < end && ls[t].find("-->") == std::string_view::npos) ++t;
        if (t < end) {
            const std::string_view tl = ls[t];
            const size_t arrow = tl.find("-->");
            std::string_view endPart = tl.substr(arrow + 3);
            while (!endPart.empty() && isSpace(endPart.front())) endPart.remove_prefix(1);
            const size_t sp = endPart.find_first_of(" \t");
            Cue c;
            c.startMs = parseClock(tl.substr(0, arrow));
            c.endMs = parseClock(endPart.substr(0, sp));
            std::string raw;
            for (size_t k = t + 1; k < end; ++k) {
                if (!raw.empty()) raw += ' ';
                raw += ls[k];
            }
            if (vtt) {
                // <v Speaker> / <v.class Speaker>, inline <00:00:01.000> word times, other tags dropped.
                std::string plain;
                int64_t wordStart = c.startMs;
                std::string word;
                auto flushWord = [&] {
                    const std::string w = collapse(decodeEntities(word));
                    if (!w.empty()) c.words.push_back({wordStart, w});
                    word.clear();
                };
                for (size_t k = 0; k < raw.size();) {
                    if (raw[k] == '<') {
                        const size_t close = raw.find('>', k);
                        if (close == std::string::npos) break;
                        const std::string_view tag(raw.data() + k + 1, close - k - 1);
                        if (tag.starts_with("v ") || tag.starts_with("v.")) {
                            const size_t s = tag.find(' ');
                            if (s != std::string_view::npos && c.speaker.empty()) c.speaker = collapse(decodeEntities(tag.substr(s + 1)));
                        } else if (!tag.empty() && tag[0] >= '0' && tag[0] <= '9') {
                            const int64_t ts = parseClock(tag);
                            if (ts >= 0) {
                                flushWord();
                                wordStart = ts;
                            }
                        }
                        k = close + 1;
                        continue;
                    }
                    plain += raw[k];
                    word += raw[k];
                    ++k;
                }
                if (!c.words.empty()) flushWord();
                if (c.words.size() < 2) c.words.clear();
                c.text = collapse(decodeEntities(plain));
            } else {
                c.text = stripTags(raw);
                splitSpeaker(c);
            }
            if (c.startMs >= 0 && !c.text.empty()) out.push_back(std::move(c));
        }
        i = end + 1;
    }
    return out;
}

std::vector<Cue> parseJsonTranscript(std::string_view text) {
    std::vector<Cue> out;
    const json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (!j.is_object()) return out;
    const auto segs = j.find("segments");
    if (segs == j.end() || !segs->is_array()) return out;
    Cue cur;
    int64_t lastEnd = -1;
    auto flush = [&] {
        if (cur.words.empty() && cur.text.empty()) return;
        if (cur.text.empty()) {
            for (const auto& w : cur.words) {
                if (!cur.text.empty()) cur.text += ' ';
                cur.text += w.text;
            }
        }
        if (cur.words.size() < 2) cur.words.clear();
        out.push_back(std::move(cur));
        cur = {};
    };
    auto num = [](const json& o, const char* a, const char* b) -> double {
        auto it = o.find(a);
        if (it == o.end()) it = o.find(b);
        return it != o.end() && it->is_number() ? it->get<double>() : -1.0;
    };
    for (const auto& s : *segs) {
        if (!s.is_object()) continue;
        const auto body = s.find("body");
        if (body == s.end() || !body->is_string()) continue;
        const std::string b = collapse(decodeEntities(body->get<std::string>()));
        if (b.empty()) continue;   // the " " segments between words
        const double st = num(s, "startTime", "start"), en = num(s, "endTime", "end");
        if (st < 0 || !std::isfinite(st)) continue;
        const int64_t startMs = std::llround(st * 1000), endMs = en >= 0 && std::isfinite(en) ? std::llround(en * 1000) : -1;
        const auto sp = s.find("speaker");
        const std::string speaker = sp != s.end() && sp->is_string() ? collapse(sp->get<std::string>()) : std::string{};
        const bool sentence = b.find(' ') != std::string::npos;   // a segment that is a whole phrase
        const bool newCue = !cur.words.empty() &&
                            (speaker != cur.speaker || sentence || (lastEnd >= 0 && startMs - lastEnd > 1500) || cur.words.size() >= 30);
        if (newCue) flush();
        if (sentence) {
            Cue c;
            c.startMs = startMs;
            c.endMs = endMs;
            c.speaker = speaker;
            c.text = b;
            out.push_back(std::move(c));
            lastEnd = endMs;
            continue;
        }
        if (cur.words.empty()) {
            cur.startMs = startMs;
            cur.speaker = speaker;
        }
        cur.words.push_back({startMs, b});
        cur.endMs = endMs;
        lastEnd = endMs >= 0 ? endMs : startMs;
        const char last = b.back();
        if (last == '.' || last == '?' || last == '!') flush();
    }
    flush();
    return out;
}

std::vector<Cue> parseHtmlTranscript(std::string_view html) {
    std::vector<Cue> out;
    std::string speaker;
    int64_t time = -1;
    size_t i = 0;
    auto lower = [](std::string_view s) {
        std::string o(s);
        for (char& c : o) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        return o;
    };
    // The content of an element starting at `at` (its opening tag), and where it ends.
    auto element = [&](size_t at, std::string_view name, size_t& after) -> std::optional<std::string_view> {
        const size_t open = html.find('>', at);
        if (open == std::string_view::npos) return std::nullopt;
        const std::string close = "</" + std::string(name);
        size_t endTag = std::string_view::npos;
        for (size_t k = open; k < html.size();) {
            const size_t lt = html.find("</", k);
            if (lt == std::string_view::npos) break;
            if (lower(html.substr(lt, close.size())) == close) {
                endTag = lt;
                break;
            }
            k = lt + 2;
        }
        if (endTag == std::string_view::npos) return std::nullopt;
        after = html.find('>', endTag);
        after = after == std::string_view::npos ? html.size() : after + 1;
        return html.substr(open + 1, endTag - open - 1);
    };
    while ((i = html.find('<', i)) != std::string_view::npos) {
        size_t n = i + 1;
        while (n < html.size() && ((html[n] >= 'a' && html[n] <= 'z') || (html[n] >= 'A' && html[n] <= 'Z') || (html[n] >= '0' && html[n] <= '9'))) ++n;
        const std::string name = lower(html.substr(i + 1, n - i - 1));
        size_t after = i + 1;
        if (name == "cite" || name == "time" || name == "p") {
            if (const auto content = element(i, name, after)) {
                const std::string t = stripTags(*content);
                if (name == "cite") {
                    speaker = t;
                    while (!speaker.empty() && (speaker.back() == ':' || speaker.back() == ' ')) speaker.pop_back();
                } else if (name == "time") {
                    time = parseClock(t);
                } else if (!t.empty()) {
                    Cue c;
                    c.startMs = time;
                    c.speaker = speaker;
                    c.text = t;
                    out.push_back(std::move(c));
                    time = -1;
                }
                i = after;
                continue;
            }
        }
        i = after;
    }
    return out;
}

} // namespace

std::vector<Cue> parseTranscript(std::string_view text, TranscriptFormat format) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    std::vector<Cue> out;
    switch (format) {
    case TranscriptFormat::Srt: out = parseSubtitles(text, false); break;
    case TranscriptFormat::Vtt: out = parseSubtitles(text, true); break;
    case TranscriptFormat::Json: out = parseJsonTranscript(text); break;
    case TranscriptFormat::Html: out = parseHtmlTranscript(text); break;
    case TranscriptFormat::Text:
        for (const auto l : lines(text))
            if (std::string t = collapse(l); !t.empty()) out.push_back({-1, -1, {}, std::move(t), {}});
        break;
    case TranscriptFormat::None: break;
    }
    // Timed cues: in time order, each ending where the next starts when it has no end of its own.
    const bool timed = std::any_of(out.begin(), out.end(), [](const Cue& c) { return c.startMs >= 0; });
    if (timed) {
        std::erase_if(out, [](const Cue& c) { return c.startMs < 0; });
        std::stable_sort(out.begin(), out.end(), [](const Cue& a, const Cue& b) { return a.startMs < b.startMs; });
        for (size_t i = 0; i < out.size(); ++i)
            if (out[i].endMs < out[i].startMs && i + 1 < out.size()) out[i].endMs = out[i + 1].startMs;
    }
    return out;
}

namespace {

// A timed cue longer than this is shown as several lines (some transcripts time whole paragraphs, which would fill the
// view in the sung line's big style).
constexpr size_t kTranscriptLineChars = 90;

bool endsSentence(const std::string& word) {
    if (word.empty()) return false;
    const char last = word.back() == '"' || word.back() == ')' ? word[word.size() >= 2 ? word.size() - 2 : 0] : word.back();
    return last == '.' || last == '?' || last == '!' || last == ':' || last == ';';
}

} // namespace

lyrics::Lyrics transcriptToLyrics(const std::vector<Cue>& cues) {
    lyrics::Lyrics out;
    out.synced = std::any_of(cues.begin(), cues.end(), [](const Cue& c) { return c.startMs >= 0; });
    std::string lastSpeaker;
    for (size_t ci = 0; ci < cues.size(); ++ci) {
        const Cue& c = cues[ci];
        std::string prefix;
        if (!c.speaker.empty() && c.speaker != lastSpeaker) prefix = c.speaker + ": ";
        if (!c.speaker.empty()) lastSpeaker = c.speaker;
        const std::string text = prefix + c.text;
        const int64_t start = std::max<int64_t>(0, c.startMs);
        // Its words: with their times when the source has them (and they spell the text), else split at spaces.
        struct Token {
            std::string text;      // without the space after it
            int64_t timeMs = -1;
            size_t offset = 0;     // in `text`
        };
        std::vector<Token> tokens;
        if (out.synced && c.words.size() >= 2) {
            std::string joined = prefix;
            for (size_t i = 0; i < c.words.size(); ++i) {
                tokens.push_back({(i == 0 ? prefix : std::string{}) + c.words[i].text, c.words[i].startMs, i == 0 ? 0 : joined.size()});
                joined += c.words[i].text + (i + 1 < c.words.size() ? " " : "");
            }
            if (joined != text) tokens.clear();   // the words must spell the line
        }
        const bool wordTimes = !tokens.empty();
        if (!wordTimes) {
            for (size_t pos = 0; pos < text.size();) {
                const size_t sp = std::min(text.find(' ', pos), text.size());
                if (sp > pos) tokens.push_back({text.substr(pos, sp - pos), -1, pos});
                pos = sp + 1;
            }
        }
        // One line per cue, or pieces of about kTranscriptLineChars for a long timed one: cut after a sentence once a
        // piece has a quarter of that, else before the word that would make it too long.
        std::vector<std::pair<size_t, size_t>> pieces;   // token ranges
        if (c.startMs < 0 || text.size() <= kTranscriptLineChars + kTranscriptLineChars / 3 || tokens.size() < 2) {
            pieces.emplace_back(0, tokens.size());
        } else {
            size_t first = 0, len = 0;
            for (size_t i = 0; i < tokens.size(); ++i) {
                const size_t add = tokens[i].text.size() + (len ? 1 : 0);
                if (len && len + add > kTranscriptLineChars) {
                    pieces.emplace_back(first, i);
                    first = i;
                    len = 0;
                }
                len += tokens[i].text.size() + (len ? 1 : 0);
                if (len >= kTranscriptLineChars / 4 && endsSentence(tokens[i].text) && i + 1 < tokens.size()) {
                    pieces.emplace_back(first, i + 1);
                    first = i + 1;
                    len = 0;
                }
            }
            if (first < tokens.size()) pieces.emplace_back(first, tokens.size());
        }
        // Times of the pieces after the first: their first word's, else their share of the cue's length.
        int64_t end = c.endMs > start ? c.endMs : -1;
        if (end < 0 && ci + 1 < cues.size() && cues[ci + 1].startMs > start) end = cues[ci + 1].startMs;
        if (end < 0) end = start + static_cast<int64_t>(text.size()) * 60;
        for (const auto& [from, to] : pieces) {
            lyrics::Line line;
            if (tokens.empty() || pieces.size() == 1) {
                line.text = text;
            } else {
                for (size_t i = from; i < to; ++i) line.text += (i > from ? " " : "") + tokens[i].text;
            }
            if (!out.synced) {
                line.timeMs = -1;
            } else if (from == 0 || tokens.empty()) {
                line.timeMs = static_cast<int>(start);
            } else if (wordTimes) {
                line.timeMs = static_cast<int>(std::max(start, tokens[from].timeMs));
            } else {
                const double share = static_cast<double>(tokens[from].offset) / static_cast<double>(std::max<size_t>(1, text.size()));
                line.timeMs = static_cast<int>(start + static_cast<int64_t>(share * static_cast<double>(end - start)));
            }
            if (wordTimes && to - from >= 2) {
                for (size_t i = from; i < to; ++i) {
                    lyrics::Word w;
                    w.timeMs = static_cast<int>(tokens[i].timeMs);
                    w.text = tokens[i].text + (i + 1 < to ? " " : "");
                    line.words.push_back(std::move(w));
                }
            }
            out.lines.push_back(std::move(line));
        }
    }
    return out;
}

} // namespace st::app::podcast
