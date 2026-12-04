// Offline test for matching: YoutubeExplode's TrackMatcher tests (external/YoutubeExplode/tests/MusicTests.cpp, built
// into this program: the ranking fixtures plus Unicode titles in Turkish, German, French, Spanish, Vietnamese, Russian,
// Japanese and Korean), and on top of them MatchService's fallback rules (which candidates resolve() tries when YouTube
// refuses the best one, which of them become the saved match), SoundCloud's pick on titles written without their
// diacritics and, on Linux / macOS, the address-family switches (YouTube's bot check, a stream URL refused in a new
// session too) against a fake YouTube. No network.
//
//   matching_test [name filter]
#include "Test.hpp"

#include "catalog/Models.h"
#include "core/Http.h"
#include "youtube/MatchService.h"
#include "youtube/SoundCloud.h"

#include <YoutubeExplode.hpp>

#include "fixtures/SyntheticPlayer.hpp"   // the vendored library's test player (base.js), for its TV client fallback

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace std::chrono;
namespace yte = YoutubeExplode;
using st::youtube::MatchService;
using st::youtube::PremiumSession;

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

TEST(PremiumSession_learns_an_account_without_Premium) {
    PremiumSession s;
    s.set([](const std::string&) { return PremiumSession::Headers{}; });
    for (int i = 1; i < PremiumSession::kNoPremiumAfter; ++i) CHECK(!s.noteStream(false));
    CHECK(!s.lacksPremium());
    CHECK(s.noteStream(false));   // the 5th in a row: said once
    CHECK(s.lacksPremium());
    CHECK(!s.noteStream(false) && s.lacksPremium());
    CHECK(!s.noteStream(true) && !s.lacksPremium());   // a Premium stream after all
    for (int i = 0; i < 2 * PremiumSession::kNoPremiumAfter; ++i) s.noteStream(false);
    CHECK(!s.lacksPremium());   // once seen, never judged by a run without it
    s.set([](const std::string&) { return PremiumSession::Headers{}; });   // a new session starts over
    s.setKnownPremium();   // ... but songs with a MAX mark say it has Premium
    for (int i = 0; i < 2 * PremiumSession::kNoPremiumAfter; ++i) s.noteStream(false);
    CHECK(!s.lacksPremium());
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

#ifndef _WIN32
// ---- address families (Linux / macOS) ------------------------------------------------------------------------------
// A fake YouTube that answers as a network whose one address family YouTube refuses: the player hands out stream URLs
// bound to the family the request went over (http::youtubeFamily(), Any = IPv6 first as on a dual-stack network), and
// the URL check refuses the URLs of the refused family. The real MatchService sits on top.
namespace {

namespace http = st::http;

class FakeYoutube final : public yte::Http::IHttpClient {
public:
    // The player's answer over `family`: "" = the streams, else the playability reason (a LOGIN_REQUIRED bot check).
    std::function<std::string(http::IpFamily)> refusal = [](http::IpFamily) { return std::string(); };
    bool boundUrls = true;   // false: URLs without ip=
    std::atomic<int> players{0};

    yte::Http::HttpResponse send(const yte::Http::HttpRequest& r, const yte::CancellationToken&) override {
        if (r.url.find("/sw.js_data") != std::string::npos)
            return {200, {}, R"()]}'[[null,null,[[[null,null,null,null,null,null,null,null,null,null,null,null,null,"VISITOR123"]]]]])"};
        // The TV client fallback (after a LOGIN_REQUIRED) reads the player's base.js first.
        if (r.url.find("/iframe_api") != std::string::npos)
            return {200, {}, R"(var scriptUrl = 'https:\/\/www.youtube.com\/s\/player\/abcdef12\/www-widgetapi.vflset\/www-widgetapi.js';)"};
        if (r.url.find("/s/player/abcdef12/player_ias.vflset/en_US/base.js") != std::string::npos) return {200, {}, kSyntheticPlayer};
        if (r.url.find("/youtubei/v1/player") == std::string::npos) return {404, {}, "not found"};
        ++players;
        const http::IpFamily over = http::youtubeFamily() == http::IpFamily::V4 ? http::IpFamily::V4 : http::IpFamily::V6;
        const std::string details =
            R"("videoDetails":{"videoId":"dQw4w9WgXcQ","title":"Test Song","lengthSeconds":"213","channelId":"UCuAXFkgsw1L7xaCfnd5JJOw","author":"Test Artist","shortDescription":"","viewCount":"1","thumbnail":{"thumbnails":[]}})";
        if (const std::string reason = refusal(over); !reason.empty())
            return {200, {}, R"({"playabilityStatus":{"status":"LOGIN_REQUIRED","reason":")" + reason + R"("},)" + details + "}"};
        const std::string ip = !boundUrls ? "" : over == http::IpFamily::V4 ? "&ip=192.0.2.7" : "&ip=2001%3Adb8%3A%3A7";
        const std::string url = "https://rr1.googlevideo.com/videoplayback?itag=251&c=VISIONOS" + ip;
        return {200, {}, R"({"playabilityStatus":{"status":"OK"},)" + details +
                             R"(,"streamingData":{"adaptiveFormats":[{"itag":251,"url":")" + url +
                             R"(","mimeType":"audio/webm; codecs=\"opus\"","bitrate":160000,"contentLength":"3500000","audioSampleRate":"48000","audioChannels":2}]}})"};
    }
};

// Each test starts on Any and leaves it so (also when a CHECK throws).
struct FamilyReset {
    FamilyReset() { http::setYoutubeFamily(http::IpFamily::Any); }
    ~FamilyReset() { http::setYoutubeFamily(http::IpFamily::Any); }
};

std::unique_ptr<MatchService> serviceOver(const std::shared_ptr<FakeYoutube>& youtube, http::IpFamily refusedFamily) {
    auto service = std::make_unique<MatchService>(yte::YoutubeClient(std::static_pointer_cast<yte::Http::IHttpClient>(youtube)));
    service->setAltSource("off", "");
    service->setUrlCheck([refusedFamily](const std::string& url, int64_t) {
        return refusedFamily != http::IpFamily::Any && http::familyOfUrl(url) == refusedFamily ? 403 : 206;
    });
    return service;
}

} // namespace

// #13: the player refuses the manifest with the bot check over IPv6; MatchService asks again over IPv4 and keeps it.
TEST(MatchService_bot_check_switches_the_address_family) {
    FamilyReset reset;
    auto youtube = std::make_shared<FakeYoutube>();
    youtube->refusal = [](http::IpFamily over) {
        return over == http::IpFamily::V6 ? std::string("Sign in to confirm you're not a bot") : std::string();
    };
    auto service = serviceOver(youtube, http::IpFamily::Any);
    const auto s = service->stream("dQw4w9WgXcQ", true, false, false);
    CHECK_EQ(s.source, std::string("youtube"));
    CHECK(http::familyOfUrl(s.url) == http::IpFamily::V4);
    CHECK(http::youtubeFamily() == http::IpFamily::V4);
}

// #23: the manifest comes, but its IPv6-bound URL is refused, in a new session too. MatchService resolves again over
// IPv4 and keeps that family for the session.
TEST(MatchService_refused_url_switches_the_address_family) {
    FamilyReset reset;
    auto youtube = std::make_shared<FakeYoutube>();
    auto service = serviceOver(youtube, http::IpFamily::V6);
    const auto s = service->stream("dQw4w9WgXcQ", true, false, false);
    CHECK_EQ(s.source, std::string("youtube"));
    CHECK(http::familyOfUrl(s.url) == http::IpFamily::V4);
    CHECK(http::youtubeFamily() == http::IpFamily::V4);
    const int resolved = youtube->players;
    CHECK(resolved >= 3);   // the first session, the new one, then over IPv4
    // The next video asks over IPv4 straight away: no refusal, no new session.
    service->stream("dQw4w9WgXcR", true, false, false);
    CHECK_EQ(youtube->players.load(), resolved + 1);
}

// Refused over both families: the family goes back to what it was, and the refusal stands.
TEST(MatchService_refused_over_both_families_goes_back) {
    FamilyReset reset;
    auto youtube = std::make_shared<FakeYoutube>();
    auto service = serviceOver(youtube, http::IpFamily::V6);
    service->setUrlCheck([](const std::string&, int64_t) { return 403; });
    CHECK_THROWS_AS(service->stream("dQw4w9WgXcQ", true, false, false), st::youtube::StreamRefusedError);
    CHECK(http::youtubeFamily() == http::IpFamily::Any);
    CHECK(youtube->players.load() >= 3);   // it was tried over IPv4
}

// A URL bound to no address: nothing to switch, the refusal stands after the new session.
TEST(MatchService_refused_url_without_an_address_keeps_the_family) {
    FamilyReset reset;
    auto youtube = std::make_shared<FakeYoutube>();
    youtube->boundUrls = false;
    auto service = serviceOver(youtube, http::IpFamily::Any);
    service->setUrlCheck([](const std::string&, int64_t) { return 403; });
    CHECK_THROWS_AS(service->stream("dQw4w9WgXcQ", true, false, false), st::youtube::StreamRefusedError);
    CHECK(http::youtubeFamily() == http::IpFamily::Any);
}
#endif
