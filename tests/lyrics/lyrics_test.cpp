// lyrics_test: checks for lyrics/ (parsers, the online chain's cache, local lyrics, offsets).
//
//   lrc       : timestamps, several per line, [offset:], metadata, enhanced-LRC word times, plain text, toLrc round trip
//   id3       : v2.3 USLT / SYLT frames (UTF-16, SYLT in ms) read back, an USLT holding LRC, v2.4 synchsafe sizes and
//               unsynchronisation, SYLT syllables grouped into lines
//   local     : sidecar .lrc (UTF-8, UTF-16 LE, ANSI), embedded tags, sidecar vs tag priority
//   timeline  : a music video's non-music parts taken out of / put back into the lyrics' clock
//   cache     : what the online chain's cache remembers (planted entries: a source they name as asked is not asked
//               again; a request that does go out reaches a transport that refuses it and counts it), a source switched
//               off, a file's lyrics vs online ones. The sources' order and their answers are checked in wordlyrics_test.
//   offsets   : per-track offsets persisted, clamped, removed at 0
//   picker    : "Yanlış sözler mi?": LRCLIB search JSON, the picker's order, previews, picked .lrc / .txt files, the
//               stored choices (persisted, files deleted when unused, unsafe names and unknown kinds refused) and
//               fetch() with each pick
//
// Offline. Everything runs in a temp folder (SHADETUBE_DATA_DIR points there too): the user's profile is never touched.
//
//   lyrics_test search ["text" [seconds]] : LRCLIB's free-text search as the picker sends it (read-only), ranked for a
//                                           song of that length, and the first record fetched back by its id.
#include "core/Utf.h"
#include "lyrics/Lyrics.h"
#include "lyrics/WordSources.h"

#include <nlohmann/json.hpp>

#include "../TestEnv.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace st;
namespace fs = std::filesystem;
using lyrics::Lyrics;

static int g_failures = 0;
static int g_requests = 0;   // requests the lyrics sources sent: the transport refuses every one (HTTP 503)
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

static void writeBytes(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// An ID3v2 tag around `frames` (synchsafe size) followed by a few fake MPEG bytes.
static std::string id3Tag(const std::string& frames, int version = 3, uint8_t flags = 0) {
    std::string t = "ID3";
    t.push_back(static_cast<char>(version));
    t.push_back(0);
    t.push_back(static_cast<char>(flags));
    const uint32_t n = static_cast<uint32_t>(frames.size());
    t.push_back(static_cast<char>((n >> 21) & 0x7F));
    t.push_back(static_cast<char>((n >> 14) & 0x7F));
    t.push_back(static_cast<char>((n >> 7) & 0x7F));
    t.push_back(static_cast<char>(n & 0x7F));
    return t + frames + std::string("\xFF\xFB\x90\x00", 4);
}

static std::string frameV24(const char* id, const std::string& data, uint8_t formatFlags = 0) {
    std::string f(id, 4);
    const uint32_t n = static_cast<uint32_t>(data.size());
    f.push_back(static_cast<char>((n >> 21) & 0x7F));
    f.push_back(static_cast<char>((n >> 14) & 0x7F));
    f.push_back(static_cast<char>((n >> 7) & 0x7F));
    f.push_back(static_cast<char>(n & 0x7F));
    f.push_back(0);
    f.push_back(static_cast<char>(formatFlags));
    return f + data;
}

static void putBE32(std::string& s, uint32_t n) {
    s.push_back(static_cast<char>(n >> 24));
    s.push_back(static_cast<char>(n >> 16));
    s.push_back(static_cast<char>(n >> 8));
    s.push_back(static_cast<char>(n));
}

static std::string frameV23(const char* id, const std::string& data) {
    std::string f(id, 4);
    putBE32(f, static_cast<uint32_t>(data.size()));
    f.append(2, '\0');   // frame flags
    return f + data;
}

// UTF-16LE with a BOM (ID3v2.3's text encoding 1), optionally with its two-byte terminator.
static std::string utf16Bom(const std::string& utf8, bool terminate) {
    std::string out("\xFF\xFE", 2);
    const auto unit = [&](uint32_t u) {
        out.push_back(static_cast<char>(u & 0xFF));
        out.push_back(static_cast<char>((u >> 8) & 0xFF));
    };
    for (const wchar_t ch : toWide(utf8)) {
        const auto c = static_cast<uint32_t>(ch);
        if (c > 0xFFFF) {   // UTF-32 wchar_t (Linux): a surrogate pair
            unit(0xD800 + ((c - 0x10000) >> 10));
            unit(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            unit(c);
        }
    }
    if (terminate) out.append(2, '\0');
    return out;
}

// ID3v2.3 lyrics frames as taggers write them: `text` as USLT, `synced` (ms) as SYLT; UTF-16 with a BOM, language
// "eng", empty descriptors. Empty input: no frame.
static std::string lyricsFramesV23(const std::string& text,
                                   const std::vector<std::pair<uint32_t, std::string>>& synced) {
    std::string frames;
    if (!text.empty())   // encoding, language, descriptor, text
        frames += frameV23("USLT", std::string("\x01" "eng", 4) + utf16Bom("", true) + utf16Bom(text, false));
    if (!synced.empty()) {
        // Encoding, language, time stamp format (2 = ms), content type (1 = lyrics), descriptor, then each line as a
        // terminated string + a 32-bit time stamp.
        std::string data = std::string("\x01" "eng" "\x02\x01", 6) + utf16Bom("", true);
        for (const auto& [ms, line] : synced) {
            data += utf16Bom(line, true);
            putBE32(data, ms);
        }
        frames += frameV23("SYLT", data);
    }
    return frames;
}

static void testLrc() {
    std::printf("lrc\n");
    auto l = lyrics::parseLrc("[ti:Song]\n[ar:Artist]\n[00:01.00]One\n[00:03.50][00:10.00]Two\n\n[00:05.123]Three\n[00:07]\n");
    CHECK(l.synced);
    CHECK(l.lines.size() == 5);
    CHECK(l.lines[0].timeMs == 1000 && l.lines[0].text == "One");
    CHECK(l.lines[1].timeMs == 3500 && l.lines[1].text == "Two");
    CHECK(l.lines[2].timeMs == 5123 && l.lines[2].text == "Three");
    CHECK(l.lines[3].timeMs == 7000 && l.lines[3].text.empty());   // instrumental gap
    CHECK(l.lines[4].timeMs == 10000 && l.lines[4].text == "Two");
    CHECK(lyrics::activeLine(l, 0) == -1);
    CHECK(lyrics::activeLine(l, 3600) == 1);
    CHECK(lyrics::activeLine(l, 60000) == 4);

    // [offset:+500] shows lyrics 0.5 s sooner.
    auto o = lyrics::parseLrc("[offset:+500]\n[00:02.00]Hi\n[00:00.20]Zero\n");
    CHECK(o.lines.size() == 2 && o.lines[0].timeMs == 0 && o.lines[1].timeMs == 1500);

    // Enhanced LRC: word times, words concatenate to the text.
    auto w = lyrics::parseLrc("[00:12.00]<00:12.10>Hello <00:12.60>big <00:13.00>world<00:13.80>\n[00:14.00]Plain line\n");
    CHECK(w.lines.size() == 2);
    CHECK(w.lines[0].text == "Hello big world");
    CHECK(w.lines[0].words.size() == 3);
    if (w.lines[0].words.size() == 3) {
        CHECK(w.lines[0].words[0].timeMs == 12100 && w.lines[0].words[0].text == "Hello ");
        CHECK(w.lines[0].words[2].timeMs == 13000 && w.lines[0].words[2].text == "world");
    }
    CHECK(w.lines[1].words.empty());
    // A piece before the first word time starts with the line.
    auto w2 = lyrics::parseLrc("[01:00.00]Oh <01:00.50>yeah\n");
    CHECK(w2.lines.size() == 1 && w2.lines[0].words.size() == 2 && w2.lines[0].words[0].timeMs == 60000);

    // Plain text.
    auto p = lyrics::parseLrc("\xEF\xBB\xBF" "First\r\n\r\nSecond\r\n");
    CHECK(!p.synced && p.lines.size() == 3 && p.lines[0].timeMs == -1 && p.lines[1].text.empty());
    // "[Chorus]" is text, not a tag.
    auto c = lyrics::parseLrc("[Chorus]\nLa la\n");
    CHECK(!c.synced && c.lines.size() == 2 && c.lines[0].text == "[Chorus]");

    // toLrc round trip (with words and metadata).
    const std::string lrc = lyrics::toLrc(w, "T", "A", "Al");
    CHECK(lrc.find("[ti:T]") != std::string::npos && lrc.find("[by:ShadeTube]") != std::string::npos);
    auto back = lyrics::parseLrc(lrc);
    CHECK(back.synced && back.lines.size() == w.lines.size());
    for (size_t i = 0; i < std::min(back.lines.size(), w.lines.size()); ++i) {
        CHECK(back.lines[i].timeMs == w.lines[i].timeMs);
        CHECK(back.lines[i].text == w.lines[i].text);
        CHECK(back.lines[i].words.size() == w.lines[i].words.size());
    }
    CHECK(lyrics::toPlainText(l) == "One\nTwo\nThree\n\nTwo");
}

static void testId3() {
    std::printf("id3\n");
    // ID3v2.3 USLT + SYLT (UTF-16, SYLT in ms) read back: the synced lines win.
    const std::vector<std::pair<uint32_t, std::string>> synced{{1000, "Işık"}, {2500, ""}, {4000, "Şarkı sözü"}};
    const std::string frames = lyricsFramesV23("Işık\n\nŞarkı sözü", synced);
    CHECK(frames.compare(0, 4, "USLT") == 0);
    CHECK(frames.find("SYLT") != std::string::npos);
    auto l = lyrics::readId3Lyrics(id3Tag(frames));
    CHECK(l.has_value());
    if (l) {
        CHECK(l->synced && l->source == lyrics::kSourceTag);
        CHECK(l->lines.size() == 3);
        if (l->lines.size() == 3) {
            CHECK(l->lines[0].timeMs == 1000 && l->lines[0].text == "Işık");
            CHECK(l->lines[1].timeMs == 2500 && l->lines[1].text.empty());
            CHECK(l->lines[2].timeMs == 4000 && l->lines[2].text == "Şarkı sözü");
        }
    }
    // USLT only: plain.
    auto u = lyrics::readId3Lyrics(id3Tag(lyricsFramesV23("Line one\nLine two", {})));
    CHECK(u.has_value() && !u->synced && u->lines.size() == 2 && u->lines[1].text == "Line two");
    // USLT holding LRC: synced.
    auto ul = lyrics::readId3Lyrics(id3Tag(lyricsFramesV23("[00:01.00]A\n[00:02.00]B", {})));
    CHECK(ul.has_value() && ul->synced && ul->lines.size() == 2 && ul->lines[1].timeMs == 2000);
    // No lyrics frames / not a tag.
    CHECK(!lyrics::readId3Lyrics(id3Tag(std::string("TIT2\0\0\0\x02\0\0\0x", 12))).has_value());
    CHECK(!lyrics::readId3Lyrics("RIFF....").has_value());

    // v2.4: synchsafe frame size, UTF-8 (encoding 3), per-frame unsynchronisation (0xFF 0x00 pairs).
    std::string uslt24;
    uslt24.push_back(3);
    uslt24 += "eng";
    uslt24.push_back(0);   // empty descriptor
    uslt24 += "Caf\xC3\xA9 \xFF";
    std::string unsynced;
    for (char ch : uslt24) {
        unsynced.push_back(ch);
        if (static_cast<uint8_t>(ch) == 0xFF) unsynced.push_back(0);
    }
    auto v4 = lyrics::readId3Lyrics(id3Tag(frameV24("USLT", unsynced, 0x02), 4));
    CHECK(v4.has_value() && v4->lines.size() == 1 && v4->lines[0].text.rfind("Caf\xC3\xA9", 0) == 0);

    // SYLT karaoke syllables: a leading line break starts a new line.
    std::string sylt;
    sylt.push_back(3);   // UTF-8
    sylt += "eng";
    sylt.push_back(2);   // ms
    sylt.push_back(1);   // lyrics
    sylt.push_back(0);   // empty descriptor
    auto entry = [&](const std::string& text, uint32_t ms) {
        sylt += text;
        sylt.push_back(0);
        sylt.push_back(static_cast<char>(ms >> 24));
        sylt.push_back(static_cast<char>(ms >> 16));
        sylt.push_back(static_cast<char>(ms >> 8));
        sylt.push_back(static_cast<char>(ms));
    };
    entry("Hel", 1000);
    entry("lo ", 1300);
    entry("world", 1600);
    entry("\nSe", 3000);
    entry("cond", 3400);
    auto k = lyrics::readId3Lyrics(id3Tag(frameV24("SYLT", sylt), 4));
    CHECK(k.has_value());
    if (k) {
        CHECK(k->synced && k->lines.size() == 2);
        if (k->lines.size() == 2) {
            CHECK(k->lines[0].timeMs == 1000 && k->lines[0].text == "Hello world" && k->lines[0].words.size() == 3);
            CHECK(k->lines[1].timeMs == 3000 && k->lines[1].text == "Second" && k->lines[1].words.size() == 2);
        }
    }
}

static void testLocal() {
    std::printf("local\n");
    const fs::path dir = g_dir / L"music";
    fs::create_directories(dir);
    // Sidecar (UTF-8, no BOM) next to an audio file without tags.
    writeBytes(dir / L"Şarkı.mp3", std::string("\xFF\xFB\x90\x00", 4));
    writeBytes(dir / L"Şarkı.lrc", "[00:01.00]Merhaba\n[00:02.00]Dünya\n");
    CHECK(lyrics::sidecarPath(dir / L"Şarkı.mp3") == dir / L"Şarkı.lrc");
    auto s = lyrics::readLocal(dir / L"Şarkı.mp3");
    CHECK(s.has_value() && s->synced && s->source == lyrics::kSourceFile && s->lines.size() == 2 && s->lines[1].text == "Dünya");

    // UTF-16 LE sidecar.
    const std::u16string wide = u"\xFEFF[00:03.00]Ünlü";   // (not wchar_t: 32-bit on Linux)
    std::string u16;
    for (const char16_t c : wide) {
        u16 += static_cast<char>(c & 0xFF);
        u16 += static_cast<char>(c >> 8);
    }
    CHECK(lyrics::decodeText(u16) == "[00:03.00]\xC3\x9Cnl\xC3\xBC");
    // ANSI (not UTF-8) decodes through the code page: only check it turns into valid UTF-8 text.
    const std::string ansi = "Caf\xE9";
    const std::string dec = lyrics::decodeText(ansi);
    CHECK(dec.size() >= 5 && dec.rfind("Caf", 0) == 0);
    CHECK(lyrics::decodeText("\xEF\xBB\xBF" "abc") == "abc");

    // Embedded synced lyrics win over an unsynced sidecar; a synced sidecar wins over embedded ones.
    const std::string tag = id3Tag(lyricsFramesV23("", {{500, "Tag line"}, {900, "Two"}}));
    writeBytes(dir / L"tagged.mp3", tag);
    writeBytes(dir / L"tagged.lrc", "Just text\n");
    auto t = lyrics::readLocal(dir / L"tagged.mp3");
    CHECK(t.has_value() && t->synced && t->source == lyrics::kSourceTag && t->lines[0].text == "Tag line");
    writeBytes(dir / L"tagged.lrc", "[00:00.10]Sidecar\n");
    auto t2 = lyrics::readLocal(dir / L"tagged.mp3");
    CHECK(t2.has_value() && t2->source == lyrics::kSourceFile && t2->lines[0].text == "Sidecar");
    // Unsynced sidecar, no tag lyrics: the sidecar.
    writeBytes(dir / L"plain.mp3", std::string("\xFF\xFB\x90\x00", 4));
    writeBytes(dir / L"plain.lrc", "Only words\n");
    auto pl = lyrics::readLocal(dir / L"plain.mp3");
    CHECK(pl.has_value() && !pl->synced && pl->source == lyrics::kSourceFile);
    // Nothing.
    writeBytes(dir / L"none.mp3", std::string("\xFF\xFB\x90\x00", 4));
    CHECK(!lyrics::readLocal(dir / L"none.mp3").has_value());
    CHECK(!lyrics::readLocal(dir / L"missing.mp3").has_value());
}

static void testTimeline() {
    std::printf("timeline\n");
    const lyrics::Ranges extra{{0, 5000}, {60000, 70000}};
    CHECK(lyrics::songTime(2000, extra) == 0);        // inside the intro: the song hasn't started
    CHECK(lyrics::songTime(5000, extra) == 0);
    CHECK(lyrics::songTime(30000, extra) == 25000);
    CHECK(lyrics::songTime(65000, extra) == 55000);   // inside the second part: where it was spliced
    CHECK(lyrics::songTime(80000, extra) == 65000);
    CHECK(lyrics::songTime(1234, {}) == 1234);
    CHECK(lyrics::mediaTime(0, extra) == 5000);       // the song starts after the intro
    CHECK(lyrics::mediaTime(25000, extra) == 30000);
    CHECK(lyrics::mediaTime(55000, extra) == 70000);  // exactly at the second part: after it
    CHECK(lyrics::mediaTime(65000, extra) == 80000);
    CHECK(lyrics::mediaTime(1234, {}) == 1234);
    for (int64_t s : {1000, 25000, 54999, 55001, 90000}) CHECK(lyrics::songTime(lyrics::mediaTime(s, extra), extra) == s);
}

static fs::path cacheFile(const std::string& key) {
    std::string safe;
    for (char c : key) safe.push_back(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_');
    return g_dir / L"cache" / L"lyrics" / (safe + ".json");
}

static void plant(const std::string& key, const nlohmann::json& j) {
    fs::create_directories(cacheFile(key).parent_path());
    writeBytes(cacheFile(key), j.dump());
}

static nlohmann::json readCacheJson(const std::string& key) {
    std::ifstream f(cacheFile(key), std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return nlohmann::json::parse(s, nullptr, false);
}

// A track for the online chain: asks only LRCLIB unless `order` says otherwise.
static lyrics::Query query(const std::string& key, std::vector<std::string> order = {lyrics::kSourceLrclib}) {
    lyrics::Query q;
    q.cacheKey = key;
    q.title = "Title";
    q.artist = "Artist";
    q.order = std::move(order);
    return q;
}

static void testCache() {
    std::printf("cache\n");
    const int64_t now = static_cast<int64_t>(time(nullptr));
    const int sent = g_requests;
    // LRCLIB said "none" (an old entry without "tried": LRCLIB alone wrote those): not asked again.
    plant("t:a", {{"v", 2}, {"found", false}, {"at", now}});
    auto r = lyrics::fetch(query("t:a"));
    CHECK(!r && g_requests == sent);

    // A "none" older than 7 days is asked again. LRCLIB refused (503): a failure, so nothing is written and it is
    // asked again next time.
    plant("t:b", {{"v", 2}, {"found", false}, {"at", now - 8 * 24 * 3600}, {"tried", {"lrclib"}}});
    r = lyrics::fetch(query("t:b"));
    CHECK(!r && g_requests == sent + 1);
    CHECK(readCacheJson("t:b").value("at", int64_t(0)) == now - 8 * 24 * 3600);
    r = lyrics::fetch(query("t:b"));
    CHECK(!r && g_requests == sent + 2);

    // Synced LRCLIB lyrics come from the cache.
    plant("t:c", {{"v", 2}, {"found", true}, {"at", now}, {"synced", true}, {"lines", {{1000, "Synced"}}}});
    r = lyrics::fetch(query("t:c"));
    CHECK(r && r->synced && r->source == lyrics::kSourceLrclib && r->lines[0].text == "Synced");
    CHECK(g_requests == sent + 2);

    // Words survive the cache.
    plant("t:d", {{"v", 2}, {"found", true}, {"at", now}, {"synced", true}, {"src", "lrclib"},
                  {"lines", {{1000, "Hi you"}}}, {"words", {{"0", {{1000, "Hi "}, {1400, "you"}}}}}});
    r = lyrics::fetch(query("t:d"));
    CHECK(r && r->lines.size() == 1 && r->lines[0].words.size() == 2 && r->lines[0].words[1].timeMs == 1400);

    // So do the source's language and translations; a translation that doesn't fit the lines is dropped. (Apple's
    // synced lines: LRCLIB, a line-only source after it, is not asked.)
    const std::vector<std::string> appleFirst{lyrics::kSourceApple, lyrics::kSourceLrclib};
    plant("t:e", {{"v", 2}, {"found", true}, {"at", now}, {"synced", true}, {"src", "apple"}, {"tried", {"apple"}},
                  {"lang", "tr"}, {"lines", {{1000, "Bir"}, {2000, "İki"}}},
                  {"tr", {{"en", {"One", "Two"}}, {"de", {"Eins"}}}}});
    r = lyrics::fetch(query("t:e", appleFirst));
    CHECK(r && r->source == lyrics::kSourceApple && r->language == "tr" && r->translations.size() == 1 &&
          r->translations["en"][1] == "Two" && g_requests == sent + 2);
    // ... and are written the way they are read (here a word-level source's hit kept as the user's pick).
    {
        lyrics::SearchHit hit;
        hit.lyrics.synced = true;
        hit.lyrics.source = lyrics::kSourceApple;
        hit.lyrics.language = "es";
        hit.lyrics.lines = {{500, "Hola", {}}, {900, "", {}}};
        hit.lyrics.translations["en"] = {"Hello", ""};
        lyrics::rememberSourcePick("t:h", hit);
        auto jh = readCacheJson("t:h~apple");
        CHECK(jh.value("lang", "") == "es" && jh["tr"]["en"][0] == "Hello");
        lyrics::Query qh = query("t:h");
        qh.choice = {lyrics::Choice::Kind::Source, 0, {}, lyrics::kSourceApple};
        r = lyrics::fetch(qh);
        CHECK(r && r->source == lyrics::kSourceApple && r->language == "es" && r->translations["en"].size() == 2);
    }

    // Apple's cached lyrics while Apple is switched off: dropped, LRCLIB asked (refused here: nothing written) ...
    r = lyrics::fetch(query("t:e"));
    CHECK(!r && g_requests == sent + 3 && readCacheJson("t:e").value("src", "") == "apple");
    // ... and back once it is on again.
    r = lyrics::fetch(query("t:e", appleFirst));
    CHECK(r && r->source == lyrics::kSourceApple && g_requests == sent + 3);

    // A file's synced lyrics come first: no source asked, no cache.
    const fs::path dir = g_dir / L"music";
    writeBytes(dir / L"local.mp3", std::string("\xFF\xFB\x90\x00", 4));
    writeBytes(dir / L"local.lrc", "[00:00.50]Mine\n");
    auto q = query("local:1");
    q.audioPath = dir / L"local.mp3";
    r = lyrics::fetch(q);
    CHECK(r && r->source == lyrics::kSourceFile && !fs::exists(cacheFile("local:1")));
    // An unsynced file vs an online "none": the file.
    writeBytes(dir / L"local.lrc", "Mine, unsynced\n");
    plant("local:1", {{"v", 2}, {"found", false}, {"at", now}, {"tried", {"lrclib"}}});
    r = lyrics::fetch(q);
    CHECK(r && !r->synced && r->source == lyrics::kSourceFile);
    // An unsynced file vs synced online lyrics: the synced ones.
    plant("local:1", {{"v", 2}, {"found", true}, {"at", now}, {"synced", true}, {"lines", {{1000, "Online"}}},
                      {"tried", {"lrclib"}}});
    r = lyrics::fetch(q);
    CHECK(r && r->synced && r->lines[0].text == "Online");
    CHECK(g_requests == sent + 3);
}

static void testOffsets() {
    std::printf("offsets\n");
    const fs::path file = g_dir / L"offsets.json";
    {
        lyrics::Offsets o(file);
        CHECK(o.offsetMs("x") == 0);
        CHECK(o.set("x", 750) == 750);
        CHECK(o.set("y", -1250) == -1250);
        CHECK(o.set("z", 999999) == lyrics::Offsets::kMaxMs);
        CHECK(o.set("", 100) == 0);
    }
    {
        lyrics::Offsets o(file);   // reloaded from disk
        CHECK(o.offsetMs("x") == 750);
        CHECK(o.offsetMs("y") == -1250);
        CHECK(o.offsetMs("z") == lyrics::Offsets::kMaxMs);
        CHECK(o.set("x", 0) == 0);   // 0 removes
    }
    {
        lyrics::Offsets o(file);
        CHECK(o.offsetMs("x") == 0 && o.offsetMs("y") == -1250);
    }
    // A damaged file (a power cut): set aside as .corrupt, the previous save (.old: x and y) loads.
    writeBytes(file, "{corrupt");
    {
        lyrics::Offsets restored(file);
        CHECK(restored.offsetMs("y") == -1250 && restored.offsetMs("x") == 750);
        CHECK(fs::exists(fs::path(file).concat(L".corrupt")));
    }
    // Damaged with no earlier copy: empty.
    fs::remove(fs::path(file).concat(L".old"));
    writeBytes(file, "{corrupt");
    lyrics::Offsets bad(file);
    CHECK(bad.offsetMs("y") == 0);
}

// "Yanlış sözler mi?": LRCLIB search results, their order, previews, picked files and the stored choices.
static void testPicker() {
    std::printf("picker\n");
    // A search answer as LRCLIB sends it (trimmed): a synced record, a plain one, an instrumental one, junk and a
    // record without lyrics (both dropped), a float id / duration.
    const std::string body = R"json([
      {"id": 3204719, "trackName": "Bohemian Rhapsody", "artistName": "Queen", "albumName": "A Night at the Opera",
       "duration": 355.0, "instrumental": false, "plainLyrics": "Is this the real life?\nIs this just fantasy?",
       "syncedLyrics": "[00:01.34] Is this the real life?\n[00:07.46] Is this just fantasy?\n[00:12.00] Caught in a landslide"},
      {"id": 4798263, "trackName": "Bohemian Rhapsody", "artistName": "Queen", "albumName": "Live", "duration": 300.0,
       "instrumental": false, "plainLyrics": "Is this the real life?\nIs this just fantasy?", "syncedLyrics": null},
      {"id": 55, "trackName": "Bohemian Rhapsody (Instrumental)", "artistName": "Karaoke", "duration": 356,
       "instrumental": true, "plainLyrics": null, "syncedLyrics": null},
      {"id": 1009665, "trackName": "Junk", "artistName": "X", "duration": 355, "syncedLyrics": "[00:00.00]probe"},
      {"id": 77, "trackName": "Empty", "artistName": "X", "duration": 355, "plainLyrics": "", "syncedLyrics": ""},
      {"id": 827107.0, "name": "Bohemian Rhapsody", "artistName": "Queen", "albumName": "Greatest Hits", "duration": 358.4,
       "instrumental": false, "plainLyrics": "Mama, just killed a man\nPut a gun against his head"}
    ])json";
    auto hits = lyrics::parseSearch(body);
    CHECK(hits.size() == 4);
    if (hits.size() == 4) {
        CHECK(hits[0].id == 3204719 && hits[0].synced && hits[0].lyrics.synced && hits[0].lyrics.lrclibId == 3204719);
        CHECK(hits[0].title == "Bohemian Rhapsody" && hits[0].artist == "Queen" && hits[0].album == "A Night at the Opera");
        CHECK(hits[0].durationSec == 355 && hits[0].lyrics.source == lyrics::kSourceLrclib);
        CHECK(hits[1].id == 4798263 && !hits[1].synced && hits[1].lyrics.lines.size() == 2);
        CHECK(hits[2].id == 55 && hits[2].instrumental);
        CHECK(hits[3].id == 827107 && hits[3].title == "Bohemian Rhapsody" && hits[3].durationSec == 358);   // "name", float id
    }
    CHECK(lyrics::parseSearch("{\"not\":\"an array\"}").empty() && lyrics::parseSearch("garbage").empty());

    // Order for a 357 s song: within 5 s first (synced before plain, then the closest), then by distance.
    {
        auto ranked = hits;
        lyrics::rankHits(ranked, 357);
        CHECK(ranked.size() == 4 && ranked[0].id == 3204719);   // synced, 2 s off
        CHECK(ranked.size() == 4 && ranked[1].id == 55);        // 1 s off (instrumental, not synced)
        CHECK(ranked.size() == 4 && ranked[2].id == 827107);    // 1 s off, plain: after the 1 s instrumental (stable)
        CHECK(ranked.size() == 4 && ranked[3].id == 4798263);   // 57 s off
        auto same = hits;
        lyrics::rankHits(same, 0);   // unknown length: LRCLIB's order
        CHECK(same[0].id == hits[0].id && same[3].id == hits[3].id);
    }

    // Previews: the first lines with words.
    CHECK(lyrics::previewText(hits[0].lyrics) == "Is this the real life? / Is this just fantasy?");
    CHECK(lyrics::previewText(lyrics::parseLrc("[00:01.00]\n[00:02.00]One\n[00:03.00]\n[00:04.00]Two\n[00:05.00]Three"), 2) == "One / Two");
    CHECK(lyrics::previewText(Lyrics{}).empty());

    // Picked files: .lrc (synced), .txt (plain, UTF-16), missing, junk, too large.
    const fs::path dir = g_dir / L"picked";
    fs::create_directories(dir);
    writeBytes(dir / L"song.lrc", "[ti:Song]\n[00:01.00]First line\n[00:03.50]Second line\n");
    writeBytes(dir / L"song.txt", std::string("\xFF\xFE", 2) + std::string("F\0i\0r\0s\0t\0\n\0S\0e\0c\0o\0n\0d\0", 24));
    writeBytes(dir / L"junk.lrc", "[00:00.00]x");
    writeBytes(dir / L"huge.lrc", std::string(1100000, 'a'));
    auto lrc = lyrics::readLyricsFile(dir / L"song.lrc");
    CHECK(lrc && lrc->synced && lrc->lines.size() == 2 && lrc->source == lyrics::kSourceUserFile && lrc->lines[1].timeMs == 3500);
    auto txt = lyrics::readLyricsFile(dir / L"song.txt");
    CHECK(txt && !txt->synced && txt->lines.size() == 2 && txt->lines[1].text == "Second");
    CHECK(!lyrics::readLyricsFile(dir / L"missing.lrc") && !lyrics::readLyricsFile(dir / L"junk.lrc"));
    CHECK(!lyrics::readLyricsFile(dir / L"huge.lrc") && !lyrics::readLyricsFile({}));

    // The choices, next to the offsets in the same file.
    using CK = lyrics::Choice::Kind;
    const fs::path file = g_dir / L"choices" / L"lyrics-offsets.json";
    fs::create_directories(file.parent_path());
    std::string stored;
    {
        lyrics::Offsets o(file);
        CHECK(o.choice("t1").kind == CK::Auto);
        CHECK(o.fileDir() == file.parent_path() / L"lyrics");
        o.set("t1", 500);
        o.setChoice("t1", {CK::Lrclib, 3204719, {}});
        o.setChoice("t3", {CK::None, 0, {}});
        stored = o.importFile("yt:t4", dir / L"song.lrc");
        CHECK(stored == "yt_t4.lrc" && fs::exists(o.fileDir() / stored));
        CHECK(o.importFile("t5", dir / L"junk.lrc").empty() && o.importFile("", dir / L"song.lrc").empty());
        o.setChoice("yt:t4", {CK::File, 0, stored});
        o.setChoice("", {CK::None, 0, {}});   // ignored
    }
    {
        lyrics::Offsets o(file);   // reloaded
        CHECK(o.offsetMs("t1") == 500);
        CHECK((o.choice("t1") == lyrics::Choice{CK::Lrclib, 3204719, {}}));
        CHECK(o.choice("t3").kind == CK::None);
        CHECK((o.choice("yt:t4") == lyrics::Choice{CK::File, 0, stored}));
        // The stored copy reads like the original.
        auto copy = lyrics::readLyricsFile(o.fileDir() / stored);
        CHECK(copy && copy->synced && copy->lines.size() == 2);
        o.setChoice("t1", {});   // back to automatic: removed
        o.setChoice("yt:t4", {CK::None, 0, {}});   // the picked file is no longer used: deleted
        CHECK(!fs::exists(o.fileDir() / stored));
    }
    {
        lyrics::Offsets o(file);
        CHECK(o.choice("t1").kind == CK::Auto && o.offsetMs("t1") == 500);   // the offset is the app's to reset
        CHECK(o.choice("yt:t4").kind == CK::None);
    }
    // A hand-edited file name pointing out of the folder is never used; neither is an unknown kind (also "spotify",
    // which older versions wrote) or a source that isn't a word-level one.
    writeBytes(file, R"({"v":1,"offsets":{},"choices":{"a":{"k":"file","f":"..\\..\\secret.lrc","at":1},
                        "b":{"k":"file","f":"C:\\x.lrc","at":1},"c":{"k":"lrclib","id":0,"at":1},"d":{"k":"bogus"},
                        "e":{"k":"lrclib","id":12,"at":1},"f":{"k":"spotify","at":1},
                        "g":{"k":"source","s":"lrclib","at":1},"h":{"k":"source","s":"kugou","at":1}}})");
    {
        lyrics::Offsets o(file);
        CHECK(o.choice("a").kind == CK::Auto && o.choice("b").kind == CK::Auto && o.choice("c").kind == CK::Auto);
        CHECK(o.choice("d").kind == CK::Auto && o.choice("e").lrclibId == 12);
        CHECK(o.choice("f").kind == CK::Auto && o.choice("g").kind == CK::Auto);
        CHECK(o.choice("h").kind == CK::Source && o.choice("h").source == lyrics::kSourceKugou);
    }

    // fetch() with a pick. These queries have no title, so the chain never goes online here.
    auto picked = [&](lyrics::Choice c) {
        lyrics::Query q = query("pick:" + std::to_string(static_cast<int>(c.kind)) + std::to_string(c.lrclibId));
        q.title.clear();
        q.choice = c;
        return q;
    };
    // None: no lyrics, whatever the file next to the song says.
    {
        lyrics::Query q = picked({CK::None, 0, {}});
        writeBytes(dir / L"track.mp3", std::string("\xFF\xFB\x90\x00", 4));
        writeBytes(dir / L"track.lrc", "[00:00.50]Sidecar line\n[00:01.50]Another\n");
        q.audioPath = dir / L"track.mp3";
        CHECK(!lyrics::fetch(q));
        q.choice = {};   // automatic: the sidecar
        auto side = lyrics::fetch(q);
        CHECK(side && side->source == lyrics::kSourceFile);
        // A picked file wins over the sidecar.
        q.choice = {CK::File, 0, "song.lrc"};
        q.choiceFile = dir / L"song.lrc";
        auto own = lyrics::fetch(q);
        CHECK(own && own->source == lyrics::kSourceUserFile && own->lines[0].text == "First line");
        // ... and a picked file that is gone leaves it to the chain.
        q.choiceFile = dir / L"gone.lrc";
        own = lyrics::fetch(q);
        CHECK(own && own->source == lyrics::kSourceFile);
    }
    // An LRCLIB record picked from the search: remembered first, then fetched without a request.
    {
        lyrics::rememberRecord(hits[1]);
        CHECK(fs::exists(cacheFile("lrclib-4798263")));
        const int sent = g_requests;
        auto rec = lyrics::fetch(picked({CK::Lrclib, 4798263, {}}));
        CHECK(rec && !rec->synced && rec->lrclibId == 4798263 && rec->lines[0].text == "Is this the real life?");
        CHECK(g_requests == sent);
    }
    // The LRCLIB id is kept in the chain's cache entries too (the picker marks the record on screen).
    {
        Lyrics l = hits[0].lyrics;
        plant("lid:1", {{"v", 2}, {"found", true}, {"at", static_cast<int64_t>(time(nullptr))}, {"synced", true}, {"lid", 3204719},
                        {"lines", {{1340, "Is this the real life?"}, {7460, "Is this just fantasy?"}}}});
        lyrics::Query q = query("lid:1");
        auto cached = lyrics::fetch(q);
        CHECK(cached && cached->lrclibId == 3204719);
    }
}

int main(int argc, char** argv) {
    st::testenv::utf8Console();
    // runs may overlap
    g_dir = st::testenv::tempDir() / ("shadetube_lyrics_test_" + std::to_string(st::testenv::pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    st::testenv::setEnv("SHADETUBE_DATA_DIR", g_dir);   // before anything asks paths::appData()
    // Offline: a request of the lyrics sources is refused here (and counted).
    lyrics::setTransport([](const std::string&, const YoutubeExplode::Http::Headers&, const YoutubeExplode::CancellationToken&) {
        ++g_requests;
        YoutubeExplode::Http::HttpResponse r;
        r.statusCode = 503;
        return r;
    });

    testLrc();
    testId3();
    testLocal();
    testTimeline();
    testCache();
    const int cacheRequests = g_requests;   // the cache test's refused LRCLIB requests (counted there)
    testOffsets();
    testPicker();
    CHECK(g_requests == cacheRequests);   // nothing else went out
    lyrics::setTransport({});
    if (argc > 1 && std::string(argv[1]) == "search") {   // LRCLIB's free-text search for the picker (read-only)
        const std::string text = argc > 2 ? argv[2] : "queen bohemian rhapsody";
        auto hits = lyrics::search(text);
        CHECK(hits && !hits->empty());
        if (hits) {
            lyrics::rankHits(*hits, argc > 3 ? std::atoi(argv[3]) : 355);
            for (const auto& h : *hits)
                std::printf("  %lld  %s - %s  [%s] %ds %s  \"%s\"\n", static_cast<long long>(h.id), h.artist.c_str(), h.title.c_str(),
                            h.album.c_str(), h.durationSec, h.instrumental ? "instrumental" : h.synced ? "synced" : "plain",
                            lyrics::previewText(h.lyrics).c_str());
            // A picked record comes back by id when it isn't cached.
            if (!hits->empty()) {
                lyrics::Query q;
                q.cacheKey = "live:pick";
                q.choice = {lyrics::Choice::Kind::Lrclib, hits->front().id, {}};
                auto got = lyrics::fetch(q);
                CHECK(got && got->lrclibId == hits->front().id);
                std::printf("  record %lld by id: %s\n", static_cast<long long>(hits->front().id), got ? "ok" : "FAILED");
            }
        }
    }

    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall lyrics checks passed\n");
    return 0;
}
