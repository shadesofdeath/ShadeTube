// Offline test for matching: YoutubeExplode's TrackMatcher tests (external/YoutubeExplode/tests/MusicTests.cpp, built
// into this program: the ranking fixtures plus Unicode titles in Turkish, German, French, Spanish, Vietnamese, Russian,
// Japanese and Korean), and on top of them MatchService's fallback rules (which candidates resolve() tries when YouTube
// refuses the best one, which of them become the saved match) and SoundCloud's pick on titles written without their
// diacritics. No network.
//
//   matching_test [name filter]
#include "Test.hpp"

#include "catalog/Models.h"
#include "youtube/MatchService.h"
#include "youtube/SoundCloud.h"

#include <YoutubeExplode.hpp>

#include <chrono>
#include <string>
#include <vector>

using namespace std::chrono;
namespace yte = YoutubeExplode;
using st::youtube::MatchService;

namespace {

yte::Music::TrackCandidate candidate(const std::string& id, double score) {
    yte::Music::TrackCandidate c{yte::Search::VideoSearchResult(yte::Videos::VideoId(id), "title", yte::Common::Author("", "channel"),
                                                                std::optional<yte::TimeSpan>(seconds(200)), {}),
                                 score, {}};
    return c;
}

std::vector<std::string> ids(const std::vector<const yte::Music::TrackCandidate*>& order) {
    std::vector<std::string> out;
    for (const auto* c : order) out.push_back(c->video.id().value());
    return out;
}

std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v) s += (s.empty() ? "" : ",") + x;
    return s;
}

st::catalog::Track track(const std::string& artist, const std::string& title, int durationMs) {
    st::catalog::Track t;
    t.id = "test:" + title;
    t.name = title;
    t.artists.push_back({"", artist});
    t.durationMs = durationMs;
    return t;
}

st::youtube::soundcloud::Candidate upload(int64_t id, const std::string& title, const std::string& user, int durationMs) {
    st::youtube::soundcloud::Candidate c;
    c.id = id;
    c.title = title;
    c.user = user;
    c.durationMs = durationMs;
    c.policy = "ALLOW";
    c.progressiveUrl = "https://api-v2.soundcloud.com/media/" + std::to_string(id) + "/x/stream/progressive";
    return c;
}

} // namespace

// The ranking keeps every search result as an alternative, other songs and karaoke included (often below zero):
// resolve() only falls back to those that still score as a match (TrackMatcherOptions::minimumScore).
TEST(MatchService_tries_only_alternatives_that_still_match) {
    yte::Music::TrackMatch found{candidate("aaaaaaaaaa1", 88), {}};
    found.alternatives = {candidate("aaaaaaaaaa2", 71), candidate("aaaaaaaaaa3", 52), candidate("aaaaaaaaaa4", 39.5),
                          candidate("aaaaaaaaaa5", 12), candidate("aaaaaaaaaa6", -35)};
    const double minimum = yte::Music::TrackMatcherOptions{}.minimumScore;
    CHECK_EQ(joined(ids(MatchService::playOrder(found, "", minimum))), std::string("aaaaaaaaaa1,aaaaaaaaaa2,aaaaaaaaaa3"));
    // The cached video that just failed is not tried again.
    CHECK_EQ(joined(ids(MatchService::playOrder(found, "aaaaaaaaaa1", minimum))), std::string("aaaaaaaaaa2,aaaaaaaaaa3"));
    CHECK_EQ(joined(ids(MatchService::playOrder(found, "aaaaaaaaaa2", minimum, 2))), std::string("aaaaaaaaaa1,aaaaaaaaaa3"));
    // Nothing left that matches: resolve() reports no match instead of playing another song.
    yte::Music::TrackMatch lone{candidate("bbbbbbbbbb1", 45), {candidate("bbbbbbbbbb2", 20), candidate("bbbbbbbbbb3", -10)}};
    CHECK(MatchService::playOrder(lone, "bbbbbbbbbb1", minimum).empty());
    CHECK_EQ(MatchService::playOrder(found, "", minimum, 4).size(), std::size_t(3));
}

TEST(MatchService_saves_a_fallback_only_when_it_is_a_confident_match) {
    // The best candidate, played by YouTube: saved (also a weak best: the ranking found nothing better).
    CHECK(MatchService::keepsMatch(false, false, true, false, 45));
    // A fallback after YouTube refused the best one: saved only as a confident match.
    CHECK(MatchService::keepsMatch(false, true, true, true, MatchService::kConfidentScore));
    CHECK(MatchService::keepsMatch(false, true, true, true, 82));
    CHECK(!MatchService::keepsMatch(false, true, true, true, 59));
    CHECK(!MatchService::keepsMatch(false, true, true, true, 41));
    // The existing rules: nothing is saved after a failure that may pass, nor a backup-served stand-in.
    CHECK(!MatchService::keepsMatch(true, true, true, false, 95));
    CHECK(!MatchService::keepsMatch(false, true, false, false, 95));
    CHECK(MatchService::keepsMatch(false, false, false, false, 95));   // the backup source served the best directly
}

// SoundCloud stand-ins: the same folding when the ranking and the "names more than the song" check compare words.
TEST(SoundCloud_picks_uploads_written_without_diacritics) {
    const yte::Music::TrackMatcher ranker{yte::YoutubeClient()};
    namespace sc = st::youtube::soundcloud;
    const std::vector<sc::Candidate> uploads = {
        upload(1, "Sezen Aksu - Gülümse", "Sezen Aksu", 307000),
        upload(2, "SEZEN AKSU - YALNIZLIK SENFONİSİ", "Sezen Aksu", 307400),
    };
    const auto* best = sc::pick(uploads, track("Sezen Aksu", "Yalnızlık Senfonisi", 307000), ranker);
    CHECK(best && best->id == 2);
    const std::vector<sc::Candidate> german = {upload(3, "Die Ärzte - SCHREI NACH LIEBE", "die arzte", 248000)};
    best = sc::pick(german, track("Die Ärzte", "Schrei nach Liebe", 248500), ranker);
    CHECK(best && best->id == 3);
    // Still one song only: a medley names more than it.
    const std::vector<sc::Candidate> medley = {
        upload(4, "Sezen Aksu - Yalnızlık Senfonisi / Gülümse / Kaçın Kurası / Firuze", "Sezen Aksu", 307000)};
    CHECK(sc::pick(medley, track("Sezen Aksu", "Yalnızlık Senfonisi", 307000), ranker) == nullptr);
}
