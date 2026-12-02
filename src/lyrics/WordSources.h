#pragma once
// Word-by-word (syllable) synced lyrics, and the order of the online lyrics sources (Ayarlar › Şarkı sözleri).
//
// Sources, all keyless (measured 2026-12-02 with 20 popular songs in English, Turkish, Spanish, Korean, Japanese,
// German, French and Chinese; docs/DEVELOPMENT.md 3.81 "Word-by-word lyrics and the lyrics sources"):
//   betterlyrics  Apple Music's TTML from BetterLyrics' public cache: GET api.betterlyrics.org/getLyrics?s=&a=&al=&d=
//                 -> {"ttml": "<tt ...>"}. Songs someone played with the Better Lyrics extension are cached and free
//                 to read; an uncached one answers 401 (a key is needed, none are issued) and counts as "none".
//   apple         Apple Music's TTML through the Paxsenix proxy: the song's Apple id from Apple's own public iTunes
//                 Search API (itunes.apple.com/search?term=&entity=song[&country=], in the catalog of the song's
//                 letters, the US one, then the app language's: Query::storefront), then lyrics.paxsenix.org/
//                 apple-music/lyrics?id=<id> -> {"type": "Syllable" | "Line", "ttmlContent": "<tt ...>"}. Reaches
//                 uncached songs (Turkish ones), slower (0.5-3 s) and sometimes "busy" (503: tried again later).
//   kugou         KuGou: lyrics.kugou.com/search?keyword=<artist - title>&duration= -> candidates {id, accesskey},
//                 then /download?fmt=krc -> base64 "krc1" + XOR + zlib = KRC text, "[start,dur]<offset,dur,0>word...".
//   netease       NetEase Cloud Music: music.163.com/api/cloudsearch/pc?s=&type=1 -> songs, then /api/song/lyric/v1
//                 ?id=&yv=-1 -> "yrc" ("[start,dur](start,dur,0)word...", absolute times), else its line LRC.
//   (LRCLIB and Spotify stay in lyrics/Lyrics.cpp and app/LyricsService; enhanced LRC "<mm:ss.xx>word" from any of
//   them, and from local .lrc files, is read by parseLrc.)
// Left out: Musixmatch's richsync needs a user token taken from its desktop app (against its terms); QQ Music's QRC
// needs its client's DES keys; the "lyricsplus" worker is gone (Cloudflare 1042).
//
// Matching (matchScore): title, artist and length (within kMatchToleranceSec) after folding case, accents, Turkish
// i / ı and brackets (lyrics/LyricSearch foldTitle); a version word (live, remix, acoustic...) on one side only, another
// title or artist, or a length further off rejects a candidate. Among equally good candidates word-level lyrics win.
//
// Blocking: call from a worker thread. Standalone (core only): tests compile it directly and replace the network with
// setTransport().
#include "lyrics/Lyrics.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <YoutubeExplode/Http/HttpClient.hpp>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::lyrics {

// ---- The sources and their order ------------------------------------------------------------------------------------

struct SourceInfo {
    const char* id;
    bool wordLevel;     // can give word timing
    bool defaultOn;
};
// Every online source, in the default order: betterlyrics, apple, lrclib, spotify, kugou, netease (NetEase off: slow,
// and Apple's lyrics already cover most of what it has).
const std::vector<SourceInfo>& knownSources();
bool isWordSource(std::string_view id);   // betterlyrics, apple, kugou, netease

struct SourceSetting {
    std::string id;
    bool on = true;
    bool operator==(const SourceSetting&) const = default;
};
// Settings::lyricsSources ("betterlyrics,apple,lrclib,-netease,...": "-" = off; "" = the default) -> every known
// source once, in the stored order. Unknown ids and repeats are dropped; a source the text doesn't name (one added in a
// later version) goes in at its default place with its default state.
std::vector<SourceSetting> parseSourceOrder(std::string_view setting);
std::string formatSourceOrder(const std::vector<SourceSetting>& order);
// The ids switched on, in order (Query::order).
std::vector<std::string> enabledSources(std::string_view setting);
std::vector<std::string> defaultOrder();

// ---- Parsers (offline) ------------------------------------------------------------------------------------------------

// Apple's TTML (BetterLyrics, Paxsenix): <p> lines with begin / end, <span> words (itunes:timing="Word"; "Line" = lines
// only), ttm:role="x-bg" background vocals, ttm:agent voices (person agents alternate sides: a duet; group = both),
// x-translation / x-roman spans and the head's translations / transliterations skipped. Times "h:mm:ss.fff", "m:ss.fff"
// or "ss.fff"; <audio lyricOffset> is left out (it is the Dolby Atmos mix's). The head's translations become
// Lyrics::translations. `durationMs` gets <body dur> (0 = none). nullopt = no line.
std::optional<Lyrics> parseTtml(std::string_view xml, int* durationMs = nullptr);

// KuGou's KRC download: "krc1", then bytes XOR-ed with KuGou's 16-byte key, then a zlib stream. nullopt = not a KRC.
std::optional<std::string> decryptKrc(std::string_view bytes);
// KRC text: "[ti:] [ar:] [offset:]" tags, "[start,dur]<offset,dur,0>word..." lines (word times relative to the line),
// HTML entities in the text. Credit lines ("作词：…", "Composed by：…") and a leading "title - artist" line are dropped.
// `title` / `artist` get the tags when given.
std::optional<Lyrics> parseKrc(std::string_view text, std::string* title = nullptr, std::string* artist = nullptr);
// NetEase's YRC: "[start,dur](start,dur,0)word..." lines (absolute times), JSON credit lines ({"t":…}) skipped.
std::optional<Lyrics> parseYrc(std::string_view text);
// Credit lines and a leading "title - artist" line out of line lyrics (KuGou, NetEase). Exposed for tests.
void dropCredits(Lyrics& l, const std::string& title, const std::string& artist);

// ---- Matching --------------------------------------------------------------------------------------------------------

inline constexpr int kMatchToleranceSec = 3;
struct Candidate {
    std::string title, artist, album;   // artist: as the source names it ("A, B & C" is split)
    int durationMs = 0;                 // 0 = unknown
};
// -1 = not the song asked for; else 0..100 (title 50 / 35 / 25: the same, one runs on by whole words, most words
// shared; artist 30, or 10 when the source names none / writes it in another script while title and length agree;
// length 20 / 15 / 10 within 1 / 2 / 3 s, 5 when unknown).
int matchScore(const Query& q, const Candidate& c);

// ---- Asking a source ---------------------------------------------------------------------------------------------------

// Asks a word-level source (isWordSource) for the song of `q`. Found / NotFound (cached as tried) / Failed (offline,
// busy, rate-limited: asked again next time). Requests to one source are spaced out (BetterLyrics 1 s, Apple 2 s,
// KuGou 0.5 s, NetEase 1 s), so a batch of downloads stays within their limits.
ProviderResult askWordSource(std::string_view id, const Query& q, const YoutubeExplode::CancellationToken& ct = {});

// The lyrics picker: up to two hits of a word-level source for the free text `text` ("" = the song's own title and
// artist), the closest first (the source's lyrics.source set). nullopt = the source couldn't be asked.
std::optional<std::vector<SearchHit>> searchWordSource(std::string_view id, const Query& q, const std::string& text,
                                                       const YoutubeExplode::CancellationToken& ct = {});

// Every request of the lyrics sources (LRCLIB included) goes through this; tests plant a fake (unset = the shared
// HTTP client).
using Transport = std::function<YoutubeExplode::Http::HttpResponse(
    const std::string& url, const YoutubeExplode::Http::Headers& headers, const YoutubeExplode::CancellationToken& ct)>;
void setTransport(Transport t);
YoutubeExplode::Http::HttpResponse sourceGet(const std::string& url, YoutubeExplode::Http::Headers headers,
                                             const YoutubeExplode::CancellationToken& ct);

} // namespace st::lyrics
