// podcasts_test: checks for app/Podcasts (Podcastler: Apple directory client, RSS parsing, episode model, podcasts.json).
//
//   xml      : the XML reader (nesting, attributes, entities, CDATA, comments, PIs, DOCTYPE, BOMs, UTF-16 and Latin-1
//              documents, namespace prefixes renamed to the usual ones, sloppy markup, what must fail)
//   text     : show notes as text (paragraphs, breaks, list items, scripts, entities, plain text line breaks)
//   dates    : RFC 822 in its many feed spellings, ISO 8601, junk; itunes:duration forms
//   feed     : a synthetic feed (channel data, enclosure / media:content, duplicate guids, items without audio, HTML
//              notes, per-episode art, seasons, explicit, newest-first order), an Atom feed, non-XML
//   directory: iTunes search / lookup JSON, both chart formats, artwork sizes
//   model    : episode ids, episode -> catalog::Track, the played rule, media types, download file names
//   spotify  : Spotify shows -> directory entries (matchScore, bestMatch) and the links kept in podcasts.json
//   store    : subscriptions, positions / played / resume, "continue listening", downloads, new-episode counts, the
//              queue window, persistence, the state bound, a damaged file kept as podcasts.json.bad
//   chapters : Podcasting 2.0 JSON chapters, ID3v2.3 CHAP / CTOC (a real episode's tag, pictures left out) and v2.4
//              (syncsafe sizes, encodings, WXXX links, the top-level table of contents, unsynchronisation), MP4 Nero
//              chapters, ordering / ends, the chapter at a position, truncated input
//   transcripts: SRT (speaker prefixes), WebVTT (voices, word times, NOTE / STYLE), Podcasting 2.0 JSON (word segments
//              grouped into sentences), HTML (cite / time / p), plain text; the format from type / extension
//   extras   : <podcast:chapters> / <podcast:transcript> in a feed and through the store's JSON; per-show speech
//              settings and the time silence trimming saved (podcasts.json)
//   live     : (`podcasts_test live`) search, charts, lookup, a real feed, its newest episode's audio (redirects, length),
//              a resumed partial download, findFeed (a known show, one that doesn't exist, the spacing of its requests) and
//              Buzzcast's Podcasting 2.0 extras (JSON chapters = the ID3 CHAP frames of the audio's head, a transcript)
//
// Temporary files go to a folder next to the exe (removed at the end).
#include "app/PodcastChapters.h"
#include "app/Podcasts.h"
#include "id3_chapters_fixture.h"
#include "core/Utf.h"

#include "../TestEnv.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

template <class F>
static bool throwsPodcastError(F&& f) {
    try {
        f();
    } catch (const podcast::PodcastError&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------------

static void testXml() {
    std::printf("xml\n");
    using podcast::parseXml;
    {
        const auto doc = parseXml(R"(<?xml version="1.0" encoding="UTF-8"?>
<!-- a comment -->
<!DOCTYPE rss [ <!ENTITY x "y"> ]>
<root a="1" b='two' c=bare>
  <child>Hello &amp; welcome &#233;&#x1F600; &nbsp;&rsquo;</child>
  <empty/>
  <data><![CDATA[<p>raw & <b>html</b></p>]]></data>
  <?pi ignored?>
  <mixed>a<b/>c</mixed>
</root>)");
        CHECK(doc.children.size() == 1);
        const auto& root = doc.children.front();
        CHECK(root.name == "root");
        CHECK(root.attr("a") == "1");
        CHECK(root.attr("b") == "two");
        CHECK(root.attr("c") == "bare");
        CHECK(root.attr("missing").empty());
        CHECK(root.childText("child") == "Hello & welcome \xC3\xA9\xF0\x9F\x98\x80 \xC2\xA0\xE2\x80\x99");
        CHECK(root.child("empty") != nullptr && root.child("empty")->children.empty());
        CHECK(root.childText("data") == "<p>raw & <b>html</b></p>");
        CHECK(root.child("mixed") && root.child("mixed")->text == "ac");
        CHECK(root.child("nope") == nullptr);
    }
    {   // namespaces: whatever the prefix, the usual one; undeclared prefixes stay
        const auto doc = parseXml(R"(<rss xmlns:it="http://www.itunes.com/DTDs/Podcast-1.0.dtd" xmlns:c="http://purl.org/rss/1.0/modules/content/">
<channel><it:author>A</it:author><c:encoded>E</c:encoded><itunes:x>U</itunes:x><foo:bar>F</foo:bar></channel></rss>)");
        const auto* ch = doc.children.front().child("channel");
        CHECK(ch && ch->childText("itunes:author") == "A");
        CHECK(ch && ch->childText("content:encoded") == "E");
        CHECK(ch && ch->childText("itunes:x") == "U");
        CHECK(ch && ch->childText("foo:bar") == "F");
        // the binding ends with its element
        const auto doc2 = parseXml(R"(<r><a xmlns:p="http://search.yahoo.com/mrss/"><p:x/></a><p:y/></r>)");
        const auto& r = doc2.children.front();
        CHECK(r.child("a") && r.child("a")->child("media:x"));
        CHECK(r.child("p:y") != nullptr);
    }
    {   // sloppy markup: unclosed elements at the end, stray end tags, a bare '&' and '<' in text
        const auto doc = parseXml("<a><b>one & two</c> 1 < 2<d>x");
        const auto& a = doc.children.front();
        CHECK(a.child("b") && a.child("b")->text.find("one & two") == 0);
        const auto* b = a.child("b");
        CHECK(b && b->child("d") && b->child("d")->text == "x");
        CHECK(b && b->text.find("1 < 2") != std::string::npos);
    }
    {   // encodings: UTF-8 BOM, UTF-16 LE/BE with BOM, Windows-1252 bytes
        CHECK(parseXml("\xEF\xBB\xBF<a>b</a>").children.front().text == "b");
        std::string le = "\xFF\xFE", be = "\xFE\xFF";
        for (wchar_t ch : std::wstring(L"<a>\u00E7\u011F</a>")) {
            le.push_back(static_cast<char>(ch & 0xFF));
            le.push_back(static_cast<char>(ch >> 8));
            be.push_back(static_cast<char>(ch >> 8));
            be.push_back(static_cast<char>(ch & 0xFF));
        }
        CHECK(parseXml(le).children.front().text == "\xC3\xA7\xC4\x9F");
        CHECK(parseXml(be).children.front().text == "\xC3\xA7\xC4\x9F");
        const auto latin = parseXml("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a>caf\xE9 \x93q\x94</a>");
        CHECK(latin.children.front().text == "caf\xC3\xA9 \xE2\x80\x9Cq\xE2\x80\x9D");
        // declared Latin-1 but really UTF-8: UTF-8 wins
        CHECK(parseXml("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a>caf\xC3\xA9</a>").children.front().text == "caf\xC3\xA9");
    }
    CHECK(throwsPodcastError([] { parseXml("<a><!-- open"); }));
    CHECK(throwsPodcastError([] { parseXml("<a><![CDATA[ open"); }));
    CHECK(throwsPodcastError([] { parseXml("<a b=\"open></a>"); }));
    CHECK(throwsPodcastError([] {
        std::string deep;
        for (int i = 0; i < 400; ++i) deep += "<x>";
        parseXml(deep);
    }));
    CHECK(parseXml("").children.empty());
    CHECK(parseXml("just text").children.empty());
}

static void testText() {
    std::printf("text\n");
    using podcast::htmlToText;
    CHECK(htmlToText("<p>First&nbsp;line</p><p>Second <b>bold</b></p>") == "First line\nSecond bold");
    CHECK(htmlToText("<h2>Title</h2><p>body</p>") == "Title\n\nbody");
    CHECK(htmlToText("a<br>b<br/>c") == "a\nb\nc");
    CHECK(htmlToText("<ul><li>one</li><li>two</li></ul>after") == "\xE2\x80\xA2 one\n\xE2\x80\xA2 two\n\nafter");
    CHECK(htmlToText("x<script>var a = '<p>';</script>y<style>p{}</style>z") == "xyz");
    CHECK(htmlToText("  lots   of\n\n\n\n spaces  ") == "lots of\n\nspaces");
    CHECK(htmlToText("Plain\nline breaks\nkept") == "Plain\nline breaks\nkept");
    CHECK(htmlToText("Tom &amp; Jerry &#8212; &quot;hi&quot; &unknown; &") == "Tom & Jerry \xE2\x80\x94 \"hi\" &unknown; &");
    CHECK(htmlToText("<a href=\"x\">link</a> text <!-- hidden --> end") == "link text end");
    CHECK(htmlToText("").empty());
    CHECK(htmlToText("<p></p><br><br>") == "");
}

static void testDates() {
    std::printf("dates\n");
    using podcast::parseDurationMs;
    using podcast::parseRfc822;
    constexpr int64_t t = 1033563600;   // 2002-10-02 13:00:00 UTC
    CHECK(parseRfc822("Wed, 02 Oct 2002 13:00:00 GMT") == t);
    CHECK(parseRfc822("Wed, 02 Oct 2002 15:00:00 +0200") == t);
    CHECK(parseRfc822("Wed, 02 Oct 2002 08:00:00 EST") == t);
    CHECK(parseRfc822("Wed, 02 Oct 2002 06:00:00 -07:00") == t);
    CHECK(parseRfc822("02 Oct 2002 13:00 GMT") == t);
    CHECK(parseRfc822("Wed, 2 Oct 02 13:00:00 GMT") == t);
    CHECK(parseRfc822("wed, 02 oct 2002 13:00:00 gmt") == t);
    CHECK(parseRfc822("Wednesday, 02 October 2002 13:00:00 UTC") == t);
    CHECK(parseRfc822("Wed,02 Oct 2002 13:00:00 Z") == t);
    CHECK(parseRfc822("Wed, 02 Oct 2002 13:00:00") == t);   // no zone: UTC
    CHECK(parseRfc822("Wed, 02 Oct 2002 16:00:00 GMT+0300") == t);
    CHECK(parseRfc822("  Wed, 02 Oct 2002 13:00:00 +0000  ") == t);
    CHECK(parseRfc822("2002-10-02T13:00:00Z") == t);
    CHECK(parseRfc822("2002-10-02T16:00:00+03:00") == t);
    CHECK(parseRfc822("2002-10-02 13:00:00") == t);
    CHECK(parseRfc822("2002-10-02") == t - 13 * 3600);
    CHECK(parseRfc822("Mon, 29 Feb 2016 00:00:00 GMT") == 1456704000);
    CHECK(parseRfc822("") == 0);
    CHECK(parseRfc822("not a date") == 0);
    CHECK(parseRfc822("Wed, 45 Oct 2002 13:00:00 GMT") == 0);
    CHECK(parseRfc822("Wed, 02 Foo 2002 13:00:00 GMT") == 0);

    CHECK(parseDurationMs("3600") == 3'600'000);
    CHECK(parseDurationMs("3600.5") == 3'600'500);
    CHECK(parseDurationMs("59:02") == 3'542'000);
    CHECK(parseDurationMs("1:02:03") == 3'723'000);
    CHECK(parseDurationMs(" 01:00:00 ") == 3'600'000);
    CHECK(parseDurationMs("90:00") == 5'400'000);
    CHECK(parseDurationMs("45 min") == 45'000);   // a unit after a plain number: seconds as feeds (wrongly) mean
    CHECK(parseDurationMs("") == 0);
    CHECK(parseDurationMs("abc") == 0);
    CHECK(parseDurationMs("-5") == 0);
    CHECK(parseDurationMs("1:2:3:4") == 0);
    CHECK(parseDurationMs("1::3") == 0);
    CHECK(parseDurationMs("0") == 0);
}

static const char* kFeed = R"(<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0" xmlns:itunes="http://www.itunes.com/dtds/podcast-1.0.dtd" xmlns:content="http://purl.org/rss/1.0/modules/content/"
     xmlns:media="http://search.yahoo.com/mrss/">
<channel>
  <title>  Test   Show </title>
  <link>https://show.example</link>
  <description><![CDATA[<p>About the <b>show</b>.</p>]]></description>
  <itunes:owner><itunes:name>Owner Name</itunes:name></itunes:owner>
  <itunes:image href="https://img.example/show.jpg"/>
  <itunes:category text="Society &amp; Culture"><itunes:category text="History"/></itunes:category>
  <item>
    <title>Old episode</title>
    <guid isPermaLink="false">ep-1</guid>
    <pubDate>Mon, 01 Jan 2024 10:00:00 +0000</pubDate>
    <enclosure url="https://cdn.example/ep1.mp3" length="1234" type="audio/mpeg"/>
    <itunes:duration>12:30</itunes:duration>
    <description>Plain notes
second line</description>
  </item>
  <item>
    <title>Newest episode</title>
    <guid>ep-3</guid>
    <pubDate>Wed, 03 Jan 2024 10:00:00 GMT</pubDate>
    <enclosure url="https://cdn.example/ep3.m4a?x=1" length="bogus" type="audio/x-m4a"/>
    <itunes:duration>3725</itunes:duration>
    <itunes:image href="https://img.example/ep3.jpg"/>
    <itunes:explicit>yes</itunes:explicit>
    <itunes:season>2</itunes:season>
    <itunes:episode>14</itunes:episode>
    <description>short</description>
    <content:encoded><![CDATA[<p>Full <i>notes</i> &amp; links</p><ul><li>one</li></ul>]]></content:encoded>
  </item>
  <item>
    <title>Middle via media:content</title>
    <guid>ep-2</guid>
    <pubDate>Tue, 02 Jan 2024 10:00:00 GMT</pubDate>
    <media:content url="https://cdn.example/ep2.mp3" type="audio/mpeg"/>
  </item>
  <item><title>No audio</title><guid>ep-x</guid><pubDate>Thu, 04 Jan 2024 10:00:00 GMT</pubDate></item>
  <item><title>Duplicate</title><guid>ep-1</guid><enclosure url="https://cdn.example/dup.mp3"/></item>
  <item><title>Undated</title><enclosure url="https://cdn.example/undated.mp3"/></item>
  <item><title>Bad URL</title><guid>bad</guid><enclosure url="ftp://cdn.example/x.mp3"/></item>
</channel>
</rss>)";

static void testFeed() {
    std::printf("feed\n");
    const std::string url = "https://feeds.example/show.xml";
    const auto show = podcast::parseFeed(kFeed, url);
    CHECK(show.feedUrl == url);
    CHECK(show.title == "Test Show");
    CHECK(show.author == "Owner Name");
    CHECK(show.description == "About the show.");
    CHECK(show.image == "https://img.example/show.jpg");
    CHECK(show.link == "https://show.example");
    CHECK(show.categories.size() == 2 && show.categories[0] == "Society & Culture" && show.categories[1] == "History");
    CHECK(show.episodes.size() == 4);
    if (show.episodes.size() == 4) {
        const auto& e3 = show.episodes[0];
        CHECK(e3.guid == "ep-3" && e3.title == "Newest episode");
        CHECK(e3.url == "https://cdn.example/ep3.m4a?x=1");
        CHECK(e3.length == 0);
        CHECK(e3.durationMs == 3'725'000);
        CHECK(e3.image == "https://img.example/ep3.jpg");
        CHECK(e3.explicitContent && e3.season == 2 && e3.number == 14);
        CHECK(e3.description == "Full notes & links\n\n\xE2\x80\xA2 one");
        CHECK(e3.show == "Test Show" && e3.feedUrl == url);
        CHECK(show.episodes[1].guid == "ep-2" && show.episodes[1].url == "https://cdn.example/ep2.mp3");
        CHECK(show.episodes[1].image == "https://img.example/show.jpg");
        const auto& e1 = show.episodes[2];
        CHECK(e1.guid == "ep-1" && e1.length == 1234 && e1.durationMs == 750'000);
        CHECK(e1.description == "Plain notes\nsecond line");
        CHECK(e1.published == 1704103200);
        CHECK(show.episodes[3].title == "Undated" && show.episodes[3].published == 0);
        CHECK(show.episodes[3].guid == "https://cdn.example/undated.mp3");
    }
    CHECK(throwsPodcastError([] { podcast::parseFeed("<feed xmlns=\"http://www.w3.org/2005/Atom\"><entry/></feed>", "u"); }));
    CHECK(throwsPodcastError([] { podcast::parseFeed("<html><body>Not found</body></html>", "u"); }));
    CHECK(throwsPodcastError([] { podcast::parseFeed("<rss></rss>", "u"); }));
    CHECK(podcast::parseFeed("<rss><channel><title>Empty</title></channel></rss>", "u").episodes.empty());

    // A big feed: fast enough and bounded.
    std::string big = "<rss><channel><title>Big</title>";
    for (int i = 0; i < 5000; ++i)
        big += "<item><title>E" + std::to_string(i) + "</title><guid>" + std::to_string(i) + "</guid><enclosure url=\"https://x.example/" +
               std::to_string(i) + ".mp3\"/><pubDate>Mon, 01 Jan 2024 10:00:00 GMT</pubDate><description><![CDATA[<p>" +
               std::string(400, 'x') + "</p>]]></description></item>";
    big += "</channel></rss>";
    const auto t0 = st::testenv::tickMs();
    const auto bigShow = podcast::parseFeed(big, "u");
    const auto ms = st::testenv::tickMs() - t0;
    CHECK(bigShow.episodes.size() == podcast::kMaxEpisodes);
    std::printf("  5000-item feed (%zu KB) parsed in %llu ms\n", big.size() / 1024, ms);
    CHECK(ms < 3000);
}

static void testDirectory() {
    std::printf("directory\n");
    const auto results = podcast::parseSearch(R"({"resultCount":4,"results":[
      {"wrapperType":"track","kind":"podcast","collectionId":123,"trackId":123,"artistName":"Maker","collectionName":"Show One",
       "feedUrl":"https://feeds.example/one","artworkUrl100":"https://is1.mzstatic.com/a/100x100bb.jpg","artworkUrl600":"https://is1.mzstatic.com/a/600x600bb.jpg","primaryGenreName":"History"},
      {"wrapperType":"track","kind":"song","trackName":"A song","feedUrl":"https://x"},
      {"wrapperType":"track","kind":"podcast","collectionId":456,"collectionName":"No feed"},
      {"wrapperType":"track","kind":"podcast","collectionId":789,"collectionName":"Two","artistName":"B","feedUrl":"https://feeds.example/two","artworkUrl100":"https://is1.mzstatic.com/b/100x100bb.jpg"}]})");
    CHECK(results.size() == 2);
    if (results.size() == 2) {
        CHECK(results[0].appleId == "123" && results[0].title == "Show One" && results[0].author == "Maker");
        CHECK(results[0].feedUrl == "https://feeds.example/one" && results[0].genre == "History");
        CHECK(results[0].image == "https://is1.mzstatic.com/a/600x600bb.jpg");
        CHECK(results[1].image == "https://is1.mzstatic.com/b/600x600bb.jpg");
    }
    CHECK(throwsPodcastError([] { podcast::parseSearch("{oops"); }));
    CHECK(throwsPodcastError([] { podcast::parseSearch("[]"); }));

    const auto v2 = podcast::parseCharts(R"({"feed":{"title":"Top Shows","results":[
      {"artistName":"NYT","id":"1200361736","name":"The Daily","kind":"podcasts","artworkUrl100":"https://is1.mzstatic.com/c/100x100bb.png",
       "genres":[{"genreId":"1311","name":"News"}],"url":"https://podcasts.apple.com/us/podcast/the-daily/id1200361736"},
      {"id":"","name":"Broken"},{"artistName":"X","id":"42","name":"Second"}]}})");
    CHECK(v2.size() == 2);
    if (v2.size() == 2) {
        CHECK(v2[0].appleId == "1200361736" && v2[0].title == "The Daily" && v2[0].author == "NYT" && v2[0].genre == "News");
        CHECK(v2[0].image == "https://is1.mzstatic.com/c/600x600bb.png");
        CHECK(v2[0].feedUrl.empty());
    }
    const auto legacy = podcast::parseCharts(R"({"feed":{"entry":[{"im:name":{"label":"Legacy Show"},"im:artist":{"label":"L"},
      "im:image":[{"label":"https://is1.mzstatic.com/d/55x55bb.png"},{"label":"https://is1.mzstatic.com/d/170x170bb.png"}],
      "id":{"label":"https://podcasts.apple.com/id99","attributes":{"im:id":"99"}},"category":{"attributes":{"label":"Comedy"}}}]}})");
    CHECK(legacy.size() == 1 && legacy[0].appleId == "99" && legacy[0].title == "Legacy Show" && legacy[0].genre == "Comedy");
    CHECK(legacy.size() == 1 && legacy[0].image == "https://is1.mzstatic.com/d/600x600bb.png");
    // A single legacy entry comes as an object, not an array.
    CHECK(podcast::parseCharts(R"({"feed":{"entry":{"im:name":{"label":"Solo"},"id":{"attributes":{"im:id":"7"}}}}})").size() == 1);
    CHECK(throwsPodcastError([] { podcast::parseCharts(R"({"feed":{"author":{}}})"); }));
}

static podcast::Episode episode(std::string guid, int64_t published = 1'700'000'000, int64_t durationMs = 600'000) {
    podcast::Episode e;
    e.guid = std::move(guid);
    e.feedUrl = "https://feeds.example/show";
    e.title = "Episode " + e.guid;
    e.show = "Show";
    e.url = "https://cdn.example/" + e.guid + ".mp3";
    e.published = published;
    e.durationMs = durationMs;
    e.image = "https://img.example/x.jpg";
    e.description = std::string(3000, 'd');
    return e;
}

static void testModel() {
    std::printf("model\n");
    const auto e = episode("g1");
    const std::string id = e.id();
    CHECK(id == podcast::episodeId(e.feedUrl, "g1"));
    CHECK(id.rfind("podcast:", 0) == 0 && id.size() == 8 + 16);
    CHECK(catalog::isPodcastId(id));
    CHECK(!catalog::isPodcastId("podcast:"));
    CHECK(!catalog::isPodcastId("spotify:track:x"));
    CHECK(podcast::episodeId("https://a", "g") != podcast::episodeId("https://b", "g"));
    const auto t = podcast::toTrack(e);
    CHECK(t.id == id && t.name == "Episode g1" && t.artistLine() == "Show" && t.album.name == "Show");
    CHECK(t.durationMs == 600'000 && t.album.images.size() == 1 && t.addedAt == e.published);

    CHECK(!podcast::playedAt(0, 600'000));
    CHECK(!podcast::playedAt(500'000, 600'000));
    CHECK(podcast::playedAt(570'000, 600'000));   // 95 %
    CHECK(podcast::playedAt(3'571'000, 3'600'000));   // last 30 s of an hour
    CHECK(!podcast::playedAt(3'000'000, 3'600'000));
    CHECK(!podcast::playedAt(100, 0));

    auto withType = [](std::string type, std::string url) {
        podcast::Episode x;
        x.mimeType = std::move(type);
        x.url = std::move(url);
        return podcast::mimeFor(x);
    };
    CHECK(withType("audio/mpeg", "https://a/x") == "audio/mpeg");
    CHECK(withType("audio/x-m4a", "https://a/x") == "audio/mp4");
    CHECK(withType("audio/mpeg; charset=binary", "https://a/x") == "audio/mpeg");
    CHECK(withType("", "https://a/x.m4a?t=1") == "audio/mp4");
    CHECK(withType("application/octet-stream", "https://a/x.mp3") == "audio/mpeg");
    CHECK(withType("", "https://a/stream") == "");

#ifdef _WIN32
    CHECK(podcast::sanitizeFileName("a/b:c*?\"<>|d") == L"a_b_c______d");
    CHECK(podcast::sanitizeFileName("  trailing dots... ") == L"trailing dots");
    CHECK(podcast::sanitizeFileName("CON") == L"_CON");
    CHECK(podcast::sanitizeFileName("nul.txt") == L"_nul.txt");
#else
    // Linux file-name rules (core/FileName.cpp): only "/" and control characters go, no reserved names, dots stay.
    CHECK(podcast::sanitizeFileName("a/b:c*?\"<>|d") == L"a_b:c*?\"<>|d");
    CHECK(podcast::sanitizeFileName("  trailing dots... ") == L"trailing dots...");
    CHECK(podcast::sanitizeFileName("CON") == L"CON");
    CHECK(podcast::sanitizeFileName(".hidden") == L"_hidden");
#endif
    CHECK(podcast::sanitizeFileName("") == L"_");
    CHECK(podcast::sanitizeFileName(std::string(300, 'x')).size() == 100);
    auto named = e;
    named.published = 1704103200;   // 2024-01-01
    named.title = "Part 1: Start?";
    named.show = "My/Show";
    named.mimeType = "audio/x-m4a";
    named.url = "https://cdn.example/file";
#ifdef _WIN32
    CHECK(podcast::downloadPath(L"C:\\Music", named) == fs::path(L"C:\\Music\\Podcasts\\My_Show\\2024-01-01 Part 1_ Start_.m4a"));
#else
    CHECK(podcast::downloadPath(L"/home/u/Music", named) == fs::path(L"/home/u/Music/Podcasts/My_Show/2024-01-01 Part 1: Start?.m4a"));
#endif
    named.published = 0;
    named.mimeType.clear();
    named.url = "https://cdn.example/file.mp3?x";
#ifdef _WIN32
    CHECK(podcast::downloadPath(L"C:\\Music", named) == fs::path(L"C:\\Music\\Podcasts\\My_Show\\Part 1_ Start_.mp3"));
#else
    CHECK(podcast::downloadPath(L"/home/u/Music", named) == fs::path(L"/home/u/Music/Podcasts/My_Show/Part 1: Start?.mp3"));
#endif
    named.url = "https://cdn.example/file";
    CHECK(podcast::downloadPath(L"C:\\Music", named).extension() == L".mp3");

    // JSON round trip
    auto back = podcast::episodeFromJson(podcast::toJson(named));
    CHECK(back.id() == named.id() && back.title == named.title && back.url == named.url && back.description == named.description);
    CHECK(throwsPodcastError([] { podcast::episodeFromJson(nlohmann::json::object()); }));
    const auto show = podcast::parseFeed(kFeed, "https://feeds.example/show.xml");
    const auto show2 = podcast::showFromJson(podcast::toJson(show));
    CHECK(show2.title == show.title && show2.episodes.size() == show.episodes.size() && show2.categories == show.categories);
}

static void testStore() {
    std::printf("store\n");
    const fs::path file = g_dir / "podcasts.json";
    std::error_code ec;
    fs::remove(file, ec);
    podcast::Store s;
    s.load(file);
    CHECK(s.subscriptions().empty() && !s.dirty());
    int notified = 0;
    auto owner = std::make_shared<char>();
    s.subscribe(owner, [&] { ++notified; });

    podcast::Show show;
    show.feedUrl = "https://feeds.example/show";
    show.title = "Show";
    show.author = "Author";
    show.image = "https://img.example/show.jpg";
    show.episodes = {episode("b", 1'700'000'200), episode("a", 1'700'000'100)};
    s.subscribe(show, false, 1'700'001'000);
    CHECK(s.isSubscribed(show.feedUrl) && notified == 1);
    CHECK(s.subscription(show.feedUrl)->seenUntil == 1'700'000'200);
    CHECK(s.newEpisodeCount() == 0);
    CHECK(s.find(show.episodes[0].id()) != nullptr);
    s.subscribe(show, false, 1);   // again: no-op
    CHECK(s.subscriptions().size() == 1);

    // two new episodes arrive, then the show page is seen
    auto fresh = show;
    fresh.title = "Show (renamed)";
    fresh.episodes.insert(fresh.episodes.begin(), {episode("d", 1'700'000'400), episode("c", 1'700'000'300)});
    CHECK(s.refreshed(fresh, 1'700'002'000) == 2);
    CHECK(s.newEpisodeCount() == 2 && s.subscription(show.feedUrl)->title == "Show (renamed)");
    CHECK(s.refreshed(fresh, 1'700'003'000) == 0);   // nothing more
    s.setPlayed(fresh.episodes[0], true, 1'700'003'100);
    CHECK(s.newEpisodeCount() == 1);
    s.markSeen(show.feedUrl, 1'700'000'400);
    CHECK(s.newEpisodeCount() == 0);
    CHECK(s.refreshed(fresh, 1'700'004'000) == 0 && s.newEpisodeCount() == 0);

    // positions, played rule, resume, continue listening
    const auto a = show.episodes[1], b = show.episodes[0];
    s.setPosition(a, 0, 600'000, 10);   // nothing to remember
    CHECK(s.state(a.id()) == nullptr);
    s.setPosition(a, 120'000, 600'000, 20);
    CHECK(s.state(a.id()) && s.state(a.id())->positionMs == 120'000);
    CHECK(s.resumePosition(a.id()) == 117'000);
    s.setPosition(b, 5'000, 600'000, 30);
    CHECK(s.resumePosition(b.id()) == 0);   // under 10 s: from the start
    auto progress = s.inProgress(10);
    CHECK(progress.size() == 2 && progress[0].id() == b.id());
    s.setPosition(a, 590'000, 600'000, 40);   // the end: played, position cleared
    CHECK(s.isPlayed(a.id()) && s.resumePosition(a.id()) == 0);
    CHECK(s.inProgress(10).size() == 1);
    s.setPosition(a, 60'000, 600'000, 50);    // listening again
    CHECK(!s.isPlayed(a.id()) && s.state(a.id())->positionMs == 60'000);
    s.setPlayed(a, false, 60);
    CHECK(s.state(a.id())->positionMs == 0);

    // downloads
    s.setDownloaded(b, "C:\\x\\b.mp3", 1234, 70);
    s.setDownloaded(a, "C:\\x\\a.mp3", 99, 80);
    CHECK(s.downloadedFile(b.id()) == "C:\\x\\b.mp3");
    auto dl = s.downloaded();
    CHECK(dl.size() == 2 && dl[0].id() == a.id());
    s.clearDownload(a.id());
    CHECK(s.downloadedFile(a.id()).empty() && s.downloaded().size() == 1);

    // queue window + persistence
    std::vector<podcast::Episode> many;
    for (int i = 0; i < 700; ++i) many.push_back(episode("q" + std::to_string(i)));
    s.rememberQueue(many, 650);
    CHECK(s.save());
    podcast::Store r;
    r.load(file);
    CHECK(r.subscriptions().size() == 1 && r.subscription(show.feedUrl)->title == "Show (renamed)");
    CHECK(r.state(b.id()) && r.state(b.id())->positionMs == 5'000 && r.downloadedFile(b.id()) == "C:\\x\\b.mp3");
    CHECK(r.find("podcast:0000000000000000") == nullptr);
    CHECK(r.find(many[650].id()) != nullptr);   // kept: in the window around the playing one
    CHECK(r.find(many[699].id()) != nullptr);
    CHECK(r.find(many[10].id()) == nullptr);    // dropped: more than 100 before it
    CHECK(r.find(b.id()) && r.find(b.id())->description.size() < 1600);   // stored notes are capped
    r.unsubscribe(show.feedUrl);
    CHECK(r.subscriptions().empty());

    // the state bound: the oldest go first, downloads stay
    podcast::Store big;
    big.load(g_dir / "big.json");
    big.setDownloaded(episode("keep"), "C:\\keep.mp3", 1, 0);
    for (size_t i = 0; i < podcast::Store::kMaxStates + 20; ++i) big.setPosition(episode("s" + std::to_string(i)), 60'000, 600'000, 100 + int64_t(i));
    CHECK(big.inProgress(100000).size() <= podcast::Store::kMaxStates);
    CHECK(!big.downloadedFile(episode("keep").id()).empty());
    CHECK(big.state(episode("s0").id()) == nullptr);

    // damaged file: set aside as .corrupt (never saved over); a readable one with damaged entries is kept as .bad
    {
        std::ofstream f(g_dir / "bad.json", std::ios::binary);
        f << "{ not json";
    }
    podcast::Store bad;
    bad.load(g_dir / "bad.json");
    CHECK(bad.subscriptions().empty());
    CHECK(fs::exists(g_dir / "bad.json.corrupt"));
    CHECK(bad.save() && fs::file_size(g_dir / "bad.json.corrupt") == 10);
    {
        std::ofstream f(g_dir / "bad.json", std::ios::binary);
        f << R"({"subscriptions":{"x":1},"episodes":7})";
    }
    bad.load(g_dir / "bad.json");
    CHECK(bad.subscriptions().empty());
}

// Spotify shows -> directory entries: the score, the best candidate, the links kept in podcasts.json.
static podcast::DirectoryEntry entry(std::string title, std::string author, std::string feed = {}) {
    podcast::DirectoryEntry e;
    e.title = std::move(title);
    e.author = std::move(author);
    e.feedUrl = feed.empty() ? "https://feeds.example/" + std::to_string(std::hash<std::string>{}(e.title + e.author)) : feed;
    e.appleId = "1";
    return e;
}

static void testSpotifyMatch() {
    std::printf("spotify match\n");
    using podcast::kMatchMin;
    using podcast::matchScore;
    // Same name and publisher, whatever the case, accents, "The" / "Podcast" and punctuation.
    CHECK(matchScore("The Daily", "The New York Times", entry("The Daily", "The New York Times")) == 100);
    CHECK(matchScore("Çok Bilinmeyenli Denklem", "Sözcü", entry("COK BILINMEYENLI DENKLEM", "Sozcu")) == 100);
    CHECK(matchScore("Hikaye Odası", "Erdem Sezer", entry("Hikaye Odası Podcast", "Erdem Sezer")) == 100);
    CHECK(matchScore("Rock'n Coke", "Duman", entry("Rockn Coke", "Duman")) == 100);
    CHECK(matchScore("Bilim & Teknoloji", "X", entry("Bilim and Teknoloji", "X")) == 100);
    // An unknown publisher on one side: the same name still counts.
    CHECK(matchScore("Darknet Diaries", "", entry("Darknet Diaries", "Jack Rhysider")) >= kMatchMin);
    // A publisher written another way ("NPR" in "NPR News") confirms it.
    CHECK(matchScore("Up First", "NPR", entry("Up First", "NPR News")) >= kMatchMin);
    // A name contained in the other one, at least half its length, with the same publisher.
    const int longer = matchScore("Tarih Sohbetleri", "Yayıncı", entry("Tarih Sohbetleri Sezon 2", "Yayıncı"));
    CHECK(longer >= kMatchMin && longer < 100);
    // A short name inside a much longer one: a different show of the same publisher.
    CHECK(matchScore("Duman", "Duman", entry("Duman Rock n Coke Canlı Konserler", "Duman")) < kMatchMin);
    // A generic name from someone else is not the show.
    CHECK(matchScore("The Daily", "Some Student", entry("The Daily", "The New York Times")) < kMatchMin);
    // A distinctive name from another publisher still is (the directory often lists the host, Spotify the network).
    CHECK(matchScore("Sesli Kitaplar ve Hikayeler Kulübü", "Kulüp", entry("Sesli Kitaplar ve Hikayeler Kulübü", "Ahmet Yılmaz")) >= kMatchMin);
    // Unrelated names.
    CHECK(matchScore("Bilim Kafası", "Ali", entry("Tarih Defteri", "Ali")) < kMatchMin);
    CHECK(matchScore("", "Ali", entry("Tarih Defteri", "Ali")) == 0);

    // bestMatch: the best scoring one wins (not the first), ties keep the directory's order, a rejected feed is skipped,
    // entries without a feed never count.
    const std::vector<podcast::DirectoryEntry> list = {
        entry("The Daily Show", "Comedy Central", "https://feeds.example/tds"),
        entry("The Daily", "The New York Times", "https://feeds.example/nyt"),
        entry("The Daily", "The New York Times", "https://feeds.example/nyt-copy"),
        entry("The Daily (no feed)", "The New York Times", "not a url"),
    };
    int score = 0;
    auto m = podcast::bestMatch("The Daily", "The New York Times", list, {}, &score);
    CHECK(m && m->feedUrl == "https://feeds.example/nyt" && score == 100);
    m = podcast::bestMatch("The Daily", "The New York Times", list, "https://feeds.example/nyt");
    CHECK(m && m->feedUrl == "https://feeds.example/nyt-copy");
    CHECK(!podcast::bestMatch("Something Else Entirely", "Nobody", list, {}, &score));
    CHECK(score < kMatchMin);
    CHECK(!podcast::bestMatch("The Daily", "The New York Times", {}));

    // Links in the store: fresh while matched, "no feed" for a week; kept across a reload; a rejection is remembered and
    // survives a later lookup; listeners are not called (the Spotify module notifies its own).
    const fs::path file = g_dir / "links.json";
    std::error_code ec;
    fs::remove(file, ec);
    podcast::Store s;
    s.load(file);
    int notified = 0;
    auto owner = std::make_shared<char>();
    s.subscribe(owner, [&] { ++notified; });
    const std::string a = "spotify:show:1IxHbXJGMc8hdfbT3dHPQI", b = "spotify:show:5Ijs5lR9bb0UOaZiOfnWi7";
    const int64_t t0 = 1'800'000'000;
    CHECK(!s.spotifyLink(a) && !s.spotifyLinkFresh(a, t0));
    podcast::SpotifyLink la;
    la.showName = "Show A";
    la.showPublisher = "Pub A";
    la.showImage = "https://i.scdn.co/image/a";
    la.feedUrl = "https://feeds.example/a";
    la.appleId = "42";
    la.title = "Show A";
    la.author = "Pub A";
    la.image = "javascript:alert(1)";   // not http(s): dropped
    la.score = 100;
    la.checkedAt = t0;
    s.setSpotifyLink(a, la);
    podcast::SpotifyLink lb;
    lb.showName = "Show B";
    lb.checkedAt = t0;
    s.setSpotifyLink(b, lb);
    s.setSpotifyLink("spotify:episode:x", lb);   // not a show: ignored
    CHECK(notified == 0 && s.dirty());
    CHECK(s.spotifyLink(a) && s.spotifyLink(a)->matched() && s.spotifyLink(a)->image.empty());
    CHECK(s.spotifyLinkFresh(a, t0 + 400 * 86400));   // a match stays
    CHECK(s.spotifyLinkFresh(b, t0 + 86400) && !s.spotifyLink(b)->matched());
    CHECK(!s.spotifyLinkFresh(b, t0 + podcast::Store::kSpotifyRecheckSec + 1));   // looked up again after a week
    CHECK(!s.spotifyLink("spotify:episode:x"));
    CHECK(s.save());
    podcast::Store r;
    r.load(file);
    CHECK(r.spotifyLink(a) && r.spotifyLink(a)->feedUrl == "https://feeds.example/a" && r.spotifyLink(a)->appleId == "42");
    CHECK(r.spotifyLink(a)->showName == "Show A" && r.spotifyLink(a)->showImage == "https://i.scdn.co/image/a" &&
          r.spotifyLink(a)->score == 100);
    CHECK(r.spotifyLink(b) && !r.spotifyLink(b)->matched() && r.spotifyLink(b)->checkedAt == t0);
    r.rejectSpotifyLink(a, t0 + 10);
    CHECK(!r.spotifyLink(a)->matched() && r.spotifyLink(a)->rejectedFeed == "https://feeds.example/a");
    CHECK(r.spotifyLinkFresh(a, t0 + 20));   // "no feed" now, for a week
    podcast::SpotifyLink again = la;
    again.feedUrl = "https://feeds.example/a2";
    r.setSpotifyLink(a, again);   // a later lookup keeps the rejection
    CHECK(r.spotifyLink(a)->rejectedFeed == "https://feeds.example/a" && r.spotifyLink(a)->feedUrl == "https://feeds.example/a2");
    // The bound: the oldest lookups go.
    for (size_t i = 0; i < podcast::Store::kMaxSpotifyLinks + 5; ++i) {
        podcast::SpotifyLink l;
        l.checkedAt = t0 + 100 + static_cast<int64_t>(i);
        r.setSpotifyLink("spotify:show:n" + std::to_string(i), l);
    }
    CHECK(!r.spotifyLink(b));   // checked at t0: among the oldest
    CHECK(r.spotifyLink("spotify:show:n" + std::to_string(podcast::Store::kMaxSpotifyLinks + 4)) != nullptr);
}

static void testLive() {
    std::printf("live\n");
    auto& c = podcast::Client::shared();
    c.setUserAgent("ShadeTube-test/1.0 (+https://github.com/shadesofdeath/ShadeTube)");
    c.setCacheDir(g_dir / "cache");
    try {
        const auto results = c.search("history", "TR", 10);
        std::printf("  search: %zu result(s)%s\n", results.size(), results.empty() ? "" : (" - " + results[0].title).c_str());
        CHECK(!results.empty());
        const auto charts = c.topCharts("TR", 20);
        std::printf("  charts TR: %zu show(s)%s\n", charts.size(), charts.empty() ? "" : (" - " + charts[0].title).c_str());
        CHECK(!charts.empty());
        std::string chartFeed;
        if (!charts.empty()) {
            chartFeed = c.lookupFeed(charts[0].appleId);
            std::printf("  lookup %s -> %s\n", charts[0].appleId.c_str(), chartFeed.c_str());
            CHECK(!chartFeed.empty());
        }
        if (results.empty()) return;
        const auto show = c.feed(results[0].feedUrl, true, false);
        std::printf("  feed \"%s\": %zu episode(s)\n", show.title.c_str(), show.episodes.size());
        CHECK(!show.episodes.empty());
        CHECK(c.cachedFeed(results[0].feedUrl).has_value());
        if (show.episodes.empty()) return;
        const auto& e = show.episodes.front();
        const auto media = c.resolveMedia(e.url, false);
        std::printf("  media: %s (%lld bytes, %s)\n", media.url.substr(0, 80).c_str(), static_cast<long long>(media.length), media.mimeType.c_str());
        CHECK(podcast::isHttpUrl(media.url));
        // A partial download, canceled, then resumed a bit further and canceled again: the .part grows.
        const fs::path target = g_dir / "dl" / "episode.mp3";
        std::atomic<bool> cancel{false};
        int64_t seen = 0;
        auto stopAt = [&](int64_t limit) {
            return [&, limit](int64_t done, int64_t) {
                seen = done;
                if (done >= limit) cancel = true;
            };
        };
        CHECK(throwsPodcastError([&] { c.download(e.url, target, false, stopAt(300 * 1024), cancel); }));
        fs::path part = target;
        part += L".part";
        const auto first = fs::exists(part) ? fs::file_size(part) : 0;
        cancel = false;
        CHECK(throwsPodcastError([&] { c.download(e.url, target, false, stopAt(static_cast<int64_t>(first) + 300 * 1024), cancel); }));
        const auto second = fs::exists(part) ? fs::file_size(part) : 0;
        std::printf("  partial download: %llu -> %llu bytes\n", static_cast<unsigned long long>(first), static_cast<unsigned long long>(second));
        CHECK(first >= 300 * 1024 && second > first);
        // A whole (small) episode of either show: the file ends up in place, the .part gone.
        std::vector<podcast::Episode> candidates = show.episodes;
        if (!chartFeed.empty())
            for (auto& ep : c.feed(chartFeed, false, false).episodes) candidates.push_back(std::move(ep));
        const podcast::Episode* small = nullptr;
        for (const auto& ep : candidates)
            if (ep.length > 0 && ep.length < 40ll * 1024 * 1024 && (!small || ep.length < small->length)) small = &ep;
        if (small) {
            const fs::path whole = g_dir / "dl" / "small.mp3";
            cancel = false;
            const int64_t bytes = c.download(small->url, whole, false, {}, cancel);
            fs::path wholePart = whole;
            wholePart += L".part";
            std::printf("  full download: %lld bytes (feed says %lld)\n", static_cast<long long>(bytes), static_cast<long long>(small->length));
            CHECK(fs::exists(whole) && static_cast<int64_t>(fs::file_size(whole)) == bytes && !fs::exists(wholePart));
        }
    } catch (const std::exception& ex) {
        std::printf("  FAIL live: %s\n", ex.what());
        ++g_failures;
    }
    // Spotify shows -> public feeds: a well-known show, one that doesn't exist; the lookups keep their distance.
    try {
        const auto t0 = std::chrono::steady_clock::now();
        const auto daily = c.findFeed("The Daily", "The New York Times", "US");
        std::printf("  findFeed \"The Daily\" -> %s\n", daily ? (daily->title + " | " + daily->feedUrl).c_str() : "none");
        CHECK(daily && daily->title.find("Daily") != std::string::npos);
        const auto none = c.findFeed("Zzqx Shadetube No Such Show 8812", "Nobody At All", "TR");   // TR, then US
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  findFeed (no such show) -> %s; 3 directory requests in %lld ms\n", none ? "MATCH" : "none",
                    static_cast<long long>(ms));
        CHECK(!none);
        CHECK(ms >= 2 * std::chrono::duration_cast<std::chrono::milliseconds>(podcast::Client::kPoliteGap).count());
    } catch (const std::exception& ex) {
        std::printf("  FAIL findFeed: %s\n", ex.what());
        ++g_failures;
    }
    // Podcasting 2.0 extras of a real feed (Buzzcast): the JSON chapters, the same chapters as ID3 CHAP frames in the
    // audio's head (range requests), a transcript.
    try {
        const auto show = c.feed("https://feeds.buzzsprout.com/231452.rss", false, false);
        const podcast::Episode* e = nullptr;
        for (const auto& ep : show.episodes)
            if (!ep.chaptersUrl.empty() && !ep.transcripts.empty()) {
                e = &ep;
                break;
            }
        CHECK(e != nullptr);
        if (e) {
            const auto json = podcast::parseChaptersJson(c.fetchText(e->chaptersUrl, 1 << 20));
            std::string head = c.fetchHead(e->url, 64 * 1024, false);
            const size_t tag = podcast::id3TagSize(head);
            if (tag > head.size()) head = c.fetchHead(e->url, tag, false);
            const auto id3 = podcast::parseId3Chapters(head);
            std::printf("  Buzzcast \"%s\": %zu JSON chapters, ID3 tag %zu bytes with %zu chapters\n", e->title.substr(0, 40).c_str(),
                        json.size(), tag, id3.size());
            CHECK(!json.empty() && id3.size() == json.size());
            if (!json.empty() && id3.size() == json.size()) CHECK(id3.back().startMs / 1000 == json.back().startMs / 1000);
            const auto& t = e->transcripts.front();
            const auto cues = podcast::parseTranscript(c.fetchText(t.url, 4 << 20), podcast::transcriptFormat(t.type, t.url));
            std::printf("  transcript (%s): %zu cues\n", t.type.c_str(), cues.size());
            CHECK(cues.size() > 20);
        }
    } catch (const std::exception& ex) {
        std::printf("  FAIL Buzzcast extras: %s\n", ex.what());
        ++g_failures;
    }
    // Local addresses are refused unless allowed.
    CHECK(throwsPodcastError([&] { c.feed("http://127.0.0.1:9/feed.xml", true, false); }));
    CHECK(throwsPodcastError([&] { c.resolveMedia("http://192.168.1.1/a.mp3", false); }));
}

// ---- chapters / transcripts (app/PodcastChapters) and the per-show speech settings ------------------------------------

static std::string be32s(uint32_t v) {
    return {static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
}
static std::string box(const char* type, const std::string& body) { return be32s(static_cast<uint32_t>(body.size() + 8)) + type + body; }
// An ID3v2 frame: plain size (v2.3) or syncsafe (v2.4).
static std::string id3Frame(const char* id, const std::string& body, int version) {
    const uint32_t n = static_cast<uint32_t>(body.size());
    const std::string size = version == 4 ? std::string{static_cast<char>((n >> 21) & 0x7F), static_cast<char>((n >> 14) & 0x7F),
                                                        static_cast<char>((n >> 7) & 0x7F), static_cast<char>(n & 0x7F)}
                                          : be32s(n);
    return std::string(id) + size + std::string(2, '\0') + body;
}
static std::string id3Tag(const std::string& frames, int version, unsigned char flags = 0) {
    const uint32_t n = static_cast<uint32_t>(frames.size());
    return std::string("ID3") + static_cast<char>(version) + '\0' + static_cast<char>(flags) + static_cast<char>((n >> 21) & 0x7F) +
           static_cast<char>((n >> 14) & 0x7F) + static_cast<char>((n >> 7) & 0x7F) + static_cast<char>(n & 0x7F) + frames;
}
static std::string chapFrame(const std::string& id, uint32_t start, uint32_t end, const std::string& sub, int version) {
    return id3Frame("CHAP", id + '\0' + be32s(start) + be32s(end) + be32s(0xFFFFFFFF) + be32s(0xFFFFFFFF) + sub, version);
}

static void testChapters() {
    std::printf("chapters\n");
    using namespace podcast;
    // Podcasting 2.0 JSON (Buzzcast's file, plus a hidden entry, links, a picture and junk entries).
    auto json = parseChaptersJson(R"J({"version":"1.2.0","chapters":[{"startTime":0.0,"title":"Black Friday Marketing Mania"},
        {"startTime":146.0,"title":"Adapting Your Content To Ad Skipping","url":"https://www.buzzsprout.com","img":"https://x.example/a.jpg"},
        {"startTime":200.5,"title":"A picture change","toc":false},{"startTime":"oops"},{"title":"no start"},
        {"startTime":302.25,"title":"  Dynamic   Content  ","url":"javascript:alert(1)","endTime":400},
        {"startTime":1085.0,"title":"Post Show"}]})J");
    CHECK(json.size() == 4);
    if (json.size() == 4) {
        CHECK(json[1].startMs == 146000 && json[1].url == "https://www.buzzsprout.com" && json[1].image == "https://x.example/a.jpg");
        CHECK(json[2].startMs == 302250 && json[2].title == "Dynamic Content" && json[2].url.empty() && json[2].endMs == 400000);
    }
    finishChapters(json, 1418000);
    CHECK(json.size() == 4 && json[0].endMs == 146000 && json[2].endMs == 1085000 && json[3].endMs == 1418000);
    CHECK(chapterAt(json, 0) == 0 && chapterAt(json, 145999) == 0 && chapterAt(json, 146000) == 1 && chapterAt(json, 5'000'000) == 3);
    CHECK(parseChaptersJson("").empty() && parseChaptersJson("[1,2]").empty() && parseChaptersJson("{\"chapters\":5}").empty());

    // finish: sorted, duplicates and negatives out, a single chapter is no list.
    std::vector<Chapter> unsorted = {{5000, -1, "B"}, {0, -1, ""}, {0, -1, "A"}, {-5, -1, "neg"}, {9000, -1, "C"}};
    finishChapters(unsorted, 0);
    CHECK(unsorted.size() == 3 && unsorted[0].title == "A" && unsorted[1].title == "B" && unsorted[2].endMs == -1);
    std::vector<Chapter> one = {{0, -1, "Only"}};
    finishChapters(one, 1000);
    CHECK(one.empty());
    CHECK(chapterAt({}, 100) == -1 && chapterAt(unsorted, -1) == -1);

    // ID3v2.3: the real tag of a Buzzcast episode (pictures left out).
    const std::string_view fixture(reinterpret_cast<const char*>(kId3ChaptersFixture), kId3ChaptersFixtureSize);
    CHECK(id3TagSize(fixture) == kId3ChaptersFixtureSize);
    CHECK(id3TagSize(fixture.substr(0, 10)) == kId3ChaptersFixtureSize);   // the header is enough
    auto id3 = parseId3Chapters(fixture);
    std::printf("        ID3 fixture: %zu chapters\n", id3.size());
    CHECK(id3.size() == 6);
    if (id3.size() == 6) {
        CHECK(id3[0].startMs == 0 && id3[0].title == "Black Friday Marketing Mania" && id3[0].url.empty());
        CHECK(id3[1].startMs == 146000 && id3[1].endMs == 302000 && id3[1].title == "Adapting Your Content To Ad Skipping");
        CHECK(id3[5].startMs == 1085000 && id3[5].title == "Post Show: No Ghosts In Charleston");
    }
    finishChapters(id3, 0);
    CHECK(id3.size() == 6 && id3[5].endMs == -1);
    // ... the same chapters as the feed's JSON.
    CHECK(id3.size() == 6 && json.size() == 4 && id3[1].title == json[1].title && id3[5].startMs == json[3].startMs);

    // ID3v2.4: syncsafe sizes, UTF-8 / Latin-1 titles, a WXXX link, a CTOC that lists only two (and in another order),
    // a nested non-top-level CTOC ignored, a compressed frame skipped.
    {
        const std::string w = id3Frame("WXXX", std::string("\x03link", 5) + std::string(1, '\0') + "https://example.org/c2", 4);
        const std::string tag = id3Tag(
            id3Frame("TIT2", "\x03Show title", 4) +
                id3Frame("CTOC", std::string("sub\0\x01\x01" "c1\0", 9), 4) +
                id3Frame("CTOC", std::string("top\0\x03\x02" "c2\0c1\0", 12), 4) +
                chapFrame("c1", 0, 60000, id3Frame("TIT2", "\x03" "Giri\xC5\x9F", 4), 4) +
                chapFrame("c2", 60000, 120000, id3Frame("TIT2", std::string("\x00" "Caf\xE9", 5), 4) + w, 4) +
                chapFrame("c3", 120000, 180000, id3Frame("TIT2", "\x03Not listed", 4), 4),
            4);
        auto v4 = parseId3Chapters(tag);
        CHECK(v4.size() == 2);
        if (v4.size() == 2) {
            CHECK(v4[0].title == "Caf\xC3\xA9" && v4[0].url == "https://example.org/c2" && v4[0].startMs == 60000);
            CHECK(v4[1].title == "Giri\xC5\x9F");
        }
        finishChapters(v4, 180000);
        CHECK(v4.size() == 2 && v4[0].title == "Giri\xC5\x9F" && v4[1].endMs == 180000);
        // Without a CTOC: every CHAP. UTF-16 little-endian with a BOM; tag-level unsynchronisation (v2.3).
        const std::string utf16 = std::string("\x01\xFF\xFE" "A\0\xFF\0", 7);   // "A" U+00FF
        std::string frames = chapFrame("a", 1000, 2000, id3Frame("TIT2", utf16, 3), 3) + chapFrame("b", 3000, 4000, id3Frame("TIT2", std::string("\x00" "B", 2), 3), 3);
        // Unsynchronise: every 0xFF gets a 0x00 after it.
        std::string uns;
        for (char c : frames) {
            uns += c;
            if (static_cast<unsigned char>(c) == 0xFF) uns += '\0';
        }
        auto v3 = parseId3Chapters(id3Tag(uns, 3, 0x80));
        CHECK(v3.size() == 2 && v3[0].title == "A\xC3\xBF" && v3[1].startMs == 3000);
        CHECK(parseId3Chapters("ID3").empty() && parseId3Chapters("not a tag at all").empty());
        CHECK(id3TagSize(std::string_view("ID3\x04\0\0\x80\0\0\0", 10)) == 0);   // not syncsafe: no tag
        // Truncated: what is complete is read, nothing crashes.
        for (size_t cut = 10; cut < tag.size(); cut += 7) parseId3Chapters(std::string_view(tag).substr(0, cut));
    }

    // MP4 Nero chapters (moov / udta / chpl, version 1).
    {
        std::string chpl = std::string("\x01\0\0\0", 4) + std::string(4, '\0') + '\x03';
        auto entry = [](uint64_t ms, const std::string& title) {
            const uint64_t t = ms * 10000;
            return be32s(static_cast<uint32_t>(t >> 32)) + be32s(static_cast<uint32_t>(t)) + static_cast<char>(title.size()) + title;
        };
        chpl += entry(0, "Intro") + entry(95500, "Main topic") + entry(3'600'000, "Ende");
        const std::string file = box("ftyp", "M4A \0\0\0\0") + box("moov", box("mvhd", std::string(100, '\0')) + box("udta", box("chpl", chpl)));
        auto mp4 = parseMp4Chapters(file);
        CHECK(mp4.size() == 3 && mp4[1].startMs == 95500 && mp4[1].title == "Main topic" && mp4[2].startMs == 3'600'000);
        CHECK(parseMp4Chapters(box("moov", box("udta", box("chpl", chpl)))).size() == 3);   // the moov box itself
        CHECK(parseMp4Chapters(box("ftyp", "x") + box("mdat", std::string(50, 'x'))).empty());
        for (size_t cut = 0; cut < file.size(); cut += 5) parseMp4Chapters(std::string_view(file).substr(0, cut));
    }
}

static void testTranscripts() {
    std::printf("transcripts\n");
    using namespace podcast;
    CHECK(transcriptFormat("application/x-subrip", "") == TranscriptFormat::Srt);
    CHECK(transcriptFormat("application/srt", "") == TranscriptFormat::Srt);
    CHECK(transcriptFormat("text/vtt; charset=utf-8", "") == TranscriptFormat::Vtt);
    CHECK(transcriptFormat("application/json", "") == TranscriptFormat::Json);
    CHECK(transcriptFormat("TEXT/HTML", "") == TranscriptFormat::Html);
    CHECK(transcriptFormat("", "https://x.example/t.VTT?sig=1") == TranscriptFormat::Vtt);
    CHECK(transcriptFormat("", "https://x.example/t.srt") == TranscriptFormat::Srt);
    CHECK(transcriptFormat("application/pdf", "https://x.example/t.pdf") == TranscriptFormat::None);
    CHECK(transcriptPreference(TranscriptFormat::Vtt) > transcriptPreference(TranscriptFormat::Srt) &&
          transcriptPreference(TranscriptFormat::Srt) > transcriptPreference(TranscriptFormat::Json) &&
          transcriptPreference(TranscriptFormat::Json) > transcriptPreference(TranscriptFormat::Html) &&
          transcriptPreference(TranscriptFormat::None) == 0);

    // SRT (Buzzcast's): speaker prefixes, two-line cues, CRLF, a BOM, a cue without an index.
    const auto srt = parseTranscript("\xEF\xBB\xBF" "1\r\n00:00:00,080 --> 00:00:00,800\r\nKevin: Hey Jordan.\r\n\r\n2\r\n00:00:01,360 --> 00:00:02,000\r\n"
                                     "Jordan: Hey.\r\n\r\n3\r\n00:00:03,600 --> 00:00:06,400\r\nKevin: I've just opening my\r\ncomputer.\r\n\r\n"
                                     "00:01:02,000 --> 01:00:03,500\r\n<i>Music</i> &amp; more\r\n\r\nnot a cue\r\n",
                                     TranscriptFormat::Srt);
    CHECK(srt.size() == 4);
    if (srt.size() == 4) {
        CHECK(srt[0].startMs == 80 && srt[0].endMs == 800 && srt[0].speaker == "Kevin" && srt[0].text == "Hey Jordan.");
        CHECK(srt[2].text == "I've just opening my computer." && srt[2].speaker == "Kevin");
        CHECK(srt[3].startMs == 62000 && srt[3].endMs == 3'603'500 && srt[3].text == "Music & more" && srt[3].speaker.empty());
    }
    // WebVTT: voices, a header with metadata, NOTE / STYLE blocks, cue ids, settings, short times, inline word times.
    const auto vtt = parseTranscript("WEBVTT - Buzzcast\nKind: captions\n\nNOTE a comment\nspanning lines\n\nSTYLE\n::cue { color: red }\n\n"
                                     "intro\n00:00.080 --> 00:00.800 align:start position:10%\n<v Kevin>Hey Jordan.</v>\n\n"
                                     "00:00:01.360 --> 00:00:02.000\n<v.loud Jordan Smith>Hey.\n\n"
                                     "00:00:03.600 --> 00:00:06.400\n<v Kevin><00:00:03.600>I've <00:00:04.240>just <c.x>opening</c> <00:00:05.120>my\ncomputer.\n",
                                     TranscriptFormat::Vtt);
    CHECK(vtt.size() == 3);
    if (vtt.size() == 3) {
        CHECK(vtt[0].startMs == 80 && vtt[0].endMs == 800 && vtt[0].speaker == "Kevin" && vtt[0].text == "Hey Jordan.");
        CHECK(vtt[1].speaker == "Jordan Smith" && vtt[1].text == "Hey.");
        CHECK(vtt[2].text == "I've just opening my computer.");
        CHECK(vtt[2].words.size() == 3 && vtt[2].words[1].startMs == 4240 && vtt[2].words[1].text == "just opening" &&
              vtt[2].words[2].text == "my computer.");
    }
    // Podcasting 2.0 JSON: word segments grouped into sentences, speaker turns, pauses; whole-phrase segments as they are.
    const auto js = parseTranscript(R"({"version":"1.0.0","segments":[
        {"speaker":"Kevin","startTime":0.08,"endTime":0.32,"body":"Hey"},{"speaker":"Kevin","startTime":0.32,"endTime":0.4,"body":" "},
        {"speaker":"Kevin","startTime":0.4,"endTime":0.8,"body":"Jordan."},{"speaker":"Jordan","startTime":1.36,"endTime":2.0,"body":"Hey."},
        {"speaker":"Kevin","startTime":3.6,"endTime":4.0,"body":"I've"},{"speaker":"Kevin","startTime":4.24,"endTime":4.56,"body":"just"},
        {"speaker":"Kevin","startTime":7.0,"endTime":7.5,"body":"opening"},
        {"speaker":"Kevin","startTime":8.0,"endTime":12.0,"body":"A whole sentence segment &amp; more."},
        {"startTime":"bad","body":"x"},{"speaker":"Kevin","startTime":13.0,"body":"End"}]})",
                                    TranscriptFormat::Json);
    std::printf("        JSON: %zu cues\n", js.size());
    CHECK(js.size() == 6);
    if (js.size() == 6) {
        CHECK(js[0].text == "Hey Jordan." && js[0].startMs == 80 && js[0].endMs == 800 && js[0].words.size() == 2 && js[0].words[1].startMs == 400);
        CHECK(js[1].speaker == "Jordan" && js[1].text == "Hey." && js[1].words.empty());
        CHECK(js[2].text == "I've just" && js[2].startMs == 3600);     // a pause over 1.5 s ends it
        CHECK(js[3].text == "opening" && js[3].startMs == 7000);
        CHECK(js[4].text == "A whole sentence segment & more." && js[4].endMs == 12000);
        CHECK(js[5].text == "End" && js[5].startMs == 13000);
    }
    // HTML (Buzzsprout's): cite / time / p, entities, an h2 heading ignored; and HTML without times (untimed).
    const auto html = parseTranscript(R"(<h2 id="a"><a href="#a">Black Friday</a></h2>
        <cite>Kevin:</cite>
      <time>0:00</time>
      <p>
          Hey   Jordan.
      </p>
        <cite>Jordan</cite>
      <time>1:02:03</time>
      <P>I&#39;ve <b>just</b> &amp; more&nbsp;here.</P>)",
                                      TranscriptFormat::Html);
    CHECK(html.size() == 2);
    if (html.size() == 2) {
        CHECK(html[0].startMs == 0 && html[0].speaker == "Kevin" && html[0].text == "Hey Jordan." && html[0].endMs == 3'723'000);
        CHECK(html[1].startMs == 3'723'000 && html[1].speaker == "Jordan" && html[1].text == "I've just & more here.");
    }
    const auto untimed = parseTranscript("<p>One.</p><p>Two.</p>", TranscriptFormat::Html);
    CHECK(untimed.size() == 2 && untimed[0].startMs == -1);
    const auto text = parseTranscript("First line\r\n\r\n  Second  line \n", TranscriptFormat::Text);
    CHECK(text.size() == 2 && text[1].text == "Second line" && text[1].startMs == -1);
    CHECK(parseTranscript("garbage", TranscriptFormat::Json).empty());
    CHECK(parseTranscript("", TranscriptFormat::Srt).empty());
    CHECK(parseTranscript("<html>404</html>", TranscriptFormat::Vtt).empty());

    // As lyrics: a speaker change starts its line with "Name: "; word times kept when they spell the line; a long timed
    // cue (some transcripts time paragraphs) cut into lines of about 90 characters at sentence ends / between words.
    if (vtt.size() == 3) {
        const auto lyr = transcriptToLyrics(vtt);
        CHECK(lyr.synced && lyr.lines.size() == 3);
        if (lyr.lines.size() == 3) {
            CHECK(lyr.lines[0].text == "Kevin: Hey Jordan." && lyr.lines[0].timeMs == 80);
            CHECK(lyr.lines[1].text == "Jordan Smith: Hey.");
            CHECK(lyr.lines[2].text == "Kevin: I've just opening my computer." && lyr.lines[2].words.size() == 3 &&
                  lyr.lines[2].words[0].text == "Kevin: I've " && lyr.lines[2].words[2].text == "my computer.");
        }
    }
    {
        Cue c;
        c.startMs = 10'000;
        c.endMs = 40'000;
        c.speaker = "Alban";
        c.text = "This one runs long. It keeps going with a second sentence that is quite a bit longer than the first one, "
                 "and then a third clause follows it without any full stop at all until the very end of the paragraph here.";
        Cue next;
        next.startMs = 40'000;
        next.speaker = "Alban";
        next.text = "Short.";
        const auto lyr = transcriptToLyrics({c, next});
        std::printf("        long cue: %zu lines\n", lyr.lines.size());
        CHECK(lyr.lines.size() >= 3 && lyr.lines.back().text == "Short." && lyr.lines.back().timeMs == 40'000);
        bool ordered = true, short_ = true;
        std::string rebuilt;
        for (size_t i = 0; i + 1 < lyr.lines.size(); ++i) {
            if (i > 0 && lyr.lines[i].timeMs <= lyr.lines[i - 1].timeMs) ordered = false;
            if (lyr.lines[i].text.size() > 100) short_ = false;
            rebuilt += (i ? " " : "") + lyr.lines[i].text;
        }
        CHECK(ordered && short_ && lyr.lines[0].timeMs == 10'000 && lyr.lines[lyr.lines.size() - 2].timeMs < 40'000);
        CHECK(rebuilt == "Alban: " + c.text);
        CHECK(lyr.lines[0].text == "Alban: This one runs long.");   // a sentence end past a quarter of the length
        CHECK(lyr.lines.size() >= 2 && lyr.lines[1].timeMs > 10'000 && lyr.lines[1].text.rfind("It keeps going", 0) == 0);
    }
}

static void testExtrasModel() {
    std::printf("feed extras + show settings\n");
    const char* feed = R"(<rss xmlns:podcast="https://podcastindex.org/namespace/1.0"><channel><title>S</title>
      <item><title>E</title><guid>g1</guid><enclosure url="https://x.example/e.mp3" type="audio/mpeg"/>
        <podcast:chapters url="https://x.example/ch.json" type="application/json+chapters"/>
        <podcast:transcript url="https://x.example/t.vtt" type="text/vtt"/>
        <podcast:transcript url="https://x.example/t.srt" type="application/x-subrip" language="EN"/>
        <podcast:transcript url="ftp://x.example/t.json" type="application/json"/>
      </item>
      <item><title>F</title><guid>g2</guid><enclosure url="https://x.example/f.mp3"/>
        <pc:chapters xmlns:pc="https://podcastindex.org/namespace/1.0" url="https://x.example/f.json"/></item></channel></rss>)";
    const auto show = podcast::parseFeed(feed, "https://x.example/feed");
    CHECK(show.episodes.size() == 2);
    if (show.episodes.size() == 2) {
        const auto& e = show.episodes[0].guid == "g1" ? show.episodes[0] : show.episodes[1];
        const auto& f = show.episodes[0].guid == "g1" ? show.episodes[1] : show.episodes[0];
        CHECK(e.chaptersUrl == "https://x.example/ch.json");
        CHECK(e.transcripts.size() == 2 && e.transcripts[0].type == "text/vtt" && e.transcripts[1].language == "en");
        CHECK(f.chaptersUrl == "https://x.example/f.json");   // another prefix for the namespace
        // Kept through the store's JSON.
        const auto back = podcast::episodeFromJson(podcast::toJson(e));
        CHECK(back.chaptersUrl == e.chaptersUrl && back.transcripts == e.transcripts);
    }
    // Per-show speech settings and the saved time.
    const fs::path file = g_dir / "podcasts_prefs.json";
    std::error_code ec;
    fs::remove(file, ec);
    podcast::Store s;
    s.load(file);
    int notified = 0;
    auto owner = std::make_shared<char>();
    s.subscribe(owner, [&] { ++notified; });
    const std::string a = "https://x.example/a", b = "https://x.example/b";
    CHECK(s.showPrefs(a) == podcast::Store::ShowPrefs{});
    s.setShowSpeech(a, 1, -1);
    s.setShowSpeech(a, 1, -1);   // unchanged: no notice
    CHECK(notified == 1 && s.showPrefs(a).trimSilence == 1 && s.showPrefs(a).voiceBoost == -1);
    s.setShowSpeech(b, 0, 1);
    s.addSavedTime(a, 1500);
    s.addSavedTime(a, 2500);
    s.addSavedTime(b, 1000);
    s.addSavedTime("not a url", 1000);
    s.addSavedTime(a, -5);
    CHECK(notified == 2);   // the saved time calls no listener
    CHECK(s.showPrefs(a).savedMs == 4000 && s.totalSavedMs() == 5000 && s.dirty());
    s.setShowSpeech("ftp://x", 1, 1);
    CHECK(s.save());
    podcast::Store r;
    r.load(file);
    CHECK(r.showPrefs(a).trimSilence == 1 && r.showPrefs(a).voiceBoost == -1 && r.showPrefs(a).savedMs == 4000);
    CHECK(r.showPrefs(b).trimSilence == 0 && r.showPrefs(b).voiceBoost == 1 && r.totalSavedMs() == 5000);
    // Back to the general settings with no saved time: the entry goes.
    r.setShowSpeech(b, -1, -1);
    CHECK(r.showPrefs(b).savedMs == 1000);   // the saved time stays
}

int main(int argc, char** argv) {
    st::testenv::utf8Console();
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // progress shows even when piped (and a hang shows where)
    g_dir = st::testenv::exePath().parent_path() / "podcasts_test_tmp";
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    st::testenv::setEnv("SHADETUBE_DATA_DIR", g_dir);
    const bool live = argc > 1 && std::string(argv[1]) == "live";

    testXml();
    testText();
    testDates();
    testFeed();
    testDirectory();
    testModel();
    testStore();
    testSpotifyMatch();
    testChapters();
    testTranscripts();
    testExtrasModel();
    if (live) testLive();

    fs::remove_all(g_dir, ec);
    std::printf(g_failures ? "%d FAILURE(S)\n" : "all podcasts checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
