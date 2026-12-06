#include "Test.hpp"

#include <YoutubeExplode.hpp>

#include <chrono>

using namespace YoutubeExplode;
using namespace std::chrono;

namespace {

Search::VideoSearchResult video(const std::string& id, const std::string& title, const std::string& channel,
                                std::optional<TimeSpan> duration) {
    return Search::VideoSearchResult(Videos::VideoId(id), title, Common::Author("UC1234567890123456789012", channel),
                                     duration, {});
}

std::string bestId(const std::vector<Music::TrackCandidate>& ranked) { return ranked.front().video.id().value(); }

} // namespace

TEST(TrackMatcher_builds_queries_from_catalog_titles) {
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Bohemian Rhapsody - Remastered 2011", {"Queen"}, seconds(355)}),
             std::string("Queen - Bohemian Rhapsody"));
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Uptown Funk (feat. Bruno Mars)", {"Mark Ronson", "Bruno Mars"}, {}}),
             std::string("Mark Ronson - Uptown Funk"));
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Song ft. Someone [Live]", {}, {}}), std::string("Song"));
}

TEST(TrackMatcher_prefers_official_audio_with_matching_duration) {
    Music::TrackMatcher matcher{YoutubeClient()};
    Music::TrackQuery query{"Around the World", {"Daft Punk"}, seconds(429)};
    auto ranked = matcher.rank(query, {
        video("aaaaaaaaaa1", "Daft Punk - Around The World (Official Music Video)", "Daft Punk", seconds(240)),
        video("aaaaaaaaaa2", "Daft Punk - Around the World (Live at Coachella)", "Fan", seconds(431)),
        video("aaaaaaaaaa3", "Daft Punk - Around the World (Official Audio)", "Daft Punk", seconds(430)),
        video("aaaaaaaaaa4", "Around the World 1 Hour Loop", "Loops", hours(1)),
        video("aaaaaaaaaa5", "Around the World (sped up)", "Edits", seconds(300)),
        video("aaaaaaaaaa6", "Daft Punk - Around the World LIVE", "Stream", std::nullopt),
    });
    CHECK_EQ(bestId(ranked), std::string("aaaaaaaaaa3"));
    CHECK(ranked.front().score > 90);
    // Live, loop and sped-up variants all end up far below the correct match.
    for (std::size_t i = 1; i < ranked.size(); ++i)
        CHECK(ranked[i].score < ranked.front().score - 30);
}

TEST(TrackMatcher_topic_channel_and_unicode_titles) {
    Music::TrackMatcher matcher{YoutubeClient()};
    Music::TrackQuery query{"Şımarık", {"Tarkan"}, seconds(234)};
    auto ranked = matcher.rank(query, {
        video("bbbbbbbbbb1", "Tarkan - Şımarık (Remix 2024)", "DJ", seconds(236)),
        video("bbbbbbbbbb2", "Şımarık", "Tarkan - Topic", seconds(235)),
        video("bbbbbbbbbb3", "Tarkan - Kuzu Kuzu", "Tarkan", seconds(234)),
    });
    CHECK_EQ(bestId(ranked), std::string("bbbbbbbbbb2"));
    CHECK_EQ(ranked.back().video.id().value(), std::string("bbbbbbbbbb3"));  // different song
}

TEST(TrackMatcher_keeps_variants_the_catalog_asked_for) {
    Music::TrackMatcher matcher{YoutubeClient()};
    Music::TrackQuery query{"Hotel California - Live on MTV, 1994", {"Eagles"}, seconds(427)};
    auto ranked = matcher.rank(query, {
        video("cccccccccc1", "Eagles - Hotel California (Official Audio)", "Eagles", seconds(391)),
        video("cccccccccc2", "Eagles - Hotel California (Live 1994)", "Eagles", seconds(428)),
    });
    CHECK_EQ(bestId(ranked), std::string("cccccccccc2"));  // "live" is not penalized when requested
}

TEST(TrackMatcher_finds_the_remix_the_catalog_names) {
    // The remix's name goes into the search; "Original Mix", "Remastered" and "feat." don't.
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Summer - R3hab Remix", {"Calvin Harris", "R3hab"}, seconds(200)}),
             std::string("Calvin Harris - Summer R3hab Remix"));
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Titanium (feat. Sia) [Alesso Remix]", {"David Guetta"}, {}}),
             std::string("David Guetta - Titanium Alesso Remix"));
    CHECK_EQ(Music::TrackMatcher::buildQuery({"Opus - Original Mix", {"Eric Prydz"}, {}}), std::string("Eric Prydz - Opus"));

    Music::TrackMatcher matcher{YoutubeClient()};
    const std::vector<Search::VideoSearchResult> results{
        video("rrrrrrrrrr1", "Summer", "Calvin Harris - Topic", seconds(222)),
        video("rrrrrrrrrr2", "Calvin Harris - Summer (Tiësto Remix)", "Calvin Harris", seconds(201)),
        video("rrrrrrrrrr3", "Summer (R3hab Remix)", "Calvin Harris - Topic", seconds(202)),
        video("rrrrrrrrrr4", "Calvin Harris - Summer (Official Video)", "CalvinHarrisVEVO", seconds(200)),
    };
    // The remix, by its remixer: the song itself and the other remix are far behind, even at the same length.
    auto ranked = matcher.rank({"Summer - R3hab Remix", {"Calvin Harris", "R3hab"}, seconds(201)}, results);
    CHECK_EQ(bestId(ranked), std::string("rrrrrrrrrr3"));
    for (std::size_t i = 1; i < ranked.size(); ++i)
        CHECK(ranked[i].score < ranked.front().score - 25);
    // A remix named without its remixer: any remix beats the song itself.
    ranked = matcher.rank({"Summer - Remix", {"Calvin Harris"}, seconds(201)}, results);
    CHECK(bestId(ranked) == "rrrrrrrrrr2" || bestId(ranked) == "rrrrrrrrrr3");
    // The song itself: the remixes stay behind, as before.
    ranked = matcher.rank({"Summer", {"Calvin Harris"}, seconds(222)}, results);
    CHECK_EQ(bestId(ranked), std::string("rrrrrrrrrr1"));
    // "Original Mix" is the song: an upload that doesn't say "mix" is not taken for something else.
    ranked = matcher.rank({"Opus - Original Mix", {"Eric Prydz"}, seconds(543)},
                          {video("oooooooooo1", "Opus", "Eric Prydz - Topic", seconds(543)),
                           video("oooooooooo2", "Eric Prydz - Opus (Four Tet Remix)", "Eric Prydz", seconds(543))});
    CHECK_EQ(bestId(ranked), std::string("oooooooooo1"));

    // A match kept from before: does it fit the remix the catalog asks for?
    const Music::TrackQuery remix{"Summer - R3hab Remix", {"Calvin Harris", "R3hab"}, seconds(201)};
    CHECK(!Music::TrackMatcher::fitsVersion(remix, "Summer", "Calvin Harris - Topic"));
    CHECK(!Music::TrackMatcher::fitsVersion(remix, "Calvin Harris - Summer (Tiësto Remix)", "Calvin Harris"));
    CHECK(Music::TrackMatcher::fitsVersion(remix, "Summer (R3hab Remix)", "Calvin Harris - Topic"));
    CHECK(Music::TrackMatcher::fitsVersion(remix, "Calvin Harris - Summer (Remix)", "R3hab"));   // the remixer's channel
    CHECK(Music::TrackMatcher::fitsVersion({"Summer", {"Calvin Harris"}, {}}, "Summer (Tiësto Remix)", "x"));   // no remix asked
    CHECK(Music::TrackMatcher::fitsVersion({"Opus - Original Mix", {"Eric Prydz"}, {}}, "Opus", "Eric Prydz - Topic"));
}

TEST(TrackMatcher_prefers_the_language_version_the_catalog_names) {
    Music::TrackMatcher matcher{YoutubeClient()};
    const std::vector<Search::VideoSearchResult> results{
        video("llllllllll1", "Saahore Baahubali Full Video Song | Baahubali 2 Telugu", "Lahari Music", seconds(322)),
        video("llllllllll2", "Saahore Baahubali Full Video Song | Baahubali 2 Tamil", "Lahari Music", seconds(322)),
        video("llllllllll3", "Saahore Baahubali Full Video Song | Baahubali 2 Hindi", "Zee Music", seconds(322)),
    };
    // The album names the language: that version wins, the others are far behind.
    auto ranked = matcher.rank({"Saahore Baahubali", {"M. M. Keeravani"}, seconds(322), "Baahubali 2 - The Conclusion (Hindi)"},
                               results);
    CHECK_EQ(bestId(ranked), std::string("llllllllll3"));
    CHECK(ranked[1].score < ranked.front().score - 25);
    // The channel says it too.
    ranked = matcher.rank({"Saahore Baahubali", {"M. M. Keeravani"}, seconds(322), "Baahubali 2 (Tamil)"},
                          {video("mmmmmmmmmm1", "Saahore Baahubali | Baahubali 2", "Lahari Music Telugu", seconds(322)),
                           video("mmmmmmmmmm2", "Saahore Baahubali | Baahubali 2", "Lahari Music Tamil", seconds(322))});
    CHECK_EQ(bestId(ranked), std::string("mmmmmmmmmm2"));
    // No language named by the catalog: the language words change nothing (YouTube's order decides between equals).
    ranked = matcher.rank({"Saahore Baahubali", {"M. M. Keeravani"}, seconds(322), "Baahubali 2 - The Conclusion"}, results);
    CHECK_EQ(bestId(ranked), std::string("llllllllll1"));
    CHECK(ranked.front().score - ranked.back().score < 2);
}

#ifdef _WIN32   // Unicode folding uses Windows' normalization and case mapping; elsewhere only ASCII is folded.

TEST(TrackMatcher_normalize_folds_case_and_diacritics) {
    using Music::TrackMatcher;
    // Turkish: dotted / dotless i in both cases, and the letters with cedilla / breve.
    CHECK_EQ(TrackMatcher::normalize("YALNIZLIK SENFONİSİ"), std::string("yalnizlik senfonisi"));
    CHECK_EQ(TrackMatcher::normalize("Yalnızlık Senfonisi"), std::string("yalnizlik senfonisi"));
    CHECK_EQ(TrackMatcher::normalize("Şımarık"), std::string("simarik"));
    CHECK_EQ(TrackMatcher::normalize("ĞÜŞİÖÇ ğüşıöç"), std::string("gusioc gusioc"));
    // German.
    CHECK_EQ(TrackMatcher::normalize("Straße"), std::string("strasse"));
    CHECK_EQ(TrackMatcher::normalize("STRASSE"), std::string("strasse"));
    CHECK_EQ(TrackMatcher::normalize("MÄDCHEN FÜR ALLES"), std::string("madchen fur alles"));
    // French: accents, ligature, typographic apostrophe and guillemets.
    CHECK_EQ(TrackMatcher::normalize("Ça plane pour moi"), std::string("ca plane pour moi"));
    CHECK_EQ(TrackMatcher::normalize("« Où est passée l’été ? »"), std::string("ou est passee l ete"));
    CHECK_EQ(TrackMatcher::normalize("Cœur"), std::string("coeur"));
    // Spanish: inverted question mark, tilde.
    CHECK_EQ(TrackMatcher::normalize("¿Dónde Están los Ladrones?"), std::string("donde estan los ladrones"));
    CHECK_EQ(TrackMatcher::normalize("NIÑO"), std::string("nino"));
    // Vietnamese: stacked diacritics (horn + tone marks), d with stroke.
    CHECK_EQ(TrackMatcher::normalize("Nơi Này Có Anh"), std::string("noi nay co anh"));
    CHECK_EQ(TrackMatcher::normalize("ĐỪNG LÀM TRÁI TIM ANH ĐAU"), std::string("dung lam trai tim anh dau"));
    // Cyrillic: Unicode lower case; yo as ye.
    CHECK_EQ(TrackMatcher::normalize("ГРУППА КРОВИ"), std::string("группа крови"));
    CHECK_EQ(TrackMatcher::normalize("Ёлка"), std::string("елка"));
    // Full-width letters, dashes and the trade mark sign.
    CHECK_EQ(TrackMatcher::normalize("ＬＯＶＥ – Song™"), std::string("love song"));
    // Scripts whose marks belong to the letters keep them; their punctuation separates words.
    CHECK_EQ(TrackMatcher::normalize("がらくた・米津玄師"), std::string("がらくた 米津玄師"));
    CHECK_EQ(TrackMatcher::normalize("ラーメン「ｶﾞﾗｸﾀ」"), std::string("ラーメン ガラクタ"));   // half-width kana as full-width
    CHECK_EQ(TrackMatcher::normalize("봄날 (Spring Day)"), std::string("봄날 spring day"));
    CHECK_EQ(TrackMatcher::normalize("Daft Punk - Around the World"), std::string("daft punk around the world"));
}

TEST(TrackMatcher_ranks_titles_written_without_diacritics_or_in_capitals) {
    Music::TrackMatcher matcher{YoutubeClient()};
    struct Case {
        Music::TrackQuery query;
        std::string title, channel, otherSong;
    };
    const Case cases[] = {
        {{"Yalnızlık Senfonisi", {"Sezen Aksu"}, seconds(307)}, "SEZEN AKSU - YALNIZLIK SENFONİSİ", "Sezen Aksu",
         "Sezen Aksu - Gülümse"},
        {{"Mädchen", {"Lucilectric"}, seconds(212)}, "Lucilectric - Madchen (Official Audio)", "Lucilectric",
         "Lucilectric - Hey Süßer"},
        {{"Ça plane pour moi", {"Plastic Bertrand"}, seconds(181)}, "PLASTIC BERTRAND - CA PLANE POUR MOI", "Plastic Bertrand",
         "Plastic Bertrand - Sha La La La Lee"},
        {{"¿Dónde Están los Ladrones?", {"Shakira"}, seconds(193)}, "Shakira - Donde Estan Los Ladrones (Audio)", "Shakira",
         "Shakira - Ojos Así"},
        {{"Nơi Này Có Anh", {"Sơn Tùng M-TP"}, seconds(260)}, "Son Tung M-TP - Noi Nay Co Anh", "Sơn Tùng M-TP Official",
         "Sơn Tùng M-TP - Lạc Trôi"},
        {{"Группа крови", {"Кино"}, seconds(286)}, "ГРУППА КРОВИ", "КИНО - Topic", "Кино - Звезда по имени Солнце"},
    };
    for (const auto& c : cases) {
        const auto duration = *c.query.duration;
        auto ranked = matcher.rank(c.query, {
            video("dddddddddd1", c.otherSong, c.channel, duration),
            video("dddddddddd2", c.title, c.channel, duration + seconds(1)),
        });
        CHECK_EQ(bestId(ranked), std::string("dddddddddd2"));
        CHECK(ranked.front().score >= 60);   // a confident match, not only the better of two
        CHECK(ranked.back().score < 40);     // the other song by the same artist is no match
    }
}

#endif
