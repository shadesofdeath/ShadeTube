// audiobooks_test: checks for app/Audiobooks (Sesli kitaplar: LibriVox through archive.org's search and LibriVox's API).
//
//   parse    : archive.org search answers saved from the real service (a search, the most downloaded with the
//              collection's cover-art / M4B items mixed in, the newest without lengths, German books), LibriVox's book
//              answers (sections, lengths, readers, authors, "Various", the year), its genre list and its
//              "nothing found", a book's RSS cover and a feed that sends a login page, archive.org's fuller titles
//   language : codes and UI languages -> LibriVox's names, the UI language's books first, the filter, the counts, the
//              language in archive.org's query, a query that can't change the search
//   sections : a book's sections as podcast episodes (order, lengths, ids the RSS feed gives too), the download path,
//              the book of an episode id
//   resume   : where a book continues (the section heard last, the next one after a finished section, the end), across
//              a restart of both stores (podcasts.json positions + audiobooks.json), the progress of a book
//   offline  : a downloaded section plays from its file while the file is there
//   music    : a section is never a song: the id rule the play history, scrobbles (and the YouTube Music history fed by
//              them) and the listening statistics go by, and the book lookup that keeps it off Discord
//   client   : against a local fake librivox.org + archive.org: the app's User-Agent, the queries, the 10-minute list
//              cache, a book with its feed cover kept on disk (and used offline), a book that doesn't exist, the
//              LibriVox fallback search when archive.org fails, a feed that answers with a login page
//
// Temporary files go to a folder of this process in the temp directory (removed at the end).
#include "app/Audiobooks.h"
#include "app/Podcasts.h"
#include "catalog/TrackKind.h"
#include "core/Utf.h"

#include "../TestEnv.h"
#include "../TestSocket.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace st;
using namespace st::app;
namespace fs = std::filesystem;
namespace ab = st::app::audiobook;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

static std::string fixture(const char* name) {
    std::ifstream f(fs::path(ST_AUDIOBOOK_FIXTURES) / name, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    if (ss.str().empty()) std::printf("  missing fixture %s\n", name);
    return ss.str();
}

template <class F>
static bool throwsAudiobookError(F&& f) {
    try {
        f();
    } catch (const ab::AudiobookError&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

static std::vector<std::string> ids(const std::vector<ab::Summary>& list) {
    std::vector<std::string> out;
    for (const auto& s : list) out.push_back(s.id);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------

static void testParse() {
    std::printf("parse\n");
    {
        int64_t found = 0;
        const auto hits = ab::parseSearch(fixture("search_pride.json"), &found);
        CHECK(found == 7);
        CHECK(hits.size() == 7);
        if (!hits.empty()) {
            const auto& h = hits[0];
            CHECK(h.id == "253");
            CHECK(h.title == "Pride and Prejudice");
            CHECK(h.author == "Jane Austen");
            CHECK(h.language == "English");
            CHECK(h.identifier == "pride_and_prejudice_librivox");
            CHECK(h.totalMs == ((13 * 60 + 6) * 60 + 44) * 1000LL);
            CHECK(h.thumb() == "https://archive.org/services/img/pride_and_prejudice_librivox");
            CHECK(h.image() == h.thumb());   // no cover known yet: the tile
        }
        CHECK(hits.size() == 7 && hits[6].id == "6415" && hits[6].totalMs == ((2 * 60 + 42) * 60 + 55) * 1000LL);
    }
    {
        // The most downloaded: the collection's cover-art and M4B items (no LibriVox id) are no books.
        const auto hits = ab::parseSearch(fixture("popular.json"));
        CHECK((ids(hits) == std::vector<std::string>{"119", "200", "448", "314", "753", "59", "253", "271"}));
        CHECK(!hits.empty() && hits[0].downloads == 24495013 && hits[0].title == "The Art of War");
        for (const auto& h : hits) CHECK(!h.identifier.empty() && h.language == "English");
    }
    {
        // The newest: no length yet for some.
        const auto hits = ab::parseSearch(fixture("recent.json"));
        CHECK(hits.size() == 12);
        CHECK(!hits.empty() && hits[0].id == "23038" && hits[0].title == "The Furthest Fury" && hits[0].totalMs == 0);
        CHECK(hits.size() > 1 && hits[1].totalMs == ((1 * 60 + 52) * 60 + 6) * 1000LL);
    }
    {
        const auto hits = ab::parseSearch(fixture("popular_deu.json"));
        CHECK(hits.size() == 8);
        for (const auto& h : hits) CHECK(h.language == "German");
        CHECK(!hits.empty() && hits[0].title == "M\xC3\xA4rchen" && hits[0].author == "Gebrueder Grimm");
    }
    CHECK(throwsAudiobookError([] { ab::parseSearch("<html>busy</html>"); }));
    CHECK(throwsAudiobookError([] { ab::parseSearch(R"({"error":"x"})"); }));
    CHECK(ab::parseSearch(R"({"response":{"numFound":0,"docs":[]}})").empty());

    // LibriVox's genre list (no sections): the archive.org item from url_iarchive.
    {
        const auto books = ab::parseBooks(fixture("genre_detective.json"));
        CHECK(books.size() >= 5);
        if (books.size() >= 3) {
            CHECK(books[0].id == "281" && books[0].title == "Gerrard Street Mystery and Other Weird Tales");
            CHECK(books[0].author == "John Charles Dent");   // the API's " John Charles" trimmed
            CHECK(books[0].identifier == "gerrard_street_0810_librivox");
            CHECK(books[0].totalMs == 19651000);
            CHECK(books[2].id == "314" && books[2].identifier == "adventures_holmes");
        }
    }
    CHECK(ab::parseBooks(fixture("notfound.json")).empty());   // LibriVox's "nothing found" (HTTP 404 body)
    CHECK(ab::parseBooks("").empty());
    CHECK(throwsAudiobookError([] { ab::parseBooks("not json"); }));
    CHECK(throwsAudiobookError([] { ab::parseBooks(R"({"something":"else"})"); }));

    // One book, extended.
    {
        const ab::Book b = ab::parseBook(fixture("book_253.json"));
        CHECK(b.id == "253" && b.title == "Pride and Prejudice");
        CHECK(b.author == "Jane Austen" && (b.authors == std::vector<std::string>{"Jane Austen"}));
        CHECK(b.language == "English");
        CHECK(b.identifier == "pride_and_prejudice_librivox");
        CHECK(b.year == "1813");
        CHECK((b.genres == std::vector<std::string>{"Romance"}));
        CHECK(b.textUrl == "https://www.gutenberg.org/etext/1342");
        CHECK(b.librivoxUrl == "https://librivox.org/pride-and-prejudice-by-jane-austen/");
        CHECK(b.description.find("<em>") == std::string::npos && b.description.find("Pride and Prejudice is the most famous") == 0);
        CHECK(b.totalMs == 47204000);   // the API's total
        CHECK(b.sections.size() == 37);
        int64_t sum = 0;
        for (size_t i = 0; i < b.sections.size(); ++i) {
            CHECK(b.sections[i].number == static_cast<int>(i) + 1);
            CHECK(b.sections[i].url.rfind("https://www.archive.org/download/pride_and_prejudice_librivox/", 0) == 0);
            CHECK(b.sections[i].durationMs > 0);
            sum += b.sections[i].durationMs;
        }
        CHECK(sum == 47203000);   // the sections' own lengths
        if (!b.sections.empty()) {
            CHECK(b.sections[0].title == "Chapters 1-3");
            CHECK(b.sections[0].durationMs == 1132000);
            CHECK((b.sections[0].readers == std::vector<std::string>{"Reader 1"}));
        }
        CHECK(!b.readers().empty() && b.readers()[0] == "Reader 1");
        CHECK(b.feedUrl() == "https://librivox.org/rss/253");
        // The JSON the cache keeps reads back the same.
        const ab::Book again = ab::bookFromJson(ab::toJson(b));
        CHECK(again.sections == b.sections && again.title == b.title && again.description == b.description && again.genres == b.genres &&
              again.year == b.year && again.textUrl == b.textUrl && again.totalMs == b.totalMs);
    }
    {
        // A collection: "Various" (no first name), German, no year, many readers.
        const ab::Book b = ab::parseBook(fixture("book_9373.json"));
        CHECK(b.id == "9373" && b.title == "Sammlung deutscher Gedichte 018");
        CHECK(b.author == "Various" && b.language == "German" && b.year.empty());
        CHECK(b.sections.size() == 18 && b.totalMs == 3937000);
        CHECK(b.readers().size() > 1);
        CHECK(b.identifier == "sammlung_deutscher_gedichte_018_1506_librivox");
        CHECK(b.textUrl.empty());
    }
    CHECK(throwsAudiobookError([] { ab::parseBook(fixture("notfound.json")); }));
    CHECK(throwsAudiobookError([] { ab::parseBook("{\"books\":[]}"); }));

    // The cover in a book's feed; a feed not published yet answers with the forum's login page.
    CHECK(ab::parseCover(fixture("rss_253.xml")) == "https://archive.org/download/pride_and_prejudice_librivox/Pride_Prejudice_1104.jpg");
    CHECK(ab::parseCover("<!DOCTYPE html><html><body><form>Login</form></body></html>").empty());
    CHECK(ab::parseCover("").empty());

    // archive.org keeps the article LibriVox's titles leave out.
    CHECK(ab::fullTitle("Furthest Fury", "The Furthest Fury") == "The Furthest Fury");
    CHECK(ab::fullTitle("Art of War", "The Art of War") == "The Art of War");
    CHECK(ab::fullTitle("Pride and Prejudice", "Pride and Prejudice (version 3)") == "Pride and Prejudice");
    CHECK(ab::fullTitle("Moby Dick", "") == "Moby Dick");
    CHECK(ab::fullTitle("", "Thumbs 12") == "Thumbs 12");
}

static void testLanguage() {
    std::printf("language\n");
    CHECK(ab::languageOfCode("eng") == "English");
    CHECK(ab::languageOfCode("deu") == "German" && ab::languageOfCode("ger") == "German" && ab::languageOfCode("GER") == "German");
    CHECK(ab::languageOfCode("fre") == "French" && ab::languageOfCode("fra") == "French");
    CHECK(ab::languageOfCode("xyz").empty() && ab::languageOfCode("").empty());
    CHECK(ab::languageOfUi("de") == "German" && ab::languageOfUi("pt-BR") == "Portuguese" && ab::languageOfUi("tr") == "Turkish");
    CHECK(ab::languageOfUi("zh") == "Chinese");
    CHECK(ab::languageOfUi("zz").empty());
    CHECK(ab::nativeLanguageName("German") == L"Deutsch" && ab::nativeLanguageName("Klingon") == L"Klingon");
    CHECK(ab::languageNamed("german") && ab::languageNamed("Esperanto") && !ab::languageNamed("Klingon"));

    // A mixed list: the UI language's books first, each part in its order; the filter; the counts.
    auto english = ab::parseSearch(fixture("popular.json"));
    auto german = ab::parseSearch(fixture("popular_deu.json"));
    std::vector<ab::Summary> mixed;
    for (size_t i = 0; i < std::max(english.size(), german.size()); ++i) {
        if (i < english.size()) mixed.push_back(english[i]);
        if (i < german.size()) mixed.push_back(german[i]);
    }
    const auto ordered = ab::preferLanguage(mixed, "German");
    CHECK(ordered.size() == mixed.size());
    for (size_t i = 0; i < ordered.size(); ++i) CHECK(ordered[i].language == (i < german.size() ? "German" : "English"));
    CHECK(ordered.size() == 16 && ordered[0].id == german[0].id && ordered[8].id == english[0].id && ordered[15].id == english[7].id);
    CHECK(ab::preferLanguage(mixed, "") == mixed);   // no preference: as it came
    CHECK(ids(ab::onlyLanguage(mixed, "german")) == ids(german));
    CHECK(ab::onlyLanguage(mixed, "Japanese").empty());
    CHECK(ab::onlyLanguage(mixed, "").size() == mixed.size());
    const auto counts = ab::languageCounts(mixed, "German");
    CHECK(counts.size() == 2 && counts[0].first == "German" && counts[0].second == 8 && counts[1].first == "English");
    CHECK(ab::languageCounts(mixed, "").size() == 2);

    // archive.org's query: the language's codes, the words in the title or the author, the order, the page.
    const std::string url = ab::searchUrl("https://archive.org", "grimm", "German", ab::Order::Popular, 50, 2);
    CHECK(url.rfind("https://archive.org/advancedsearch.php?q=", 0) == 0);
    CHECK(url.find("language%3A%28deu%20OR%20ger%29") != std::string::npos);
    CHECK(url.find("title%3A%28grimm%29%20OR%20creator%3A%28grimm%29") != std::string::npos);
    CHECK(url.find("sort%5B%5D=downloads%20desc") != std::string::npos && url.find("&rows=50&page=2&output=json") != std::string::npos);
    CHECK(url.find("fl%5B%5D=call_number") != std::string::npos);
    const std::string recent = ab::searchUrl("https://archive.org", "", "", ab::Order::Recent, 30, 1);
    CHECK(recent.find("publicdate%20desc") != std::string::npos && recent.find("language%3A") == std::string::npos &&
          recent.find("title%3A") == std::string::npos);
    // The newest: only books whose cover is up (archive.org's tile is a placeholder until then); the popular: all.
    CHECK(recent.find("format%3AJPEG") != std::string::npos && url.find("format%3A") == std::string::npos);
    // Words can't change the query: Lucene's characters become spaces, its operators plain words.
    const std::string odd = ab::searchUrl("https://archive.org", "war\" OR collection:(x) AND -peace*", "", ab::Order::Popular, 10, 1);
    CHECK(odd.find("title%3A%28war%20or%20collection%20x%20and%20peace%29") != std::string::npos);
    CHECK(odd.find("%22") == std::string::npos && odd.find("%2A") == std::string::npos);
    // LibriVox's own: a title from its start without the article, the author's last name.
    CHECK(ab::titleUrl("https://librivox.org", "The Furthest", 5).find("title=%5EFurthest&") != std::string::npos);
    CHECK(ab::authorUrl("https://librivox.org", "Austen", 5).find("author=Austen&") != std::string::npos);
    CHECK(ab::genreUrl("https://librivox.org", "Science Fiction", 30, 60).find("genre=Science%20Fiction&limit=30&offset=60") != std::string::npos);
    CHECK(ab::bookUrl("https://librivox.org", "253") == "https://librivox.org/api/feed/audiobooks/?id=253&extended=1&format=json");

    // The genres the page lists are LibriVox's names, each with a label.
    CHECK(ab::genres().size() >= 12);
    for (auto g : ab::genres()) CHECK(ab::isGenre(g) && !ab::genreLabel(g).empty());
    CHECK(!ab::isGenre("Cooking") && ab::genreLabel("Cooking") == L"Cooking");
}

static void testSections() {
    std::printf("sections\n");
    const ab::Book b = ab::parseBook(fixture("book_253.json"));
    const auto eps = ab::episodes(b);
    CHECK(eps.size() == 37);
    for (size_t i = 0; i < eps.size(); ++i) {
        const auto& e = eps[i];
        CHECK(e.feedUrl == "https://librivox.org/rss/253" && podcast::isAudiobookFeed(e.feedUrl));
        CHECK(e.show == "Pride and Prejudice" && e.author == "Jane Austen");
        CHECK(e.title == b.sections[i].title && e.url == b.sections[i].url && e.durationMs == b.sections[i].durationMs);
        CHECK(e.number == static_cast<int>(i) + 1 && e.mimeType == "audio/mpeg");
        CHECK(catalog::isPodcastId(e.id()));
        const auto t = podcast::toTrack(e);
        CHECK(t.id == e.id() && t.durationMs == e.durationMs);
    }
    // The same ids as the book's RSS feed (the podcast pipeline and a feed opened as a podcast agree).
    const podcast::Show feed = podcast::parseFeed(fixture("rss_253.xml"), b.feedUrl());
    CHECK(feed.episodes.size() == 2);
    for (const auto& fe : feed.episodes) {
        bool same = false;
        for (const auto& e : eps) same = same || (e.id() == fe.id() && e.url == fe.url && e.number == fe.number && e.durationMs == fe.durationMs);
        CHECK(same);
    }
    CHECK(ab::bookIdOfFeed(b.feedUrl()) == "253");
    CHECK(ab::bookIdOfFeed("https://librivox.org/rss/abc").empty() && ab::bookIdOfFeed("https://example.com/rss/253").empty());
    CHECK(!podcast::isAudiobookFeed("https://feeds.example.com/show.xml"));

    // Downloads: <root>/Audiobooks/<book>/<NN> <section>.mp3 (podcast episodes keep their own place).
    const fs::path root = g_dir / "dl";
    CHECK(podcast::downloadPath(root, eps[0]) == root / L"Audiobooks" / L"Pride and Prejudice" / L"01 Chapters 1-3.mp3");
    CHECK(podcast::downloadPath(root, eps[36]).filename().wstring().rfind(L"37 ", 0) == 0);
    podcast::Episode plain = eps[0];
    plain.feedUrl = "https://feeds.example.com/show.xml";
    CHECK(podcast::downloadPath(root, plain).parent_path().parent_path() == root / L"Podcasts");
}

static void testResume() {
    std::printf("resume\n");
    const ab::Book b = ab::parseBook(fixture("book_253.json"));
    const auto eps = ab::episodes(b);
    const fs::path pfile = g_dir / "podcasts.json", afile = g_dir / "audiobooks.json";
    constexpr int64_t kNow = 1'800'000'000;
    {
        podcast::Store ps;
        ps.load(pfile);
        ps.remember(eps);
        auto r = ab::resumePoint(eps, ps);
        CHECK(!r.started && r.index == 0 && r.positionMs == 0 && !r.finished);
        CHECK(ab::bookOfEpisode(ps, eps[5].id()) == "253");   // known from the registry
        CHECK(ab::bookOfEpisode(ps, "podcast:0123456789abcdef").empty() && ab::bookOfEpisode(ps, "spotify:track:x").empty());

        // Section 1 heard to the end, section 2 two minutes in.
        ps.setPosition(eps[0], eps[0].durationMs, eps[0].durationMs, kNow);
        ps.setPosition(eps[1], 125'000, eps[1].durationMs, kNow + 60);
        r = ab::resumePoint(eps, ps);
        CHECK(r.started && r.index == 1 && r.positionMs == 122'000 && !r.finished);   // a few seconds back
        const auto p = ab::progressOf(eps, ps);
        CHECK(p.done == 1 && p.heardMs == eps[0].durationMs + 125'000 && p.totalMs == 47'203'000);
        CHECK(p.leftMs() == p.totalMs - p.heardMs);
        // While section 2 plays at 3:00.
        CHECK(ab::progressOf(eps, ps, eps[1].id(), 180'000).heardMs == eps[0].durationMs + 180'000);
        CHECK(ps.save());

        ab::Store as;
        as.load(afile);
        ab::Summary s = b;
        as.setListening(s, r.index, eps.size(), p.leftMs(), false, kNow + 60);
        as.add(s, kNow);
        as.setLanguage("German");
        CHECK(as.save());
    }
    {
        // The next start of the app.
        podcast::Store ps;
        ps.load(pfile);
        auto r = ab::resumePoint(eps, ps);
        CHECK(r.started && r.index == 1 && r.positionMs == 122'000);
        CHECK(ab::bookOfEpisode(ps, eps[1].id()) == "253");
        ab::Store as;
        as.load(afile);
        const auto* l = as.listeningTo("253");
        CHECK(l && l->index == 1 && l->count == 37 && l->book.title == "Pride and Prejudice" && l->book.identifier == "pride_and_prejudice_librivox" &&
              !l->finished && l->updatedAt == kNow + 60);
        CHECK(as.inLibrary("253") && as.library().size() == 1 && as.language() == "German");

        // Section 2 finished as well: the book goes on with section 3, from its start.
        ps.setPosition(eps[1], eps[1].durationMs, eps[1].durationMs, kNow + 2000);
        r = ab::resumePoint(eps, ps);
        CHECK(r.index == 2 && r.positionMs == 0 && !r.finished);
        // Gone back to section 1 later (a re-listen in progress): that one is where the book continues.
        ps.setPosition(eps[0], 300'000, eps[0].durationMs, kNow + 3000);
        r = ab::resumePoint(eps, ps);
        CHECK(r.index == 0 && r.positionMs == 297'000);
        // The last section heard to the end: finished (it starts over).
        ps.setPosition(eps[36], eps[36].durationMs, eps[36].durationMs, kNow + 4000);
        r = ab::resumePoint(eps, ps);
        CHECK(r.started && r.finished);

        // Listening entries: the same book moves to the front without a rebuild for "less left" alone.
        int changes = 0;
        auto owner = std::make_shared<char>();
        as.subscribe(owner, [&] { ++changes; });
        const ab::Summary book = l->book;   // (l points into the list the calls below reorder)
        as.setListening(book, 1, 37, 1000, false, kNow + 70);
        CHECK(changes == 0 && as.dirty());
        as.setListening(book, 2, 37, 900, false, kNow + 80);
        CHECK(changes == 1);
        as.forget("253");
        CHECK(!as.listeningTo("253") && changes == 2);
        as.remove("253");
        CHECK(!as.inLibrary("253"));
        as.setLanguage("Klingon");   // not a language of the table: ignored
        CHECK(as.language() == "German");
    }
    {
        // A damaged audiobooks.json never stops the app.
        { std::ofstream(afile, std::ios::binary | std::ios::trunc) << "{not json"; }
        ab::Store as;
        as.load(afile);
        CHECK(as.listening().size() <= 1);
    }
}

static void testOffline() {
    std::printf("offline\n");
    const ab::Book b = ab::parseBook(fixture("book_9373.json"));
    const auto eps = ab::episodes(b);
    podcast::Store ps;
    ps.load(g_dir / "podcasts-offline.json");
    const fs::path file = podcast::downloadPath(g_dir / "dl", eps[2]);
    fs::create_directories(file.parent_path());
    { std::ofstream(file, std::ios::binary) << "ID3 fake mp3"; }
    CHECK(file.parent_path().filename() == L"Sammlung deutscher Gedichte 018");
    ps.setDownloaded(eps[2], toUtf8(file.wstring()), 12, 1'800'000'000);
    CHECK(ps.playableFile(eps[2].id()) == file.wstring());   // what the player opens instead of the stream
    CHECK(ps.playableFile(eps[3].id()).empty());               // not downloaded: streamed
    CHECK(ps.downloaded().size() == 1 && ps.downloaded()[0].id() == eps[2].id());
    fs::remove(file);
    CHECK(ps.playableFile(eps[2].id()).empty());               // the file is gone: streamed again
    CHECK(ps.playableFile("spotify:track:abc").empty());
}

static void testMusic() {
    std::printf("music\n");
    // App::onTrackChanged keeps podcast ids out of the play history and the scrobbles (the YouTube Music history is
    // fed by the scrobbler's "listened"), StatsPage out of the listening statistics: every section is one.
    const ab::Book b = ab::parseBook(fixture("book_253.json"));
    for (const auto& t : podcast::toTracks(ab::episodes(b))) CHECK(catalog::isPodcastId(t.id) && t.id.rfind("podcast:", 0) == 0);
    // Discord: App::syncDiscord clears the card for an episode of a book (and only for those).
    podcast::Store ps;
    ps.load(g_dir / "podcasts-music.json");
    const auto eps = ab::episodes(b);
    ps.remember(eps);
    podcast::Episode show;
    show.feedUrl = "https://feeds.example.com/show.xml";
    show.guid = "ep-1";
    show.url = "https://cdn.example.com/ep1.mp3";
    show.title = "An episode";
    ps.remember(std::vector<podcast::Episode>{show});
    CHECK(ab::bookOfEpisode(ps, eps[0].id()) == "253");
    CHECK(ab::bookOfEpisode(ps, show.id()).empty());
}

// ---- a fake librivox.org + archive.org -------------------------------------------------------------------------------

struct Seen {
    std::string path, userAgent;
};

class FakeServer {
public:
    ~FakeServer() { stop(); }
    bool start() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (listen_ == INVALID_SOCKET || bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 16) != 0)
            return false;
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
    }
    std::string base() const { return std::format("http://127.0.0.1:{}", port_); }
    std::vector<Seen> seen() {
        std::lock_guard lock(mu_);
        return seen_;
    }
    size_t count(const std::string& prefix) {
        size_t n = 0;
        for (const auto& s : seen())
            if (s.path.rfind(prefix, 0) == 0) ++n;
        return n;
    }
    std::atomic<bool> failArchive{false};

private:
    void loop() {
        for (;;) {
            const SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            setRecvTimeout(c, 5000);
            serve(c);
            closesocket(c);
        }
    }
    static void reply(SOCKET c, int status, const std::string& body, const char* type = "application/json") {
        const char* reason = status == 200 ? "OK" : status == 401 ? "Unauthorized" : status == 503 ? "Service Unavailable" : "Not Found";
        const std::string all = std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", status,
                                            reason, type, body.size()) +
                                body;
        send(c, all.data(), static_cast<int>(all.size()), 0);
    }
    void serve(SOCKET c) {
        std::string req;
        char buf[4096];
        size_t headEnd;
        while ((headEnd = req.find("\r\n\r\n")) == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || req.size() > 65536) return;
            req.append(buf, static_cast<size_t>(n));
        }
        Seen s;
        const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        s.path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        for (size_t at = req.find("\r\n") + 2; at < headEnd;) {
            const size_t eol = req.find("\r\n", at);
            const std::string line = req.substr(at, eol - at);
            at = eol + 2;
            if (line.size() > 11 && _stricmp(line.substr(0, 11).c_str(), "user-agent:") == 0) s.userAgent = line.substr(line.find_first_not_of(' ', 11));
        }
        {
            std::lock_guard lock(mu_);
            seen_.push_back(s);
        }
        const std::string& p = s.path;
        if (p.rfind("/advancedsearch.php", 0) == 0) {
            if (failArchive) return reply(c, 503, "busy", "text/plain");
            if (p.find("pride") != std::string::npos) return reply(c, 200, fixture("search_pride.json"));
            if (p.find("language%3A") != std::string::npos) return reply(c, 200, fixture("popular_deu.json"));
            if (p.find("publicdate") != std::string::npos) return reply(c, 200, fixture("recent.json"));
            return reply(c, 200, fixture("popular.json"));
        }
        if (p.rfind("/api/feed/audiobooks/", 0) == 0) {
            if (p.find("id=253&") != std::string::npos) return reply(c, 200, fixture("book_253.json"));
            if (p.find("id=9373&") != std::string::npos) return reply(c, 200, fixture("book_9373.json"));
            if (p.find("genre=") != std::string::npos) return reply(c, 200, fixture("genre_detective.json"));
            if (p.find("author=austen&") != std::string::npos) return reply(c, 200, fixture("book_253.json"));
            return reply(c, 404, fixture("notfound.json"));
        }
        if (p == "/rss/253") return reply(c, 200, fixture("rss_253.xml"), "application/rss+xml");
        if (p.rfind("/rss/", 0) == 0) return reply(c, 401, "<!DOCTYPE html><html><body><form>Login</form></body></html>", "text/html");
        reply(c, 404, "{}");
    }
    SOCKET listen_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread thread_;
    std::mutex mu_;
    std::vector<Seen> seen_;
};

static void testClient() {
    std::printf("client\n");
    FakeServer server;
    CHECK(server.start());
    const std::string ua = "ShadeTube/9.9.9 (+https://example.invalid/shadetube)";
    ab::Client client;
    client.setBaseUrls(server.base(), server.base());
    client.setUserAgent(ua);
    client.setCacheDir(g_dir / "cache" / "audiobooks");

    // Search: archive.org, the words in the title or the author; the same search again comes from memory.
    auto hits = client.search("pride prejudice", 20);
    CHECK(hits.size() == 7 && !hits.empty() && hits[0].id == "253");
    CHECK(server.count("/advancedsearch.php") == 1);
    {
        const auto all = server.seen();
        CHECK(!all.empty() && all.back().userAgent == ua);
        CHECK(!all.empty() && all.back().path.find("title%3A%28pride%20prejudice%29") != std::string::npos);
        CHECK(!all.empty() && all.back().path.find("sort%5B%5D=downloads%20desc") != std::string::npos);
    }
    hits = client.search("pride prejudice", 20);
    CHECK(hits.size() == 7 && server.count("/advancedsearch.php") == 1);
    CHECK(client.search("   ", 20).empty() && server.count("/advancedsearch.php") == 1);   // nothing asked
    CHECK(client.hit("253") && client.hit("253")->identifier == "pride_and_prejudice_librivox");

    // Browse: a language's most downloaded, the newest; a genre (LibriVox).
    const auto de = client.browse(ab::Order::Popular, "German", 8, 1);
    CHECK(de.size() == 8 && !de.empty() && de[0].language == "German");
    CHECK(server.seen().back().path.find("language%3A%28deu%20OR%20ger%29") != std::string::npos);
    const auto recent = client.browse(ab::Order::Recent, "", 12, 1);
    CHECK(recent.size() == 12 && server.seen().back().path.find("publicdate%20desc") != std::string::npos);
    const auto detective = client.genre("Detective Fiction", 10, 0);
    CHECK(!detective.empty() && detective[0].id == "281");
    CHECK(server.seen().back().path.find("/api/feed/audiobooks/?genre=Detective%20Fiction&limit=10&offset=0") == 0);
    CHECK(server.seen().back().userAgent == ua);

    // A book: LibriVox's answer + the feed's cover, kept on disk; opened again: no request.
    const size_t before = server.seen().size();
    ab::Book b = client.book("253", false);
    CHECK(b.sections.size() == 37 && b.cover == "https://archive.org/download/pride_and_prejudice_librivox/Pride_Prejudice_1104.jpg");
    CHECK(b.image() == b.cover && b.downloads == 0);   // the search that found it had no download counts
    CHECK(server.seen().size() == before + 2 && server.count("/rss/253") == 1);
    for (size_t i = before; i < server.seen().size(); ++i) CHECK(server.seen()[i].userAgent == ua);
    CHECK(fs::exists(g_dir / "cache" / "audiobooks" / "253.json"));
    b = client.book("253", false);
    CHECK(b.sections.size() == 37 && server.seen().size() == before + 2);
    CHECK(client.cachedBook("253") && client.cachedBook("253")->cover == b.cover);
    CHECK(!client.cachedBook("9373"));

    // A feed that answers with a login page (not published yet): the book without a feed cover, archive.org's tile.
    const ab::Book g = client.book("9373", false);
    CHECK(g.sections.size() == 18 && g.cover.empty());
    CHECK(g.image() == "https://archive.org/services/img/sammlung_deutscher_gedichte_018_1506_librivox");
    // A book LibriVox doesn't have.
    CHECK(throwsAudiobookError([&] { client.book("424242", false); }));
    CHECK(throwsAudiobookError([&] { client.book("../253", false); }));   // never a path or a query

    // archive.org down: LibriVox's title / author search (the title from its start, the author by the last word).
    server.failArchive = true;
    hits = client.search("jane austen", 10);
    CHECK(hits.size() == 1 && !hits.empty() && hits[0].id == "253");
    CHECK(server.count("/api/feed/audiobooks/?title=%5Ejane%20austen&") == 1);
    CHECK(server.count("/api/feed/audiobooks/?author=austen&") == 1);
    CHECK(throwsAudiobookError([&] { client.browse(ab::Order::Popular, "", 10, 2); }));
    server.failArchive = false;

    // Offline: a book opened before comes from the disk, whatever its age.
    server.stop();
    b = client.book("253", true);
    CHECK(b.sections.size() == 37 && b.title == "Pride and Prejudice");
    CHECK(throwsAudiobookError([&] { client.book("9999", true); }));
    client.clearCache();
    CHECK(throwsAudiobookError([&] { client.search("moby dick", 10); }));
}

int main() {
    testenv::utf8Console();
#ifndef _WIN32
    setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    g_dir = testenv::tempDir() / std::format("shadetube_audiobooks_test_{}", testenv::pid());
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    testenv::setEnv("SHADETUBE_DATA_DIR", g_dir / "data");

    testParse();
    testLanguage();
    testSections();
    testResume();
    testOffline();
    testMusic();
    testClient();

    fs::remove_all(g_dir, ec);
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
