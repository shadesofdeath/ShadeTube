// wordlyrics_test: word-by-word lyrics (lyrics/WordSources) and the order of the online sources in the chain
// (lyrics/Lyrics).
//
//   ttml    : Apple's TTML (fixtures/words/duet.ttml, line.ttml - made-up lyrics in Apple's layout): words with the spaces
//             between them, syllables, background vocals (parentheses dropped, their own times, a line of only them),
//             duet voices (two people, a group), inline translations skipped, the head's translations, entities, both
//             clock forms, <body dur>, Line timing, damaged input
//   krc     : KuGou's KRC: a download decrypted (fixtures/words/song.krc.json: "krc1" + XOR + zlib), word times from the
//             line's start, entities, the "title - artist" line and the credits dropped, [offset:], an instrumental
//             note, damaged input
//   yrc     : NetEase's YRC: absolute word times, JSON credit lines, parentheses inside the text
//   elrc    : enhanced LRC: end marks read (the closing one, one before a pause) and written by toLrc, a round trip
//   inflate : core/Inflate: zlib streams (compressed, stored), the checksum, the output limit, damaged data
//   match   : matchScore: the same song in other spellings (case, accents, Turkish ı, brackets), every credited artist,
//             "The", lengths within / beyond 3 s, version words (Live, Remix...), an artist in another script
//   order   : the sources' setting: parse / format / the ones on, unknown and repeated ids, sources it doesn't name
//   chain   : fetch() through a fake transport (no network): the user's order, the first synced answer wins, a
//             word-level answer cached with its words, ends, voices and background vocals, "none" remembered, failures
//             asked again, a switched-off source's cached lyrics dropped, the views asking at once (one walk), a picked
//             source (Choice::Source, persisted), the picker's hits (KuGou's swapped names put right)
//
// Offline; everything runs in a temp folder (SHADETUBE_DATA_DIR points there): the user's profile is never touched.
//
//   wordlyrics_test live [n [country]] : asks every online source (read-only) for popular songs in several languages
//                                        (Turkish among them; the first n, 0 = all) as a user whose app language maps to
//                                        Apple's catalog `country` (default "tr") would, and prints what each one has,
//                                        with hit rates.
//   wordlyrics_test krc <download.json> : decrypts a saved KuGou download answer and prints the lyrics.
#include "core/Http.h"
#include "core/Inflate.h"
#include "core/Utf.h"
#include "lyrics/Lyrics.h"
#include "lyrics/WordSources.h"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace st;
namespace fs = std::filesystem;
using lyrics::Lyrics;
using lyrics::Voice;
using K = lyrics::ProviderResult::Kind;
using YoutubeExplode::Http::HttpResponse;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;
static std::string g_liveStorefront = "tr";   // "live [n [country]]"

static std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static std::string fixture(const char* name) { return readFile(fs::path(WORDLYRICS_FIXTURE_DIR) / "words" / name); }

static std::string base64(std::string_view in) {
    std::string out;
    uint32_t buf = 0;
    int bits = 0;
    for (char c : in) {
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        if (v < 0) continue;
        buf = buf << 6 | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>(buf >> bits & 0xFF));
        }
    }
    return out;
}

static std::string unhex(std::string_view h) {
    std::string out;
    for (size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<char>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}

static bool sameWord(const lyrics::Word& w, int t, const char* text, int end) {
    return w.timeMs == t && w.text == text && w.endMs == end;
}

// ---- Parsers -------------------------------------------------------------------------------------------------------

static void testTtml() {
    std::printf("ttml\n");
    int dur = -1;
    auto l = lyrics::parseTtml(fixture("duet.ttml"), &dur);
    CHECK(l.has_value());
    if (!l) return;
    CHECK(dur == 65250);
    CHECK(l->synced && l->language == "en");
    CHECK(l->wordSynced() && l->duet());
    CHECK(l->lines.size() == 5);
    if (l->lines.size() != 5) return;
    const auto& a = l->lines[0];
    CHECK(a.text == "Morning light on the road");   // the inline translation span is not part of it
    CHECK(a.timeMs == 10000 && a.endMs == 12400 && a.voice == Voice::One);
    CHECK(a.words.size() == 5);
    if (a.words.size() == 5) {
        CHECK(sameWord(a.words[0], 10000, "Morning ", 10400));
        CHECK(sameWord(a.words[3], 11200, "the ", 11500));
        CHECK(sameWord(a.words[4], 11500, "road", 12400));
    }
    // Syllables without spaces between them; background vocals with their own words, parentheses dropped.
    const auto& b = l->lines[1];
    CHECK(b.text == "Everything again");
    CHECK(b.words.size() == 5);
    if (b.words.size() == 5) {
        CHECK(sameWord(b.words[0], 13000, "Ev", 13300));
        CHECK(sameWord(b.words[2], 13600, "thing ", 14100));
        CHECK(sameWord(b.words[4], 14500, "gain", 15000));
    }
    CHECK(b.bgText == "again" && b.bg.size() == 2);
    if (b.bg.size() == 2) CHECK(sameWord(b.bg[0], 14800, "a", 15300) && sameWord(b.bg[1], 15300, "gain", 15800));
    // The second person sings on the other side; the group is both; entities decoded.
    CHECK(l->lines[2].voice == Voice::Two && l->lines[2].text == "Don't you \"wait\"");
    CHECK(l->lines[3].voice == Voice::Both && l->lines[3].timeMs == 18500 && l->lines[3].text == "All together");
    // A line of background vocals only becomes the line.
    const auto& e = l->lines[4];
    CHECK(e.timeMs == 60000 && e.text == "Ooh ooh" && e.bgText.empty() && e.words.size() == 2);
    // The head's translation, aligned with the lines (its background part left out).
    CHECK(l->translations.count("tr") == 1);
    if (l->translations.count("tr")) {
        const auto& t = l->translations["tr"];
        CHECK(t.size() == 5 && t[0] == "Sabah ışığı yolda" && t[1] == "Her şey yeniden" && t[2].empty());
    }

    // Timed per line (Apple's "Line" lyrics): no words, the end kept, text collapsed and decoded.
    auto line = lyrics::parseTtml(fixture("line.ttml"));
    CHECK(line && line->synced && line->language == "tr" && line->lines.size() == 3);
    if (line && line->lines.size() == 3) {
        CHECK(!line->wordSynced() && !line->duet());
        CHECK(line->lines[0].timeMs == 25840 && line->lines[0].endMs == 28075 && line->lines[0].text == "Sabah olur, güneş doğar");
        CHECK(line->lines[1].text == "Yollar uzar & ben beklerim");
        CHECK(line->lines[2].text == "Işıklar sönmez, gece biter");
    }

    // Clock forms; no "itunes:timing" = word timing; damaged input never throws.
    auto c = lyrics::parseTtml(R"(<tt><body><div><p begin="00:01:02.5" end="63s"><span begin="1:02.5" end="1:02.9">Hi</span> <span begin="62.9" end="63">there</span></p></div></body></tt>)");
    CHECK(c && c->lines.size() == 1 && c->lines[0].timeMs == 62500 && c->lines[0].endMs == 63000 && c->lines[0].words.size() == 2);
    if (c && c->lines.size() == 1 && c->lines[0].words.size() == 2) CHECK(sameWord(c->lines[0].words[1], 62900, "there", 63000));
    CHECK(!lyrics::parseTtml(""));
    CHECK(!lyrics::parseTtml("not xml at all"));
    CHECK(!lyrics::parseTtml("<tt><body></body></tt>"));
    const std::string full = fixture("duet.ttml");
    for (size_t cut : {size_t{40}, full.size() / 3, full.size() / 2, full.size() - 30}) (void)lyrics::parseTtml(full.substr(0, cut));
    CHECK(lyrics::parseTtml(R"(<tt><body><p begin="1.0" end="2.0"><span begin="1.0" end="2.0">open</span>)").has_value());
}

static void testKrc() {
    std::printf("krc\n");
    const auto answer = nlohmann::json::parse(fixture("song.krc.json"), nullptr, false);
    CHECK(answer.is_object());
    const std::string bytes = base64(answer.value("content", std::string()));
    const auto text = lyrics::decryptKrc(bytes);
    CHECK(text && text->find("[ti:Test Song]") != std::string::npos);
    if (!text) return;
    std::string ti, ar;
    auto l = lyrics::parseKrc(*text, &ti, &ar);
    CHECK(l && ti == "Test Song" && ar == "Test Singer");
    if (!l) return;
    CHECK(l->synced && l->wordSynced());
    CHECK(l->lines.size() == 3);   // the "Test Song - Test Singer" line and both credits gone
    if (l->lines.size() == 3) {
        const auto& a = l->lines[0];
        CHECK(a.text == "Morning light on the road" && a.timeMs == 10000 && a.endMs == 12400 && a.words.size() == 5);
        if (a.words.size() == 5) CHECK(sameWord(a.words[1], 10400, "light ", 10900) && sameWord(a.words[4], 11500, "road", 12400));
        CHECK(l->lines[1].text == "Everything again" && l->lines[1].words.size() == 5);
        CHECK(l->lines[2].text == "Don't you \"wait\"");
    }
    // Damaged: another magic, flipped bytes, cut short.
    CHECK(!lyrics::decryptKrc("krc2" + bytes.substr(4)));
    std::string flipped = bytes;
    flipped[20] = static_cast<char>(flipped[20] ^ 0x5A);
    CHECK(!lyrics::decryptKrc(flipped));
    CHECK(!lyrics::decryptKrc(bytes.substr(0, bytes.size() / 2)));
    CHECK(!lyrics::decryptKrc(""));
    // [offset:] shows the lyrics sooner, like LRC.
    auto o = lyrics::parseKrc("[offset:500]\n[1000,1000]<0,500,0>Hi <500,500,0>there\n[3000,1000]<0,1000,0>Second line here\n");
    CHECK(o && o->lines.size() == 2 && o->lines[0].timeMs == 500 && o->lines[0].words.size() == 2);
    if (o && o->lines.size() == 2 && o->lines[0].words.size() == 2) CHECK(sameWord(o->lines[0].words[1], 1000, "there", 1500));
    // "纯音乐，请欣赏": an instrumental.
    auto inst = lyrics::parseKrc("[0,5000]<0,5000,0>\xE7\xBA\xAF\xE9\x9F\xB3\xE4\xB9\x90\xEF\xBC\x8C\xE8\xAF\xB7\xE6\xAC\xA3\xE8\xB5\x8F\n");
    CHECK(inst && inst->instrumental && inst->lines.empty());
    CHECK(!lyrics::parseKrc("[ti:Nothing]\n[ar:Here]\n"));
}

static void testYrc() {
    std::printf("yrc\n");
    const std::string yrc = "{\"t\":0,\"c\":[{\"tx\":\"\xE4\xBD\x9C\xE8\xAF\x8D: \"},{\"tx\":\"Nobody\"}]}\n"
                            "{\"t\":1000,\"c\":[{\"tx\":\"\xE4\xBD\x9C\xE6\x9B\xB2: \"},{\"tx\":\"Nobody\"}]}\n"
                            "[10000,2400](10000,400,0)Morning (10400,500,0)light (10900,1500,0)(on the road)\n"
                            "[13000,2000](13000,500,0)Say (13500,1500,0)it\n";
    auto l = lyrics::parseYrc(yrc);
    CHECK(l && l->synced && l->lines.size() == 2);
    if (!l || l->lines.size() != 2) return;
    CHECK(l->lines[0].text == "Morning light (on the road)" && l->lines[0].endMs == 12400);
    CHECK(l->lines[0].words.size() == 3);
    if (l->lines[0].words.size() == 3) CHECK(sameWord(l->lines[0].words[2], 10900, "(on the road)", 12400));
    CHECK(l->lines[1].words.size() == 2 && l->lines[1].text == "Say it");
    // Credits written as lines ("作词 : ...") go too.
    auto c = lyrics::parseYrc("[0,1000](0,1000,0)\xE4\xBD\x9C\xE8\xAF\x8D : Nobody\n[2000,1000](2000,1000,0)Real\n[4000,500](4000,500,0)words\n");
    CHECK(c && c->lines.size() == 2 && c->lines[0].text == "Real");
}

static void testElrc() {
    std::printf("elrc\n");
    auto w = lyrics::parseLrc("[00:12.00]<00:12.10>Hello <00:12.60>big <00:13.00>world<00:13.80>\n");
    CHECK(w.lines.size() == 1 && w.lines[0].words.size() == 3);
    if (w.lines.size() == 1 && w.lines[0].words.size() == 3) {
        CHECK(sameWord(w.lines[0].words[0], 12100, "Hello ", -1));
        CHECK(sameWord(w.lines[0].words[2], 13000, "world", 13800));   // the closing mark ends the last word
    }
    // A mark before a pause ends the word before it.
    auto p = lyrics::parseLrc("[00:01.00]<00:01.00>One <00:01.50><00:02.00>two\n");
    CHECK(p.lines.size() == 1 && p.lines[0].words.size() == 2 && p.lines[0].text == "One two");
    if (p.lines.size() == 1 && p.lines[0].words.size() == 2) {
        CHECK(sameWord(p.lines[0].words[0], 1000, "One ", 1500));
        CHECK(p.lines[0].words[1].timeMs == 2000);
    }
    // Written back with the closing mark; read back the same.
    Lyrics l;
    l.synced = true;
    l.lines.push_back({12000, "Hello world", {{12100, "Hello ", 12500}, {12600, "world", 13800}}});
    l.lines.push_back({15000, "Plain", {}});
    const std::string lrc = lyrics::toLrc(l, "T", "A", "");
    CHECK(lrc.find("[00:12.00]<00:12.10>Hello <00:12.60>world<00:13.80>\n") != std::string::npos);
    auto back = lyrics::parseLrc(lrc);
    CHECK(back.lines.size() == 2 && back.lines[0].words.size() == 2 && back.lines[0].words[1].endMs == 13800);
}

static void testInflate() {
    std::printf("inflate\n");
    const std::string z = unhex("78dacb48cdc9c957c840277514caf38b5214922ac1340003ae0d90");
    CHECK(inflateZlib(z, 1000) == "hello hello hello hello, word by word");
    CHECK(inflateZlib(unhex("7801010c00f3ff73746f72656420626c6f636b1f8004bd"), 100) == "stored block");
    auto throws = [](auto fn) {
        try {
            fn();
        } catch (const InflateError&) {
            return true;
        }
        return false;
    };
    std::string bad = z;
    bad.back() = static_cast<char>(bad.back() ^ 1);   // the checksum
    CHECK(throws([&] { inflateZlib(bad, 1000); }));
    CHECK(throws([&] { inflateZlib(z, 10); }));                                 // more than the limit
    CHECK(throws([&] { inflateZlib(z.substr(0, z.size() - 8), 1000); }));      // cut short
    CHECK(throws([&] { inflateZlib("\x78\x9c", 1000); }));
    CHECK(throws([&] { inflateZlib(std::string("\x00\x01\x02\x03\x04\x05\x06\x07", 8), 1000); }));   // not zlib
    CHECK(inflateRaw(z.substr(2, z.size() - 6), 1000) == "hello hello hello hello, word by word");
}

// ---- Matching and the order -------------------------------------------------------------------------------------

static void testMatch() {
    std::printf("match\n");
    lyrics::Query q;
    q.title = "Şımarık";
    q.artist = "Tarkan";
    q.durationSec = 235;
    using C = lyrics::Candidate;
    CHECK(lyrics::matchScore(q, C{"Simarik", "TARKAN", "", 235000}) == 100);
    CHECK(lyrics::matchScore(q, C{"ŞIMARIK", "Tarkan", "", 236400}) == 95);
    CHECK(lyrics::matchScore(q, C{"Şımarık", "Tarkan", "", 237900}) == 90);    // 2.9 s off: still the song
    CHECK(lyrics::matchScore(q, C{"Şımarık", "Tarkan", "", 239000}) == -1);    // 4 s: another version
    CHECK(lyrics::matchScore(q, C{"Şımarık (Live)", "Tarkan", "", 235000}) == -1);
    CHECK(lyrics::matchScore(q, C{"Şımarık - Remix", "Tarkan", "", 235000}) == -1);
    CHECK(lyrics::matchScore(q, C{"Şımarık", "Sezen Aksu", "", 235000}) == -1);
    CHECK(lyrics::matchScore(q, C{"Kuzu Kuzu", "Tarkan", "", 235000}) == -1);
    CHECK(lyrics::matchScore(q, C{"Şımarık", "Tarkan", "", 0}) == 85);         // no length: weaker
    CHECK(lyrics::matchScore(q, C{"Şımarık (2023 Remaster)", "Tarkan", "", 235000}) == 100);

    // Every credited artist counts; "The" and featured artists don't get in the way.
    lyrics::Query s;
    s.title = "Starboy";
    s.artist = "The Weeknd";
    s.artists = {"The Weeknd", "Daft Punk"};
    s.durationSec = 230;
    CHECK(lyrics::matchScore(s, C{"Starboy", "Daft Punk", "", 230000}) == 100);
    CHECK(lyrics::matchScore(s, C{"Starboy", "Weeknd", "", 230000}) == 100);
    CHECK(lyrics::matchScore(s, C{"Starboy (feat. Daft Punk)", "The Weeknd, Daft Punk", "", 230500}) == 100);
    CHECK(lyrics::matchScore(s, C{"Starboy", "Someone Else", "", 230000}) == -1);
    // A title that runs on by whole words, or shares most words: weaker, still the song.
    CHECK(lyrics::matchScore(s, C{"Starboy Theme", "The Weeknd", "", 230000}) == 85);

    // An artist in another script: only with the very title and a close length.
    lyrics::Query j;
    j.title = "Lemon";
    j.artist = "米津玄師";
    j.durationSec = 255;
    CHECK(lyrics::matchScore(j, C{"Lemon", "Kenshi Yonezu", "", 255600}) == 80);
    CHECK(lyrics::matchScore(j, C{"Lemon", "Kenshi Yonezu", "", 257800}) == -1);
    CHECK(lyrics::matchScore(j, C{"Lemon Tree", "Kenshi Yonezu", "", 255000}) == -1);
    CHECK(lyrics::matchScore(j, C{"Lemon", "", "", 255000}) == 80);   // no artist named
}

static void testOrder() {
    std::printf("order\n");
    CHECK(lyrics::formatSourceOrder(lyrics::parseSourceOrder("")) == "betterlyrics,apple,lrclib,spotify,kugou,-netease");
    CHECK((lyrics::defaultOrder() == std::vector<std::string>{"betterlyrics", "apple", "lrclib", "spotify", "kugou"}));
    // Unknown and repeated ids dropped; the ones it doesn't name at their default places.
    const auto o = lyrics::parseSourceOrder(" lrclib , -apple,foo,lrclib,kugou");
    CHECK(lyrics::formatSourceOrder(o) == "betterlyrics,lrclib,-apple,spotify,kugou,-netease");
    CHECK((lyrics::enabledSources("lrclib,-apple,foo,lrclib,kugou") ==
           std::vector<std::string>{"betterlyrics", "lrclib", "spotify", "kugou"}));
    CHECK(lyrics::formatSourceOrder(lyrics::parseSourceOrder("netease,kugou,spotify,lrclib,apple,betterlyrics")) ==
          "netease,kugou,spotify,lrclib,apple,betterlyrics");
    CHECK(lyrics::enabledSources("-betterlyrics,-apple,-lrclib,-spotify,-kugou,-netease").empty());
    CHECK(lyrics::isWordSource("apple") && lyrics::isWordSource("kugou") && !lyrics::isWordSource("lrclib"));
}

// ---- The chain through a fake transport ---------------------------------------------------------------------------

struct Fake {
    std::mutex m;
    std::map<std::string, int> calls;   // by host part ("betterlyrics", "itunes", "paxsenix", "lrclib", "kugou", "163")
    std::vector<std::string> urls;      // every request, in order
    std::function<HttpResponse(const std::string& url)> answer;
};
static Fake g_fake;

static std::string hostKey(const std::string& url) {
    for (const char* k : {"betterlyrics", "boidu", "itunes", "paxsenix", "lrclib", "kugou", "163"})
        if (url.find(k) != std::string::npos) return k;
    return "other";
}

static int calls(const char* k) {
    std::lock_guard lock(g_fake.m);
    return g_fake.calls[k];
}

static HttpResponse respond(int status, const std::string& body) {
    HttpResponse r;
    r.statusCode = status;
    r.body = body;
    return r;
}

static fs::path cacheFile(const std::string& key) {
    std::string safe;
    for (char c : key) safe.push_back(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_');
    return g_dir / L"cache" / L"lyrics" / (safe + ".json");
}

static nlohmann::json cacheJson(const std::string& key) { return nlohmann::json::parse(readFile(cacheFile(key)), nullptr, false); }

static lyrics::Query song(const std::string& key, std::vector<std::string> order, int durationSec = 65) {
    lyrics::Query q;
    q.cacheKey = key;
    q.title = "Test Song";
    q.artist = "Test Singer";
    q.durationSec = durationSec;
    q.order = std::move(order);
    return q;
}

static void testChain() {
    std::printf("chain\n");
    const std::string ttml = fixture("duet.ttml");
    const std::string krc = fixture("song.krc.json");
    const std::string yrc = "[10000,2400](10000,400,0)Morning (10400,500,0)light (10900,1500,0)again\n"
                            "[13000,2000](13000,500,0)Say (13500,1500,0)it\n";
    std::atomic<int> paxDelayMs{0};
    bool itunesDown = false;
    bool neteaseLineOnly = false;
    g_fake.answer = [&](const std::string& url) -> HttpResponse {
        if (url.find("betterlyrics") != std::string::npos || url.find("boidu") != std::string::npos) {
            if (url.find("s=Long%20Song") != std::string::npos) return respond(200, nlohmann::json{{"ttml", ttml}}.dump());
            return respond(401, R"({"error":"not cached"})");
        }
        if (url.find("itunes.apple.com/search") != std::string::npos) {
            if (itunesDown) return respond(503, "");
            if (url.find("Nothing") != std::string::npos) return respond(200, R"({"resultCount":0,"results":[]})");
            // A song only the Turkish catalog has.
            if (url.find("Firuze") != std::string::npos) {
                if (url.find("&country=tr") == std::string::npos) return respond(200, R"({"resultCount":0,"results":[]})");
                return respond(200, R"({"resultCount":1,"results":[{"kind":"song","trackId":42,"trackName":"Firuze","artistName":"Test Singer","trackTimeMillis":65000}]})");
            }
            return respond(200, nlohmann::json{{"resultCount", 2},
                                               {"results",
                                                {{{"kind", "song"}, {"trackId", 43}, {"trackName", "Test Song (Live)"}, {"artistName", "Test Singer"}, {"trackTimeMillis", 65100}},
                                                 {{"kind", "song"}, {"trackId", 42}, {"trackName", "Test Song"}, {"artistName", "Test Singer"}, {"collectionName", "Album"}, {"trackTimeMillis", 65200}}}}}
                                    .dump());
        }
        if (url.find("paxsenix.org/apple-music/lyrics?id=42") != std::string::npos) {
            if (const int d = paxDelayMs.load()) std::this_thread::sleep_for(std::chrono::milliseconds(d));
            return respond(200, nlohmann::json{{"type", "Syllable"}, {"ttmlContent", ttml}}.dump());
        }
        if (url.find("lrclib.net/api/get?") != std::string::npos) {
            if (url.find("Long%20Song") != std::string::npos)
                return respond(200, R"({"id":7,"trackName":"Long Song","syncedLyrics":"[00:01.00]One line here\n[00:02.00]Two lines here"})");
            return respond(404, "{}");
        }
        if (url.find("lrclib.net/api/search") != std::string::npos) return respond(200, "[]");
        if (url.find("lyrics.kugou.com/search") != std::string::npos)
            return respond(200, R"({"status":200,"candidates":[{"id":"1001","accesskey":"K","singer":"Test Song","song":"Test Singer","duration":65},{"id":"1002","accesskey":"L","singer":"Other","song":"Other Song","duration":65}]})");
        if (url.find("lyrics.kugou.com/download") != std::string::npos && url.find("id=1001") != std::string::npos) return respond(200, krc);
        if (url.find("music.163.com/api/cloudsearch") != std::string::npos)
            return respond(200, R"({"code":200,"result":{"songs":[{"id":9,"name":"Test Song","ar":[{"name":"Test Singer"}],"al":{"name":"A"},"dt":65000,"alia":[]}]}})");
        if (url.find("music.163.com/api/song/lyric") != std::string::npos && neteaseLineOnly)
            return respond(200, nlohmann::json{{"code", 200}, {"lrc", {{"lyric", "[00:10.00]Morning light again\n[00:13.00]Say it"}}}}.dump());
        if (url.find("music.163.com/api/song/lyric") != std::string::npos)
            return respond(200, nlohmann::json{{"code", 200}, {"lrc", {{"lyric", "[00:10.00]Morning light again"}}}, {"yrc", {{"lyric", yrc}}}}.dump());
        return respond(404, "");
    };
    lyrics::setTransport([](const std::string& url, const YoutubeExplode::Http::Headers&, const YoutubeExplode::CancellationToken&) {
        {
            std::lock_guard lock(g_fake.m);
            ++g_fake.calls[hostKey(url)];
            g_fake.urls.push_back(url);
        }
        return g_fake.answer(url);
    });

    // BetterLyrics hasn't got it (401: not cached); Apple's word-by-word lyrics through iTunes (the live version
    // passed over) and Paxsenix; LRCLIB never asked.
    auto r = lyrics::fetch(song("t:a", {"betterlyrics", "apple", "lrclib"}));
    CHECK(r && r->source == lyrics::kSourceApple && r->wordSynced() && r->duet());
    CHECK(calls("betterlyrics") == 1 && calls("itunes") == 1 && calls("paxsenix") == 1 && calls("lrclib") == 0);
    auto j = cacheJson("t:a");
    CHECK(j.value("src", "") == "apple" && j["tried"] == nlohmann::json({"betterlyrics", "apple"}));
    CHECK(j.contains("voice") && j.contains("bg") && j.contains("ends") && j.contains("wend"));
    // Cached: no request; everything back as it was.
    auto again = lyrics::fetch(song("t:a", {"betterlyrics", "apple", "lrclib"}));
    CHECK(calls("paxsenix") == 1 && calls("betterlyrics") == 1);
    CHECK(again && r && again->lines.size() == r->lines.size());
    if (again && again->lines.size() == 5) {
        CHECK(sameWord(again->lines[0].words[4], 11500, "road", 12400) && again->lines[0].endMs == 12400);
        CHECK(again->lines[1].bgText == "again" && again->lines[1].bg.size() == 2 && again->lines[1].bg[1].endMs == 15800);
        CHECK(again->lines[2].voice == Voice::Two && again->lines[3].voice == Voice::Both);
        CHECK(again->translations.count("tr") && again->language == "en");
    }
    // The user switches Apple off: its cached lyrics go, the ones left are asked.
    r = lyrics::fetch(song("t:a", {"betterlyrics", "lrclib"}));
    CHECK(!r && calls("lrclib") == 2 && calls("betterlyrics") == 2);   // get + search; nothing there

    // BetterLyrics' answer for a recording of another length is another version; Apple has nothing; LRCLIB's line
    // lyrics win.
    lyrics::Query lq = song("t:b", {"betterlyrics", "apple", "lrclib"}, 200);
    lq.title = "Long Song Nothing";
    r = lyrics::fetch(lq);
    CHECK(r && r->source == lyrics::kSourceLrclib && r->synced && !r->wordSynced());
    CHECK(cacheJson("t:b")["tried"] == nlohmann::json({"betterlyrics", "apple", "lrclib"}));

    // Apple's catalogs: the US one hasn't got it, the one of the app's language has (one more search).
    const int itF = calls("itunes");
    lyrics::Query fq = song("t:tr", {"apple"});
    fq.title = "Firuze";
    r = lyrics::fetch(fq);
    CHECK(!r && calls("itunes") == itF + 1);   // no catalog of its own, the US one: nothing
    fq.cacheKey = "t:tr2";
    fq.storefront = "tr";
    r = lyrics::fetch(fq);
    CHECK(r && r->source == lyrics::kSourceApple && calls("itunes") == itF + 3);
    fq.cacheKey = "t:tr3";
    fq.artist = "Test Şarkıcı";   // Turkish letters: the Turkish catalog first
    fq.storefront.clear();
    const size_t u0 = g_fake.urls.size();
    (void)lyrics::fetch(fq);
    CHECK(g_fake.urls.size() > u0 && g_fake.urls[u0].find("itunes") != std::string::npos &&
          g_fake.urls[u0].find("&country=tr") != std::string::npos);

    // KuGou: its swapped names still match; the KRC decrypted.
    r = lyrics::fetch(song("t:c", {"kugou"}));
    CHECK(r && r->source == lyrics::kSourceKugou && r->wordSynced() && r->lines.size() == 3);
    // NetEase: YRC preferred to its line LRC.
    r = lyrics::fetch(song("t:d", {"netease"}));
    CHECK(r && r->source == lyrics::kSourceNetease && r->wordSynced() && r->lines.size() == 2);

    // Word by word beats synced lines: after NetEase's line lyrics (no YRC) only word-level sources are asked (LRCLIB
    // is skipped) and KuGou's word-by-word lyrics win.
    neteaseLineOnly = true;
    const int lrW = calls("lrclib");
    r = lyrics::fetch(song("t:w", {"netease", "lrclib", "kugou"}));
    CHECK(r && r->source == lyrics::kSourceKugou && r->wordSynced() && calls("lrclib") == lrW);
    CHECK(cacheJson("t:w")["tried"] == nlohmann::json({"netease", "kugou"}));
    r = lyrics::fetch(song("t:w", {"netease", "lrclib", "kugou"}));   // cached: no request
    CHECK(r && r->source == lyrics::kSourceKugou && calls("lrclib") == lrW);
    // Only line lyrics: the first ones stay.
    r = lyrics::fetch(song("t:w2", {"netease", "lrclib"}));
    CHECK(r && r->source == lyrics::kSourceNetease && r->synced && !r->wordSynced() && calls("lrclib") == lrW);
    neteaseLineOnly = false;

    // A failure (iTunes down) isn't remembered: asked again next time; a "none" is.
    itunesDown = true;
    const int it0 = calls("itunes");
    r = lyrics::fetch(song("t:e", {"apple", "lrclib"}));
    CHECK(!r && calls("itunes") == it0 + 1 && cacheJson("t:e")["tried"] == nlohmann::json({"lrclib"}));
    const int lr0 = calls("lrclib");
    r = lyrics::fetch(song("t:e", {"apple", "lrclib"}));
    CHECK(!r && calls("itunes") == it0 + 2 && calls("lrclib") == lr0);
    itunesDown = false;

    // The views ask for a new track at once: one walk, the others read its answer.
    paxDelayMs = 300;
    const int pax0 = calls("paxsenix");
    std::vector<std::thread> views;
    std::atomic<int> got{0};
    for (int v = 0; v < 4; ++v)
        views.emplace_back([&] {
            if (auto x = lyrics::fetch(song("t:f", {"apple"})); x && x->source == lyrics::kSourceApple) ++got;
        });
    for (auto& t : views) t.join();
    paxDelayMs = 0;
    CHECK(got == 4 && calls("paxsenix") == pax0 + 1);

    // A picked source: as picked (no request), persisted with the track's choices.
    const auto hits = lyrics::searchWordSource(lyrics::kSourceKugou, song("t:g", {}), "");
    CHECK(hits && hits->size() == 1);
    if (hits && !hits->empty()) {
        CHECK(hits->front().title == "Test Song" && hits->front().artist == "Test Singer");   // put the right way round
        CHECK(hits->front().lyrics.source == lyrics::kSourceKugou && hits->front().synced);
        lyrics::rememberSourcePick("t:g", hits->front());
        lyrics::Query pq = song("t:g", {"lrclib"});
        pq.choice.kind = lyrics::Choice::Kind::Source;
        pq.choice.source = lyrics::kSourceKugou;
        const int kg0 = calls("kugou");
        auto picked = lyrics::fetch(pq);
        CHECK(picked && picked->source == lyrics::kSourceKugou && calls("kugou") == kg0 && calls("lrclib") == lr0);
    }
    lyrics::Offsets store(g_dir / "offsets-test.json");
    lyrics::Choice c;
    c.kind = lyrics::Choice::Kind::Source;
    c.source = lyrics::kSourceApple;
    store.setChoice("t:g", c);
    lyrics::Offsets reread(g_dir / "offsets-test.json");
    CHECK(reread.choice("t:g") == c);
    // An unknown source in the stored choices is dropped.
    {
        std::ofstream f(g_dir / "offsets-bad.json", std::ios::binary);
        f << R"({"v":1,"offsets":{},"choices":{"x":{"k":"source","s":"../evil","at":1}}})";
    }
    lyrics::Offsets bad(g_dir / "offsets-bad.json");
    CHECK(bad.choice("x").kind == lyrics::Choice::Kind::Auto);
    // A picked source not cached: asked again (Apple through iTunes).
    lyrics::Query aq = song("t:h", {"lrclib"});
    aq.choice = c;
    const int pax1 = calls("paxsenix");
    auto ap = lyrics::fetch(aq);
    CHECK(ap && ap->source == lyrics::kSourceApple && calls("paxsenix") == pax1 + 1);
    // The picker's free-text search: the closest lengths first.
    const auto free = lyrics::searchWordSource(lyrics::kSourceApple, song("t:i", {}), "test song");
    CHECK(free && free->size() == 1 && free->front().lyrics.source == lyrics::kSourceApple);   // id 43 has no lyrics
    const auto bl = lyrics::searchWordSource(lyrics::kSourceBetterLyrics, song("t:i", {}), "free text");
    CHECK(bl && bl->empty());   // looked up by name only
    lyrics::setTransport({});
}

// ---- Live ------------------------------------------------------------------------------------------------------------

struct LiveSong {
    const char* title;
    const char* artist;
    const char* lang;
};

// The catalog country for a language, as the app maps its own language (app/LyricsService).
static std::string countryOf(const std::string& lang) {
    static const std::map<std::string, std::string> m = {{"tr", "tr"}, {"ko", "kr"}, {"ja", "jp"}, {"de", "de"},
                                                         {"fr", "fr"}, {"es", "es"}, {"zh", "tw"}};
    const auto it = m.find(lang);
    return it == m.end() ? "" : it->second;
}

// The song's length as a catalog would have it: Apple's (iTunes Search, the US catalog and the language's), else
// LRCLIB's; 0 = unknown.
static void lookUpLength(lyrics::Query& q, const std::string& country) {
    for (const std::string c : {std::string(), country}) {
        try {
            std::string url = "https://itunes.apple.com/search?term=" + http::urlEncode(q.title + " " + q.artist) + "&entity=song&limit=10";
            if (!c.empty()) url += "&country=" + c;
            const auto jr = nlohmann::json::parse(lyrics::sourceGet(url, {{"User-Agent", "ShadeTube/0.13"}}, {}).body, nullptr, false);
            if (jr.is_object() && jr.contains("results"))
                for (const auto& r : jr["results"]) {
                    lyrics::Candidate cand{r.value("trackName", ""), r.value("artistName", ""), "", r.value("trackTimeMillis", 0)};
                    if (lyrics::matchScore(q, cand) >= 0) {
                        q.durationSec = (cand.durationMs + 500) / 1000;
                        q.album = r.value("collectionName", "");
                        return;
                    }
                }
        } catch (const std::exception&) {
        }
    }
    try {
        const auto jr = nlohmann::json::parse(lyrics::sourceGet("https://lrclib.net/api/search?track_name=" + http::urlEncode(q.title) +
                                                                    "&artist_name=" + http::urlEncode(q.artist),
                                                                {{"User-Agent", "ShadeTube/0.13"}}, {})
                                                  .body,
                                              nullptr, false);
        if (jr.is_array() && !jr.empty() && jr[0].is_object()) q.durationSec = static_cast<int>(jr[0].value("duration", 0.0) + 0.5);
    } catch (const std::exception&) {
    }
}

static void testLive(size_t limit) {
    std::printf("live (read-only requests to the lyrics sources)\n");
    const std::vector<LiveSong> songs = {
        {"Blinding Lights", "The Weeknd", "en"},   {"Bohemian Rhapsody", "Queen", "en"},
        {"Shape of You", "Ed Sheeran", "en"},      {"bad guy", "Billie Eilish", "en"},
        {"Someone Like You", "Adele", "en"},       {"Şımarık", "Tarkan", "tr"},
        {"Kuzu Kuzu", "Tarkan", "tr"},             {"Gülpembe", "Barış Manço", "tr"},
        {"Geceler", "Ezhel", "tr"},                {"Firuze", "Sezen Aksu", "tr"},
        {"Bir Derdim Var", "mor ve ötesi", "tr"},  {"Despacito", "Luis Fonsi", "es"},
        {"Bailando", "Enrique Iglesias", "es"},    {"Dynamite", "BTS", "ko"},
        {"Gangnam Style", "PSY", "ko"},            {"Lemon", "米津玄師", "ja"},
        {"夜に駆ける", "YOASOBI", "ja"},           {"99 Luftballons", "Nena", "de"},
        {"Alors on danse", "Stromae", "fr"},       {"晴天", "周杰倫", "zh"},
    };
    // "chain": fetch() with the default order (Spotify left out: no session here), as the app would show it.
    const std::vector<std::string> sources = {"betterlyrics", "apple", "lrclib", "kugou", "netease", "chain"};
    struct Tally {
        int word = 0, line = 0, none = 0, failed = 0;
    };
    std::map<std::string, Tally> tally;
    size_t n = 0;
    for (const auto& s : songs) {
        if (limit && n++ >= limit) break;
        lyrics::Query q;
        q.title = s.title;
        q.artist = s.artist;
        q.storefront = g_liveStorefront;   // as for a user of that app language
        lookUpLength(q, countryOf(s.lang));
        std::printf("  %-22s %-18s %s %3ds |", s.title, s.artist, s.lang, q.durationSec);
        for (const auto& id : sources) {
            const auto t0 = std::chrono::steady_clock::now();
            lyrics::ProviderResult r;
            try {
                if (id == "lrclib" || id == "chain") {
                    lyrics::Query lq = q;
                    lq.cacheKey = id + ":" + s.title + s.artist;
                    lq.order = id == "chain" ? lyrics::defaultOrder() : std::vector<std::string>{"lrclib"};
                    auto l = lyrics::fetch(lq);
                    r.kind = l ? K::Found : K::NotFound;
                    if (l) r.lyrics = *l;
                } else {
                    r = lyrics::askWordSource(id, q);
                }
            } catch (const std::exception&) {
                r.kind = K::Failed;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            auto& t = tally[id];
            const char* what = "none";
            if (r.kind == K::Failed) what = "FAIL", ++t.failed;
            else if (r.kind == K::NotFound || r.lyrics.lines.empty()) what = "none", ++t.none;
            else if (r.lyrics.wordSynced()) what = r.lyrics.duet() ? "WORD+duet" : "WORD", ++t.word;
            else what = r.lyrics.synced ? "line" : "plain", ++t.line;
            std::printf(" %s %s%s%s %.1fs |", id.c_str(), what, id == "chain" ? " from " : "",
                        id == "chain" ? r.lyrics.source.c_str() : "", static_cast<double>(ms) / 1000);
        }
        std::printf("\n");
    }
    std::printf("  hit rates (%zu songs):\n", limit ? std::min(limit, songs.size()) : songs.size());
    for (const auto& id : sources) {
        const auto& t = tally[id];
        std::printf("    %-13s word %2d  line %2d  none %2d  failed %2d\n", id.c_str(), t.word, t.line, t.none, t.failed);
    }
}

static void decryptFile(const char* path) {
    const auto j = nlohmann::json::parse(readFile(path), nullptr, false);
    const auto text = j.is_object() ? lyrics::decryptKrc(base64(j.value("content", std::string()))) : std::nullopt;
    if (!text) {
        std::printf("not a KRC download\n");
        ++g_failures;
        return;
    }
    std::string ti, ar;
    const auto l = lyrics::parseKrc(*text, &ti, &ar);
    std::printf("%s - %s: %zu lines, word times: %s\n", ar.c_str(), ti.c_str(), l ? l->lines.size() : 0, l && l->wordSynced() ? "yes" : "no");
    if (l)
        for (size_t i = 0; i < std::min<size_t>(l->lines.size(), 6); ++i)
            std::printf("  [%d-%d] %s (%zu words)\n", l->lines[i].timeMs, l->lines[i].endMs, l->lines[i].text.c_str(), l->lines[i].words.size());
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    g_dir = fs::path(tmp) / (L"shadetube_wordlyrics_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", g_dir.c_str());   // before anything asks paths::appData()

    if (argc > 2 && std::string(argv[1]) == "krc") {
        decryptFile(argv[2]);
    } else {
        testTtml();
        testKrc();
        testYrc();
        testElrc();
        testInflate();
        testMatch();
        testOrder();
        testChain();
        if (argc > 1 && std::string(argv[1]) == "live") {
            if (argc > 3) g_liveStorefront = argv[3];
            testLive(argc > 2 ? static_cast<size_t>(std::atoi(argv[2])) : 0);
        }
    }

    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall word lyrics checks passed\n");
    return 0;
}
