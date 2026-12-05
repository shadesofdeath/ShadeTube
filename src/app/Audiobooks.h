#pragma once
// Sesli kitaplar: free public-domain audiobooks read by LibriVox's volunteers (no key, no account). Standalone (core +
// catalog + app/Podcasts' models) so tests compile it directly; the pages and the wiring live in
// app/AudiobooksPage.cpp.
//
// Data. Lists come from archive.org's search over its "librivoxaudio" collection (advancedsearch.php: words of the
// title or the author, the most downloaded / the newest, a language), where every LibriVox recording has an item whose
// call_number is LibriVox's project id. LibriVox's own API can't do that (titles match only from their start, without
// a leading article, authors only by the exact last name, and its language parameter is ignored), so it is used for
// what it has: a book with its sections, readers, lengths and genres (api/feed/audiobooks?id=<id>&extended=1), the
// genres' lists (genre=<name>) and the search when archive.org can't be reached (title=^<words>, author=<last word>).
// A book's cover is its RSS feed's itunes:image (librivox.org/rss/<id>), else archive.org's tile of its item
// (services/img/<identifier>), which the cards use; a book without either gets a cover drawn in the app's style.
// Requests carry the app's User-Agent; lists are kept in memory for 10 minutes, books on disk (cache\audiobooks) for a
// week (and used when offline).
//
// Playback. A book is a podcast feed "https://librivox.org/rss/<id>" (podcast::isAudiobookFeed) whose episodes are its
// sections in reading order: they play, resume, speed up, download and stay out of the music statistics, the scrobbles
// and the play history exactly as podcast episodes do. This module adds the book around them: where its listener is,
// the books in the library, the summaries the pages show (audiobooks.json).
#include "app/Podcasts.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::app::audiobook {

using YoutubeExplode::CancellationToken;

struct AudiobookError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---- Models -----------------------------------------------------------------------------------------------------------

// A book as lists show it (a search hit, a chart entry, a library entry).
struct Summary {
    std::string id;                 // LibriVox's project id (digits)
    std::string title;
    std::string author;             // the first author ("Various" for collections); "" = unknown
    std::string language;           // LibriVox's English name ("English", "German"); "" = unknown
    std::string identifier;         // archive.org item ("pride_and_prejudice_librivox"); "" = unknown
    std::string cover;              // the full cover (the RSS feed's), "" = not known yet
    int64_t totalMs = 0;            // 0 = unknown
    int64_t downloads = 0;          // archive.org's count (popularity); 0 = unknown

    std::string thumb() const;      // archive.org's tile of the item (180 px), "" without an identifier
    std::string image() const;      // the cover, else the tile
    bool operator==(const Summary&) const = default;
};

struct Section {
    int number = 0;                 // LibriVox's section_number (reading order)
    std::string title;
    std::string url;                // the MP3 (archive.org)
    int64_t durationMs = 0;         // 0 = unknown
    std::vector<std::string> readers;
    bool operator==(const Section&) const = default;
};

struct Book : Summary {
    std::string description;        // plain text
    std::vector<std::string> authors;
    std::vector<std::string> translators;
    std::vector<std::string> genres;
    std::string year;               // the text's copyright year ("1813"), "" = unknown
    std::string librivoxUrl;        // the catalog page
    std::string textUrl;            // the text read (Project Gutenberg...), "" = none
    std::vector<Section> sections;  // reading order

    std::vector<std::string> readers() const;   // distinct, in reading order
    std::string feedUrl() const;                // "https://librivox.org/rss/<id>"
};

// ---- Languages --------------------------------------------------------------------------------------------------------
// LibriVox names a book's language in English ("German"); archive.org's items carry ISO 639-2 codes ("deu", "ger").
struct Language {
    std::string_view name;          // LibriVox's name
    std::string_view native;        // how its readers write it ("Deutsch"): the chips' labels
    std::string_view ui;            // the app's UI language with it ("de"), "" = none
    std::string_view codes[2];      // archive.org's codes ("" = none)
};
std::span<const Language> languages();
const Language* languageNamed(std::string_view name);            // case-insensitive; nullptr = not in the table
std::string languageOfCode(std::string_view code);               // "deu" -> "German"; unknown -> ""
std::string languageOfUi(std::string_view uiCode);               // "de" -> "German"; "" = none
std::wstring nativeLanguageName(std::string_view name);          // "Deutsch"; unknown -> the name as given
inline constexpr std::string_view kAnyLanguage = "*";            // the browse language "every language"
// The browse language for a UI language: its own where LibriVox has many books in it (en, de, es, fr, pt, ru, ja),
// else English (Turkish, Ukrainian, Indonesian, Korean: a handful of books each).
std::string defaultLanguage(std::string_view uiCode);

// The books in `language` first (case-insensitive), the rest after them, each part in its order.
std::vector<Summary> preferLanguage(std::vector<Summary> books, std::string_view language);
std::vector<Summary> onlyLanguage(const std::vector<Summary>& books, std::string_view language);
// The languages among `books` with their counts: `first` first (when present), then the most common.
std::vector<std::pair<std::string, int>> languageCounts(const std::vector<Summary>& books, std::string_view first);

// ---- Genres -----------------------------------------------------------------------------------------------------------
// The browse page's genres: LibriVox's names (what genre=<name> takes), in the order the page lists them.
std::span<const std::string_view> genres();
bool isGenre(std::string_view name);
std::wstring genreLabel(std::string_view name);   // in the UI language; another genre: its LibriVox name

// ---- Requests and answers ---------------------------------------------------------------------------------------------

enum class Order { Popular, Recent };
inline constexpr int kPageRows = 50;

// archive.org's search over the LibriVox collection: `words` in the title or the author (all of them; "" = every book),
// `language` (LibriVox's name, "" = any), most downloaded or newest first (only those whose cover is up), `page` from 1.
std::string searchUrl(const std::string& base, std::string_view words, std::string_view language, Order order, int rows, int page);
// LibriVox's API: one book with its sections; a genre's books; the title / author fallback search.
std::string bookUrl(const std::string& base, std::string_view id);
std::string genreUrl(const std::string& base, std::string_view genre, int limit, int offset);
std::string titleUrl(const std::string& base, std::string_view titleStart, int limit);
std::string authorUrl(const std::string& base, std::string_view lastName, int limit);

// Parsers (malformed JSON throws AudiobookError; entries of the wrong shape are skipped). An archive.org hit without
// a LibriVox id (the collection's cover-art and M4B bundle items) is no book and left out.
std::vector<Summary> parseSearch(std::string_view json, int64_t* found = nullptr);
std::vector<Summary> parseBooks(std::string_view json);   // the API's list answer ({"books":[...]}; {"error":...} = none)
Book parseBook(std::string_view json);                      // the API's answer for one book (extended); none -> throws
std::string parseCover(std::string_view rss);               // the feed's itunes:image ("" = none)
// "Pride and Prejudice" by LibriVox, "The Furthest Fury" by archive.org: the API leaves a leading article out of its
// titles. The archive.org title when it is the API's with a short first word before it, else the API's.
std::string fullTitle(std::string_view apiTitle, std::string_view archiveTitle);

nlohmann::json toJson(const Summary& s);
Summary summaryFromJson(const nlohmann::json& j);   // throws on a wrong shape
nlohmann::json toJson(const Book& b);
Book bookFromJson(const nlohmann::json& j);

// ---- Player model -----------------------------------------------------------------------------------------------------

inline constexpr std::string_view kFeedPrefix = "https://librivox.org/rss/";
std::string feedUrl(std::string_view bookId);
std::string bookIdOfFeed(std::string_view feedUrl);   // "" = not a book's feed
// The sections as podcast episodes of the book's feed, in reading order (title = the section's, show = the book's,
// author = its authors, notes = its description, the cover, section_number as the episode number).
std::vector<podcast::Episode> episodes(const Book& b);
// The book of a podcast episode id the store knows ("" = an ordinary podcast episode or unknown).
std::string bookOfEpisode(const podcast::Store& store, const std::string& episodeId);

// Where to continue a book: the section heard last (the latest change in the podcast store), at its resume position;
// one heard to the end hands over to the next section; the last one heard to the end = finished (it starts over).
struct Resume {
    size_t index = 0;
    int64_t positionMs = 0;         // podcast::Store::resumePosition of that section
    bool started = false;           // anything heard yet
    bool finished = false;
};
Resume resumePoint(const std::vector<podcast::Episode>& sections, const podcast::Store& store);
// The book's progress for the pages: sections heard to the end, the time heard and the whole length (a section's
// measured length when the store has one). `liveId` / `livePosMs`: the section playing now and where it is.
struct Progress {
    size_t done = 0;
    int64_t heardMs = 0, totalMs = 0;
    int64_t leftMs() const { return totalMs > heardMs ? totalMs - heardMs : 0; }
};
Progress progressOf(const std::vector<podcast::Episode>& sections, const podcast::Store& store, const std::string& liveId = {},
                    int64_t livePosMs = 0);

// ---- Client -----------------------------------------------------------------------------------------------------------

class Client {
public:
    static constexpr auto kListTtl = std::chrono::minutes(10);
    static constexpr auto kBookTtl = std::chrono::hours(24 * 7);
    static Client& shared();
    Client();
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void setUserAgent(std::string userAgent);   // the app's ("ShadeTube/<ver> (+https://github.com/...)")
    void setCacheDir(std::filesystem::path dir);   // books on disk; "" = none
    // Tests: where requests go instead of https://librivox.org and https://archive.org.
    void setBaseUrls(std::string librivox, std::string archive);

    // Worker threads only. These throw AudiobookError (network, HTTP status, bad data) or OperationCanceledException.
    // search: archive.org's word search, most downloaded first; when archive.org fails, LibriVox's title / author
    // search. browse: popular / recent books in `language` ("" = any). genre: LibriVox's genre list (oldest first).
    std::vector<Summary> search(const std::string& words, int rows, const CancellationToken& ct = {});
    std::vector<Summary> browse(Order order, const std::string& language, int rows, int page, const CancellationToken& ct = {});
    std::vector<Summary> genre(const std::string& genre, int limit, int offset, const CancellationToken& ct = {});
    // A book: the disk copy while it is younger than kBookTtl (unless `refresh`), else LibriVox's answer plus the RSS
    // feed's cover (kept). An offline failure falls back to the disk copy of any age.
    Book book(const std::string& id, bool refresh, const CancellationToken& ct = {});
    std::optional<Book> cachedBook(const std::string& id) const;   // any age; no network
    // archive.org's view of books the lists showed (its full title, popularity, item): a book opened from them keeps it.
    void rememberHits(const std::vector<Summary>& hits);
    std::optional<Summary> hit(const std::string& id) const;

    void clearCache();   // the in-memory lists
    size_t requestCount() const;   // tests: requests sent so far

private:
    std::string get(const std::string& url, const CancellationToken& ct, bool useCache, bool missingIsEmpty);
    std::filesystem::path cacheFile(const std::string& id) const;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- Store (audiobooks.json) ------------------------------------------------------------------------------------------

// A book being listened to: where, and how much is left (for the cards; the positions themselves are the podcast
// store's).
struct Listening {
    Summary book;
    size_t index = 0, count = 0;    // the section heard last, of how many
    int64_t leftMs = 0;
    int64_t updatedAt = 0;          // unix seconds
    bool finished = false;
};

// UI thread only. Saved with write (flushed) then rename (core/SafeFile); a damaged file never stops the app.
class Store {
public:
    static constexpr size_t kMaxListening = 200, kMaxLibrary = 2000;

    void load(const std::filesystem::path& file);   // replaces the state (missing file = empty)
    bool save();
    void saveIfDirty();
    bool dirty() const { return dirty_; }

    // The library ("Kitaplığa ekle"), newest first.
    const std::vector<std::pair<Summary, int64_t>>& library() const { return library_; }
    bool inLibrary(const std::string& id) const;
    void add(const Summary& book, int64_t now);
    void remove(const std::string& id);

    // Books listened to, most recent first (finished ones too).
    const std::vector<Listening>& listening() const { return listening_; }
    const Listening* listeningTo(const std::string& id) const;
    // A section of the book plays: where, how much is left. Calls the listeners when a book starts or a card's line
    // would change (the section, finished), not for the time left alone.
    void setListening(Summary book, size_t index, size_t count, int64_t leftMs, bool finished, int64_t now);
    void forget(const std::string& id);   // "Listeden kaldır"

    // The browse language (LibriVox's name; kAnyLanguage = every language), "" = the UI language's (English when
    // LibriVox has too few books in it).
    const std::string& language() const { return language_; }
    void setLanguage(std::string language);

    uint64_t revision() const { return revision_; }
    void subscribe(std::weak_ptr<const void> owner, std::function<void()> fn);

private:
    void changed();
    std::filesystem::path file_;
    std::vector<std::pair<Summary, int64_t>> library_;
    std::vector<Listening> listening_;
    std::string language_;
    uint64_t revision_ = 0;
    bool dirty_ = false;
    std::vector<std::pair<std::weak_ptr<const void>, std::function<void()>>> listeners_;
};

Store& store();   // the app's (initAudiobooks loads paths::appData()/audiobooks.json)

} // namespace st::app::audiobook
