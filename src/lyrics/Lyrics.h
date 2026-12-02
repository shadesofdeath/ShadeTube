#pragma once
// Song lyrics: the online sources in the user's order (Ayarlar › Şarkı sözleri; lyrics/WordSources): Apple Music's
// word-by-word lyrics through BetterLyrics' cache and the Paxsenix proxy, LRCLIB (https://lrclib.net, free, no key -
// the same source Spotube uses), an optional provider the app layer plugs in (Spotify's own lyrics when logged in),
// KuGou (KRC) and NetEase (YRC); plus the user's own files for items that play from disk (a sidecar "<same name>.lrc",
// else lyrics embedded in the file's tags).
//
// fetch() is blocking; call it from a worker thread. Online results are cached on disk (cache/lyrics/<trackId>.json)
// together with the providers already asked, including negative results (for 7 days), so a track without lyrics is
// never re-queried and a provider added later (the user logs in to Spotify, moves a source up) is still asked once.
// Standalone (core only): tests compile it directly.
#include <YoutubeExplode/Common/Cancellation.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace st::lyrics {

// A timed piece of a line (enhanced LRC "<mm:ss.xx>word", a TTML <span>, a KRC / YRC syllable). A line's words
// concatenate to its text.
struct Word {
    int timeMs = 0;
    std::string text;     // UTF-8, with its trailing space
    int endMs = -1;       // when it is sung to the end (TTML, KRC, YRC, an eLRC end mark); -1 = unknown
};

// Who sings a line (a TTML agent): the only / first voice, the other voice of a duet (drawn on the other side), both.
enum class Voice : uint8_t { One, Two, Both };

struct Line {
    int timeMs = 0;       // -1 for unsynced lines
    std::string text;     // UTF-8; empty text = instrumental gap
    std::vector<Word> words;   // empty = timed per line only
    int endMs = -1;       // when its singing ends (TTML, KRC, YRC); -1 = unknown (the next line's start)
    Voice voice = Voice::One;
    // Background vocals over this line (TTML ttm:role="x-bg"): their words (times absolute) and text, without the
    // parentheses the source puts around them. Drawn smaller under the line.
    std::string bgText;
    std::vector<Word> bg;
};

// Where lyrics came from (Lyrics::source).
inline constexpr const char* kSourceLrclib = "lrclib";
inline constexpr const char* kSourceSpotify = "spotify";
inline constexpr const char* kSourceFile = "file";   // sidecar .lrc next to the audio file
inline constexpr const char* kSourceTag = "tag";     // embedded in the audio file (ID3 SYLT / USLT, System.Music.Lyrics)
inline constexpr const char* kSourceUserFile = "userfile";   // a .lrc / .txt the user picked for the track (Choice)
// The word-level sources (lyrics/WordSources).
inline constexpr const char* kSourceBetterLyrics = "betterlyrics";   // Apple Music's TTML from BetterLyrics' cache
inline constexpr const char* kSourceApple = "apple";                 // Apple Music's TTML through the Paxsenix proxy
inline constexpr const char* kSourceKugou = "kugou";                 // KuGou KRC
inline constexpr const char* kSourceNetease = "netease";             // NetEase YRC

struct Lyrics {
    bool synced = false;
    bool instrumental = false;
    std::vector<Line> lines;
    std::string source;   // kSource*; "" = unknown (old cache entries: LRCLIB)
    int64_t lrclibId = 0; // the LRCLIB record they came from (0 = another source, or cached before it was kept)
    std::string language; // the lyrics' language when the source names it (Spotify: "tr", "en"...), "" = unknown
    // Translations the source carries (Spotify's "alternatives"), by language code; each list is aligned with
    // `lines` ("" = no translation for that line).
    std::map<std::string, std::vector<std::string>> translations;

    // Synced word by word: some line carries word times.
    bool wordSynced() const;
    // A duet: some line is sung by the other voice (Voice::Two).
    bool duet() const;
};

// What a provider answered: lyrics, a definitive "none" (cached), or a failure worth retrying later (not cached).
struct ProviderResult {
    enum class Kind { Found, NotFound, Failed };
    Kind kind = Kind::Failed;
    Lyrics lyrics;
};
using Provider = std::function<ProviderResult(const YoutubeExplode::CancellationToken&)>;

// The user's pick for a track ("Yanlış sözler mi?"), stored with its timing offset (Offsets). Auto = the provider
// chain decides.
struct Choice {
    enum class Kind { Auto, Lrclib, Spotify, File, None, Source };
    Kind kind = Kind::Auto;
    int64_t lrclibId = 0;   // Kind::Lrclib: the record
    std::string file;       // Kind::File: the stored copy's name in Offsets::fileDir()
    std::string source;     // Kind::Source: a word-level source (kSourceKugou...); its lyrics as picked are cached
    bool operator==(const Choice&) const = default;
};

struct Query {
    std::string cacheKey;          // catalog track id (MBID / spotify: URI / local: id)
    std::string title;
    std::string artist;            // primary artist
    std::vector<std::string> artists;   // every credited artist (matching; empty = the primary one)
    std::string album;
    int durationSec = 0;
    // The online sources to ask, in this order (kSource* ids: lrclib, spotify = the fallback below, betterlyrics,
    // apple, kugou, netease); unset = the default order (lyrics/WordSources: defaultOrder()). The first one with
    // word-by-word (or instrumental) lyrics wins; synced lines are kept while the word-level sources after them are
    // asked, plain text while any are.
    std::optional<std::vector<std::string>> order;
    // Apple's catalog country to look in after the song's own ("jp" for kana, "tr" for Turkish letters...) and the
    // US one: the one of the app's language ("tr", "de"...; "" = none). Catalogs differ: many Turkish songs are only
    // in the Turkish one.
    std::string storefront;
    // The file this item plays from (a local file or a download), "" = streamed. Its synced sidecar .lrc or embedded
    // synced lyrics win over every online source; unsynced ones are kept when the online sources have nothing synced.
    std::filesystem::path audioPath;
    // The app's own provider (Spotify's lyrics), asked where `fallbackName` stands in `order` (once per track).
    std::string fallbackName;      // e.g. kSourceSpotify
    Provider fallback;
    // The user's pick, which wins over the chain: an LRCLIB record (cache\lyrics\lrclib-<id>.json, else
    // /api/get/<id>), the fallback provider's lyrics (cached as "<cacheKey>~<fallbackName>"), a word-level source's
    // lyrics as picked (cached as "<cacheKey>~<source>", else that source asked again), the file `choiceFile` (the
    // stored copy, resolved by the app), or no lyrics at all. A pick that can't be had right now (offline, the file
    // gone, no fallback provider) falls back to the chain; Spotify answering "none" for a Spotify pick is none.
    Choice choice;
    std::filesystem::path choiceFile;
};

// nullopt = not found (or network error; errors are not negatively cached), or the choice is Choice::Kind::None.
std::optional<Lyrics> fetch(const Query& q, const YoutubeExplode::CancellationToken& ct = {});

// The User-Agent the lyrics services are sent (LRCLIB asks clients to name themselves).
std::string userAgent();

// ---- "Yanlış sözler mi?": LRCLIB's search for the picker --------------------------------------------------------
struct SearchHit {
    int64_t id = 0;                // LRCLIB's record id (0 for the other sources)
    std::string title, artist, album;
    int durationSec = 0;           // 0 = unknown
    bool synced = false;
    bool instrumental = false;
    Lyrics lyrics;                 // the record's lyrics (synced ones when it has both); its source in lyrics.source
};
// GET /api/search?q=<text>: the usable records (junk and empty ones dropped, at most 20 as LRCLIB sends them).
// nullopt = the request failed (offline, HTTP error).
std::optional<std::vector<SearchHit>> search(const std::string& text, const YoutubeExplode::CancellationToken& ct = {});
std::vector<SearchHit> parseSearch(const std::string& body);   // the search's JSON array (tests)
// The picker's order for a song of `durationSec` (0 = unknown: unchanged): records within 5 s first (synced before
// plain, then the closest), then the rest by distance. Stable.
void rankHits(std::vector<SearchHit>& hits, int durationSec);
// Puts a picked record's lyrics into the cache, so fetch() with Choice{Lrclib, id} needs no request. Worker thread.
void rememberRecord(const SearchHit& hit);
// The same for a word-level source's hit picked for the track `cacheKey`: fetch() with Choice{Source, hit's source}
// reads it back. Worker thread.
void rememberSourcePick(const std::string& cacheKey, const SearchHit& hit);
// The picker's text preview of lyrics: their first `lines` lines with words, joined with " / ".
std::string previewText(const Lyrics& l, size_t lines = 2);
// Reads a .lrc / .txt (any encoding decodeText knows) as lyrics: synced when it has timestamps. nullopt when it is
// missing, larger than 1 MB or holds nothing usable.
std::optional<Lyrics> readLyricsFile(const std::filesystem::path& path);

// Parses "[mm:ss.xx] text" LRC content (multiple timestamps per line, [offset:], enhanced-LRC word timestamps).
Lyrics parseLrc(const std::string& lrc);
// Lyrics as LRC text ("[mm:ss.xx]text" per line, word timestamps kept), optionally with [ti:] / [ar:] / [al:] tags.
// Unsynced lyrics give plain lines.
std::string toLrc(const Lyrics& l, const std::string& title = {}, const std::string& artist = {},
                  const std::string& album = {});
// Plain text, one line per line (instrumental gaps as empty lines).
std::string toPlainText(const Lyrics& l);

// Spotify's color-lyrics JSON (spclient /color-lyrics/v2/track/<id>) -> Lyrics (source kSourceSpotify, its language
// and translations: "alternatives":[{"language":"en","lines":["...", ...]}], one string per entry of "lines"). nullopt
// when the body has no usable lines.
std::optional<Lyrics> parseSpotify(const std::string& body);

// Lyrics stored with an audio file: `<stem>.lrc` next to it, else its tags (MP3: ID3v2 SYLT, then USLT - read here;
// other formats: the Windows property system's System.Music.Lyrics). nullopt when there are none. Any thread;
// initializes COM for the property system when needed.
std::optional<Lyrics> readLocal(const std::filesystem::path& audioPath);
std::filesystem::path sidecarPath(const std::filesystem::path& audioPath);   // <dir>\<stem>.lrc
// Reads a text file of unknown encoding (UTF-8 with / without BOM, UTF-16 LE / BE with BOM, else the ANSI code page)
// as UTF-8. Exposed for tests.
std::string decodeText(const std::string& bytes);
// The lyrics frames of an ID3v2 tag at the start of `bytes` (v2.3 / v2.4; whole-tag and per-frame unsynchronisation).
// SYLT (synced, ms timestamps) wins over USLT; an USLT text that is LRC counts as synced. Exposed for tests.
std::optional<Lyrics> readId3Lyrics(const std::string& bytes);

// Index of the line active at `positionMs` (last line with timeMs <= position), -1 before the first.
int activeLine(const Lyrics& l, int positionMs);

// Lyrics are timed to the song. A YouTube music video carries parts the song doesn't have (an intro skit, a sponsor
// spot: the SponsorBlock segments the player skips): songTime() takes the ones before a media position out (a position
// inside one maps to its start), mediaTime() is the inverse. `extra`: sorted, non-overlapping [start, end) in ms.
using Ranges = std::vector<std::pair<int64_t, int64_t>>;
int64_t songTime(int64_t mediaMs, const Ranges& extra);
int64_t mediaTime(int64_t songMs, const Ranges& extra);

// Per-track lyrics settings, %LOCALAPPDATA%\ShadeTube\lyrics-offsets.json: the timing correction (+ = lyrics later)
// and the user's choice of lyrics ("Yanlış sözler mi?"), whose picked files are kept in fileDir() (lyrics\ next to
// it). {"v":1, "offsets":{"<id>":[ms, at]}, "choices":{"<id>":{"k":"lrclib"|"spotify"|"file"|"none", "id":n, "f":
// "<name>", "at":n}}}. Thread-safe.
class Offsets {
public:
    static Offsets& get();                         // the app's store (paths::appData())
    explicit Offsets(std::filesystem::path file);  // tests
    int offsetMs(const std::string& trackId);      // 0 when none
    // Stores (0 removes) and writes the file. The value is clamped to +-kMaxMs. Returns the stored value.
    int set(const std::string& trackId, int ms);
    Choice choice(const std::string& trackId);     // Auto when none
    // Stores (Auto removes) and writes the file. A picked file the new choice no longer uses is deleted.
    void setChoice(const std::string& trackId, const Choice& c);
    std::filesystem::path fileDir() const;         // where picked files are kept
    // Copies a user's .lrc / .txt for `trackId` into fileDir() (as UTF-8 with the original bytes' text). Returns the
    // stored name, "" when the file holds no usable lyrics (readLyricsFile) or can't be written.
    std::string importFile(const std::string& trackId, const std::filesystem::path& source);
    // Stores lyrics text (LRC or plain, UTF-8) for `trackId` the way importFile() stores a picked file: the synchronizer
    // saving its result. Returns the stored name for Choice::Kind::File, "" when it holds no usable lyrics or can't be
    // written.
    std::string storeText(const std::string& trackId, const std::string& text);
    static constexpr int kMaxMs = 30000;
    static constexpr size_t kMaxEntries = 5000;    // oldest changes dropped beyond this (per kind)

private:
    void loadLocked();
    void saveLocked();
    std::mutex mutex_;
    std::filesystem::path file_;
    bool loaded_ = false;
    struct Entry {
        int ms = 0;
        int64_t at = 0;   // unix seconds of the last change
    };
    std::map<std::string, Entry> entries_;
    struct ChoiceEntry {
        Choice choice;
        int64_t at = 0;
    };
    std::map<std::string, ChoiceEntry> choices_;
};

} // namespace st::lyrics
