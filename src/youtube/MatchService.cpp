#include "youtube/MatchService.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Paths.h"
#include "core/Proxy.h"
#include "core/Settings.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <mutex>
#include <format>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <utility>

namespace st::youtube {

namespace yte = YoutubeExplode;
using json = nlohmann::json;

namespace {

std::filesystem::path cacheFile() { return paths::cacheDir() / L"matches.json"; }

yte::Music::TrackQuery toQuery(const catalog::Track& t) {
    yte::Music::TrackQuery q;
    q.title = t.name;
    for (const auto& a : t.artists) q.artists.push_back(a.name);
    if (t.durationMs > 0) q.duration = std::chrono::milliseconds(t.durationMs);
    q.album = t.album.name;
    return q;
}

Match toMatch(const yte::Music::TrackCandidate& c) {
    Match m;
    m.videoId = c.video.id().value();
    m.title = c.video.title();
    m.channel = c.video.author().channelTitle();
    if (c.video.duration())
        m.durationSec = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(*c.video.duration()).count());
    m.score = c.score;
    // Pick a mid-size thumbnail (the picker shows 96x54).
    const auto& thumbs = c.video.thumbnails();
    for (const auto& th : thumbs) {
        if (m.thumbnailUrl.empty() || (th.resolution().width() >= 160 && th.resolution().width() <= 480))
            m.thumbnailUrl = th.url();
    }
    return m;
}

// googlevideo URLs carry `expire=<unix>`; default to 5 h when absent.
std::chrono::system_clock::time_point urlExpiry(const std::string& url) {
    const auto now = std::chrono::system_clock::now();
    auto pos = url.find("expire=");
    if (pos == std::string::npos) return now + std::chrono::hours(5);
    pos += 7;
    long long v = 0;
    while (pos < url.size() && url[pos] >= '0' && url[pos] <= '9') v = v * 10 + (url[pos++] - '0');
    if (v <= 0) return now + std::chrono::hours(5);
    return std::chrono::system_clock::time_point(std::chrono::seconds(v)) - std::chrono::minutes(10);
}

// A re-resolve (bypassCache) this soon after YouTube handed out the same stream is not an expired URL: YouTube's
// stream itself failed in the engine (403 / broken n-parameter...), so the backup source is asked first.
constexpr auto kFreshStream = std::chrono::minutes(15);
// Instance proxies keep googlevideo's `expire`, but an instance may restart sooner: hold their URLs an hour at most.
constexpr auto kAltStreamTtl = std::chrono::hours(1);
// A YouTube 429 is about the whole service: with a backup source, YouTube is left alone for this long.
constexpr auto kYoutubeLimitedFor = std::chrono::minutes(3);

bool isRateLimit(const std::exception& e) {
    return dynamic_cast<const yte::Exceptions::RequestLimitExceededException*>(&e) != nullptr;
}

// The backup source's search items as YoutubeExplode's search results (at most `max` of them), for TrackMatcher's ranking.
void appendAltResults(std::vector<yte::Search::VideoSearchResult>& results, const std::vector<st::youtube::alt::SearchItem>& items,
                      size_t max) {
    size_t added = 0;
    for (const auto& it : items) {
        if (added++ >= max) break;
        std::optional<yte::TimeSpan> duration;
        if (it.durationSec > 0) duration = std::chrono::seconds(it.durationSec);
        results.emplace_back(yte::Videos::VideoId(it.videoId), it.title, yte::Common::Author(it.channelId, it.channel),
                             duration, yte::Common::Thumbnail::getDefaultSet(it.videoId));
    }
}

#ifndef _WIN32
// YouTube's bot check ("Sign in to confirm you're not a bot"): it is per address (core/Http.h, IpFamily).
bool botCheck(const std::exception& e) {
    std::string what = e.what();
    std::transform(what.begin(), what.end(), what.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return what.find("not a bot") != std::string::npos;
}
#endif

// The stream manifest of `videoId`. Linux / macOS: when YouTube's bot check refuses it, the other address families are
// tried once each (IPv4, then IPv6); the first that plays is kept for the rest of the session, else the family goes
// back and the first error stands. One switch at a time: a request refused meanwhile retries on the switched family.
// Not with a named proxy (it decides the route). Windows (WinHTTP) has no per-request family.
yte::Videos::Streams::StreamManifest manifestOverFamilies(yte::YoutubeClient& client, const std::string& videoId,
                                                          const yte::CancellationToken& ct) {
#ifdef _WIN32
    return client.videos().streams().getManifest(videoId, ct);
#else
    const http::IpFamily before = http::youtubeFamily();
    try {
        return client.videos().streams().getManifest(videoId, ct);
    } catch (const yte::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        if (!botCheck(e) || proxy::named()) throw;
        // Held across up to two manifest requests: other requests refused the same way meanwhile wait for the outcome
        // (a rare event; then they retry on the switched family instead of switching again).
        static std::mutex switching;
        std::lock_guard lock(switching);
        const auto original = std::current_exception();
        if (const http::IpFamily now = http::youtubeFamily(); now != before) {
            try {
                return client.videos().streams().getManifest(videoId, ct);   // another request switched meanwhile
            } catch (const yte::Exceptions::OperationCanceledException&) {
                throw;
            } catch (const std::exception&) {
                std::rethrow_exception(original);
            }
        }
        for (const http::IpFamily other : {http::IpFamily::V4, http::IpFamily::V6}) {
            if (other == before) continue;
            http::setYoutubeFamily(other);
            try {
                auto manifest = client.videos().streams().getManifest(videoId, ct);
                ST_LOG_WARN("youtube", "bot check over {}: {} plays over {}, which YouTube requests use from now on",
                            http::familyName(before), videoId, http::familyName(other));
                return manifest;
            } catch (const yte::Exceptions::OperationCanceledException&) {
                http::setYoutubeFamily(before);
                throw;
            } catch (const std::exception& retry) {
                ST_LOG_INFO("youtube", "{} over {} failed too: {}", videoId, http::familyName(other), retry.what());
            }
        }
        http::setYoutubeFamily(before);
        std::rethrow_exception(original);
    }
#endif
}

#ifndef _WIN32
// A googlevideo URL refused in a new session too: YouTube may refuse the address the URL was handed out to (its ip=),
// not the client or the session (issue #23: one network's IPv6 address, while its IPv4 one plays). Then YouTube
// requests switch to the other address family once, so the next manifest's URLs are bound to it. Kept for the session
// when that one plays (keep(), as the bot-check switch above), else the family goes back when this goes out of scope
// (a refusal there too, an error, a cancel). Not with a named proxy (it decides the route), nor for a URL bound to no
// family.
struct FamilySwitch {
    http::IpFamily refusedOver = http::IpFamily::Any, before = http::IpFamily::Any, to = http::IpFamily::Any;
    bool kept = false;

    FamilySwitch() = default;
    FamilySwitch(const FamilySwitch&) = delete;
    FamilySwitch& operator=(const FamilySwitch&) = delete;
    ~FamilySwitch() {
        if (active() && !kept && http::youtubeFamily() == to) http::setYoutubeFamily(before);
    }
    bool active() const { return to != http::IpFamily::Any; }
    // True when the family was switched (and the URL is worth resolving again); once per switch.
    bool start(const std::string& refusedUrl) {
        const http::IpFamily bound = http::familyOfUrl(refusedUrl);
        if (active() || bound == http::IpFamily::Any || proxy::named()) return false;
        refusedOver = bound;
        before = http::youtubeFamily();
        to = bound == http::IpFamily::V4 ? http::IpFamily::V6 : http::IpFamily::V4;
        http::setYoutubeFamily(to);   // (another request may have switched to it already: the same)
        return true;
    }
    // The stream of `videoId` plays: the switch stays, logged on one line.
    void keep(std::string_view what, const std::string& videoId) {
        if (!active()) return;
        kept = true;
        ST_LOG_WARN("youtube", "the {} URLs of {} were refused over {}, also in a new session: {} plays over {}, which YouTube "
                    "requests use from now on", what, videoId, http::familyName(refusedOver), videoId, http::familyName(to));
    }
};
#endif

// A new YouTube session at most this often: a refused URL from a session this young is not the session's fault.
constexpr auto kSessionMinAge = std::chrono::seconds(20);
// SoundCloud's signed CDN URLs are short-lived.
constexpr auto kSoundCloudTtl = std::chrono::minutes(30);

// googlevideo URLs name the innertube client they were issued to: `&c=VISIONOS`.
std::string clientOf(const std::string& url) {
    auto p = url.find("&c=");
    if (p == std::string::npos) p = url.find("?c=");
    if (p == std::string::npos) return "?";
    p += 3;
    return url.substr(p, url.find('&', p) - p);
}

// The client of the signed-in manifest (Maksimum); the anonymous clients are never it.
bool signedInUrl(const std::string& url) { return clientOf(url) == "WEB_REMIX"; }

bool refused(int status) { return status == 403 || status == 404 || status == 410; }

// The engine's first request, made here first: 1 KB from the middle of the stream with googlevideo's `range`
// parameter (YouTube's enforcement has been seen refusing the very first request of a URL as well as only the ranges
// past its first MB). 0 = could not tell (network trouble): the engine gets the URL anyway and retries on its own.
int probeYoutubeUrl(const std::string& url, int64_t length, const CT& ct) {
    const int64_t at = length > 8192 ? length / 2 : 0;
    http::Limits limits;
    limits.maxBytes = 64 * 1024;
    limits.timeout = std::chrono::seconds(6);
    try {
        return http::getLimited(std::format("{}{}range={}-{}", url, url.find('?') == std::string::npos ? "?" : "&", at, at + 1023), limits, ct)
            .statusCode;
    } catch (const yte::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        ST_LOG_WARN("youtube", "stream URL check failed ({}): handing it to the engine anyway", e.what());
        return 0;
    }
}

} // namespace

MatchService::MatchService(yte::YoutubeClient client) : client_(std::move(client)) {
    load();
    const auto& s = Settings::get();
    alt_.setHealthFile(paths::cacheDir() / L"altsource-health.json");
    setAltSource(s.altSource, s.altSourceInstance);
    soundCloudOn_ = s.altSoundCloud;
    if (const char* force = std::getenv("SHADETUBE_FORCE_ALT"); force && force[0] == '1') {
        forceAlt_ = true;
        ST_LOG_WARN("youtube", "SHADETUBE_FORCE_ALT: YoutubeExplode is bypassed while a backup source is set");
    }
}

void MatchService::setAltSource(const std::string& kind, const std::string& instance) {
    alt_.configure(alt::parseKind(kind), instance);   // bumps the generation: walks in flight stop
    // Streams served through a backup server must not outlive the choice (a replay would still go through it).
    std::lock_guard lock(mutex_);
    std::erase_if(streams_, [](const auto& kv) { return kv.second.source != "youtube"; });
}

bool MatchService::youtubeLimited() const {
    return std::chrono::steady_clock::now().time_since_epoch().count() < youtubeLimitedUntil_.load();
}

void MatchService::noteYoutubeLimited() {
    const auto now = std::chrono::steady_clock::now();
    if (youtubeLimitedUntil_.exchange((now + kYoutubeLimitedFor).time_since_epoch().count()) < now.time_since_epoch().count())
        ST_LOG_WARN("youtube", "YouTube rate limit (429){}", alt_.enabled() ? ": only the backup source is asked for 3 minutes" : "");
}

MatchService::~MatchService() { flush(); }

void MatchService::load() {
    // A damaged file is set aside (.corrupt) and the previous copy (.old) loaded (core/SafeFile).
    const auto loaded = safefile::readJson(cacheFile());
    if (!loaded) return;
    const json& j = *loaded;
    std::lock_guard lock(mutex_);
    for (auto& [id, v] : j.items()) {
        if (!v.is_object()) continue;
        Match m;
        m.videoId = v.value("v", "");
        m.title = v.value("t", "");
        m.channel = v.value("c", "");
        m.durationSec = v.value("d", 0);
        m.score = v.value("s", 0.0);
        m.manual = v.value("m", false);
        m.thumbnailUrl = v.value("th", "");
        m.premiumChecked = v.value("pc", int64_t{0});
        if (!m.videoId.empty()) matches_.emplace(id, std::move(m));
    }
    ST_LOG_INFO("youtube", "match cache: {} entries", matches_.size());
}

void MatchService::flush() {
    json j = json::object();
    uint64_t ticket = 0;   // an older snapshot never lands over a newer one
    {
        std::lock_guard lock(mutex_);
        if (!dirty_) return;
        dirty_ = false;
        ticket = safefile::ticket();
        for (const auto& [id, m] : matches_) {
            j[id] = {{"v", m.videoId}, {"t", m.title}, {"c", m.channel}, {"d", m.durationSec},
                     {"s", m.score},   {"m", m.manual}, {"th", m.thumbnailUrl}};
            if (m.premiumChecked > 0) j[id]["pc"] = m.premiumChecked;
        }
    }
    if (!safefile::write(cacheFile(), j.dump(-1, ' ', false, json::error_handler_t::replace), {.ticket = ticket}))
        ST_LOG_WARN("youtube", "match cache not saved");
}

std::optional<Match> MatchService::cachedMatch(const std::string& trackId) const {
    std::lock_guard lock(mutex_);
    if (auto it = sessionPins_.find(trackId); it != sessionPins_.end()) return it->second;
    if (auto it = matches_.find(trackId); it != matches_.end()) return it->second;
    return std::nullopt;
}

void MatchService::pinForSession(const std::string& trackId, Match match) {
    match.manual = false;
    if (match.score <= 0) match.score = 100;
    std::lock_guard lock(mutex_);
    sessionPins_[trackId] = std::move(match);
}

void MatchService::clearSessionPins() {
    std::lock_guard lock(mutex_);
    sessionPins_.clear();
}

void MatchService::pin(const std::string& trackId, Match match) {
    match.manual = true;
    match.score = 100;
    std::lock_guard lock(mutex_);
    sessionPins_.erase(trackId);   // the user's own pick wins
    matches_[trackId] = std::move(match);
    dirty_ = true;
}

bool MatchService::keptMatchStale(const catalog::Track& track) const {
    std::lock_guard lock(mutex_);
    if (track.id.empty() || sessionPins_.contains(track.id) || versionChecked_.contains(track.id)) return false;
    const auto it = matches_.find(track.id);
    return it != matches_.end() && !it->second.manual && !it->second.title.empty() &&
           !yte::Music::TrackMatcher::fitsVersion(toQuery(track), it->second.title, it->second.channel);
}

void MatchService::forgetStream(const std::string& videoId) {
    std::lock_guard lock(mutex_);
    std::erase_if(streams_, [&](const auto& kv) { return kv.first.starts_with(videoId + "|"); });   // keys: "<id>|w|m" + "l|h"
}

StreamInfo MatchService::stream(const std::string& videoId, bool allowWebm, bool lowQuality, bool bypassCache,
                                const CT& ct) {
    PremiumSession::resetThreadFallback();   // what this request's signed-in manifest does (premiumAvailable)
    const std::string key = videoId + (allowWebm ? "|w" : "|m") + (lowQuality ? "l" : "h")
                            + (premiumActive() && !lowQuality ? std::format("p{}", premium_->generation()) : std::string());
    const auto now = std::chrono::system_clock::now();
    const bool altOn = alt_.enabled();
    bool youtubeFailed = false;
    std::chrono::system_clock::time_point failedFetched{};
    {
        std::lock_guard lock(mutex_);
        if (auto it = streams_.find(key); it != streams_.end()) {
            // A backup server's stream only while the backup source is on (setAltSource also purges them).
            const bool usable = it->second.source == "youtube" || altOn;
            if (!bypassCache && usable && it->second.expires > now) return it->second;
            youtubeFailed = bypassCache && it->second.source == "youtube" && now - it->second.fetched < kFreshStream;
            failedFetched = it->second.fetched;
        }
    }
    // A fresh YouTube URL that failed in the engine: most likely this session's URLs are refused. A new session first;
    // when the URL already came from a brand-new one, the backup goes first (YouTube is asked again after it).
    const bool renewed = youtubeFailed && renewYoutubeSession(failedFetched, "a fresh stream of " + videoId + " failed in the engine");

    StreamInfo info;
    uint64_t altGeneration = 0;   // the backup configuration a backup stream was fetched under
    if (altOn && (forceAlt_ || youtubeLimited())) {
        info = altStream(videoId, allowWebm, lowQuality, ct, altGeneration);   // test switch / YouTube rate-limited us
    } else if (altOn && youtubeFailed && !renewed) {
        ST_LOG_WARN("youtube", "YouTube stream for {} failed during playback: asking the backup servers first", videoId);
        try {
            info = altStream(videoId, allowWebm, lowQuality, ct, altGeneration);
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& e) {
            ST_LOG_WARN("youtube", "{} fallback for {} failed ({}): back to YouTube", alt_.label(), videoId, e.what());
            info = youtubeStream(videoId, allowWebm, lowQuality, ct);
        }
    } else {
        try {
            info = youtubeStream(videoId, allowWebm, lowQuality, ct);
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const yte::Exceptions::VideoRequiresPurchaseException&) {
            throw;   // paid content: no instance plays it either
        } catch (const std::exception& e) {
            // Includes VideoUnavailableException: YouTube's bot check ("Sign in to confirm you're not a bot") reaches us
            // as "not available" for every video, which is exactly when the backup is needed.
            if (isRateLimit(e)) noteYoutubeLimited();
            if (!alt_.enabled()) throw;
            ST_LOG_WARN("youtube", "YouTube stream for {} failed ({}): trying {}", videoId, e.what(), alt_.label());
            const auto original = std::current_exception();
            try {
                info = altStream(videoId, allowWebm, lowQuality, ct, altGeneration);
            } catch (const yte::Exceptions::OperationCanceledException&) {
                throw;
            } catch (const std::exception& altError) {
                ST_LOG_WARN("youtube", "{} fallback for {} failed: {}", alt_.label(), videoId, altError.what());
                std::rethrow_exception(original);   // callers react to YouTube's error type (unplayable -> next candidate)
            }
        }
    }

    std::lock_guard lock(mutex_);
    // Turned off / changed while the backup was fetching: that server must not be used any more, not even now. (The
    // purge in setAltSource runs after the generation bump, so a stale entry can't be stored behind its back either.)
    if (info.source != "youtube" && alt_.generation() != altGeneration) throw alt::AltSourceError("backup source changed");
    if (streams_.size() > 256) streams_.clear();   // bounded; entries are tiny and cheap to refetch
    // Maksimum: an anonymous answer standing in for a signed-in one that failed is not kept under Max's key (the next
    // request asks signed in again).
    if (!(premiumActive() && PremiumSession::threadFellBack())) streams_[key] = info;
    // A signed-in answer: whether the account gets Premium audio at all (PremiumSession::lacksPremium).
    if (premiumActive() && !lowQuality && !PremiumSession::threadFellBack() && info.source == "youtube" &&
        premium_->noteStream(isPremiumItag(info.itag)))
        ST_LOG_INFO("youtube", "Max: {} signed-in manifests in a row without Premium audio: this account doesn't seem to "
                               "have YouTube Premium, other candidates aren't asked in this session",
                    PremiumSession::kNoPremiumAfter);
    return info;
}

StreamInfo MatchService::altStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct,
                                   uint64_t& generation) {
    const alt::Served served = alt_.stream(videoId, allowWebm, lowQuality, ct);
    generation = served.generation;
    const auto now = std::chrono::system_clock::now();
    StreamInfo info;
    info.url = served.stream.url;
    info.contentLength = served.stream.contentLength;
    info.mimeType = served.stream.mimeType;
    info.codec = served.stream.codec;
    info.bitrateKbps = served.stream.bitrate / 1000;
    info.itag = served.stream.itag;
    info.expires = std::min(urlExpiry(info.url), now + kAltStreamTtl);
    info.source = std::string(alt::kindName(served.kind)) + " " + alt::hostOf(served.instance);
    info.fetched = now;
    ST_LOG_INFO("youtube", "stream {} served by {}: {} {} {} kbps, itag {}{}", videoId, info.source, info.mimeType, info.codec,
                info.bitrateKbps, info.itag, served.stream.muxed ? " (muxed)" : "");
    return info;
}

bool MatchService::renewYoutubeSession(std::chrono::system_clock::time_point failedAt, const std::string& why) {
    std::lock_guard lock(sessionMutex_);
    const auto now = std::chrono::system_clock::now();
    if (sessionStarted_ > failedAt) return true;             // another request already started a newer one
    if (now - sessionStarted_ < kSessionMinAge) return false;   // the failed URL is from a session this young
    client_.resetSession();
    sessionStarted_ = now;
    ST_LOG_WARN("youtube", "{}: new YouTube session (fresh visitor data and cookies)", why);
    return true;
}

bool MatchService::signedInRefused(const std::string& url, const std::string& why) {
    if (!premium_ || !signedInUrl(url)) return false;
    ST_LOG_WARN("youtube", "Max: {}: asked again without the session", why);
    if (premium_->noteUrlRefused())
        ST_LOG_WARN("youtube", "Max: YouTube refused {} signed-in stream URLs in a row (an account without YouTube Premium?): "
                               "the session isn't used for {} minutes",
                    PremiumSession::kPauseAfterRefusals, PremiumSession::kRefusalPause.count());
    return true;
}

void MatchService::notePlays(const std::string& url, int status) {
    if (premium_ && status > 0 && signedInUrl(url)) premium_->noteUrlPlayed();   // 0: could not tell
}

StreamInfo MatchService::youtubeStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct,
                                       const std::string* smallestOf) {
    std::optional<PremiumSession::Anonymous> anonymous;   // set once the signed-in URL was refused
    bool renewed = false;                                 // a new YouTube session is tried once
#ifndef _WIN32
    FamilySwitch family;
#endif
    for (;;) {
        StreamInfo info = pickYoutubeStream(videoId, allowWebm, lowQuality, ct, smallestOf);
        const int status = urlCheck_ ? urlCheck_(info.url, info.contentLength) : probeYoutubeUrl(info.url, info.contentLength, ct);
        if (!refused(status)) {
#ifndef _WIN32
            family.keep("stream", videoId);
#endif
            notePlays(info.url, status);
            ST_LOG_INFO("youtube", "stream {} served by youtube ({}): {} {} {} kbps, itag {}, loudness {}", videoId, clientOf(info.url),
                        info.mimeType, info.codec, info.bitrateKbps, info.itag,
                        info.loudnessDb ? std::format("{:+.1f} dB", *info.loudnessDb) : std::string("unknown"));
            return info;
        }
        const std::string why = std::format("YouTube refused the stream URL of {} (HTTP {}, itag {}, client {})", videoId, status,
                                            info.itag, clientOf(info.url));
        // A new session or address family doesn't change the account: the anonymous clients first.
        if (!anonymous && signedInRefused(info.url, why)) {
            anonymous.emplace();
            continue;
        }
        if (!std::exchange(renewed, true) && renewYoutubeSession(info.fetched, why)) continue;
#ifndef _WIN32
        if (family.start(info.url)) continue;
        if (family.active()) {
            ST_LOG_WARN("youtube", "{}, also in a new session and over {}", why, http::familyName(family.to));
            throw StreamRefusedError(why);
        }
#endif
        ST_LOG_WARN("youtube", "{}, also in a new session", why);
        throw StreamRefusedError(why);
    }
}

StreamInfo MatchService::pickYoutubeStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct,
                                           const std::string* smallestOf) {
    const auto started = std::chrono::system_clock::now();   // the session this manifest belongs to was current then
    const auto manifest = manifestOverFamilies(client_, videoId, ct);
    std::shared_ptr<const yte::Videos::Streams::IAudioStreamInfo> best;

    auto audioOnly = manifest.getAudioOnlyStreams();
    // Drop non-default dubbed tracks: only keep default-language (or unknown) audio.
    std::erase_if(audioOnly, [](const auto& s) { return s->isAudioLanguageDefault().value_or(true) == false; });
    // "Stable volume" (DRC) variants squash the dynamics: music plays the original whenever there is one.
    if (std::any_of(audioOnly.begin(), audioOnly.end(), [](const auto& s) { return !s->isDrc(); }))
        std::erase_if(audioOnly, [](const auto& s) { return s->isDrc(); });
    auto consider = [&](const auto& s) {
        const bool webm = s->container().name() == "webm";
        if (webm && !allowWebm) return;
        if (lowQuality && s->bitrate().kiloBitsPerSecond() > 140) return;
        if (!best || s->bitrate() > best->bitrate()) best = s;
    };
    if (smallestOf) {   // a soundtrack to analyse (video mode's alignment): the smallest in that codec, else any
        for (const auto& s : audioOnly) {
            const bool webm = s->container().name() == "webm";
            if (webm && !allowWebm) continue;
            const bool same = s->audioCodec() == *smallestOf;
            const bool bestSame = best && best->audioCodec() == *smallestOf;
            if (!best || (same && !bestSame) || (same == bestSame && s->bitrate() < best->bitrate())) best = s;
        }
    } else {
        for (const auto& s : audioOnly) consider(s);
    }
    if (!best && lowQuality)  // nothing under the cap: take the smallest mp4
        for (const auto& s : audioOnly)
            if (s->container().name() == "mp4" && (!best || s->bitrate() < best->bitrate())) best = s;
    if (!best) {  // no audio-only stream at all: muxed mp4 (itag 18) still plays as audio
        for (const auto& s : manifest.getMuxedStreams())
            if (s->container().name() == "mp4" && (!best || s->bitrate() < best->bitrate())) best = s;
    }
    if (!best) throw NoMatchError("No playable audio stream for video " + videoId);

    StreamInfo info;
    info.url = best->url();
    info.contentLength = best->size().bytes();
    info.mimeType = best->container().name() == "webm" ? "audio/webm" : "audio/mp4";
    info.codec = best->audioCodec();
    info.bitrateKbps = static_cast<int>(best->bitrate().bitsPerSecond() / 1000);
    info.itag = best->itag();
    info.loudnessDb = best->loudnessDb();
    info.expires = urlExpiry(info.url);
    info.source = "youtube";
    info.fetched = started;
    return info;
}

VideoStreamInfo MatchService::videoStream(const std::string& videoId, int maxRows, const VideoDecoders& decoders,
                                          double durationSec, bool bypassCache, const CT& ct) {
    const std::string key = std::format("{}|{}|{}{}", videoId, maxRows, decoders.vp9 ? "v" : "", decoders.av1 ? "a" : "");
    std::chrono::system_clock::time_point failedFetched{};
    bool failedFresh = false;
    {
        std::lock_guard lock(mutex_);
        if (auto it = videoStreams_.find(key); it != videoStreams_.end()) {
            if (!bypassCache && it->second.expires > std::chrono::system_clock::now()) return it->second;
            failedFresh = bypassCache && std::chrono::system_clock::now() - it->second.fetched < kFreshStream;
            failedFetched = it->second.fetched;
        }
    }
    // A fresh URL that failed in the decoder: this session's URLs are likely refused (as for the audio).
    if (failedFresh) renewYoutubeSession(failedFetched, "a fresh video stream of " + videoId + " failed");
#ifndef _WIN32
    FamilySwitch family;
#endif
    std::optional<PremiumSession::Anonymous> anonymous;   // as youtubeStream()
    bool renewed = false;
    for (;;) {
        const auto started = std::chrono::system_clock::now();
        const auto manifest = manifestOverFamilies(client_, videoId, ct);
        std::vector<VideoCandidate> candidates;
        std::vector<std::shared_ptr<const yte::Videos::Streams::IVideoStreamInfo>> sources;
        for (const auto& s : manifest.getVideoStreams()) {
            VideoCandidate c;
            c.itag = s->itag();
            c.container = s->container().name();
            c.codec = s->videoCodec();
            c.width = s->videoResolution().width();
            c.height = s->videoResolution().height();
            c.fps = s->videoQuality().framerate();
            c.bitrate = s->bitrate().bitsPerSecond();
            c.contentLength = s->size().bytes();
            c.muxed = std::dynamic_pointer_cast<const yte::Videos::Streams::MuxedStreamInfo>(s) != nullptr;
            c.upscaled = s->isVideoUpscaled();
            candidates.push_back(std::move(c));
            sources.push_back(s);
        }
        const auto pick = pickVideoStream(candidates, maxRows, decoders);
        if (!pick) throw NoMatchError("No playable video stream for " + videoId);
        const auto& src = *sources[static_cast<size_t>(std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) {
                                                            return c.itag == pick->itag;
                                                        }) - candidates.begin())];
        VideoStreamInfo info;
        info.url = src.url();
        info.contentLength = pick->contentLength;
        info.mimeType = pick->container == "webm" ? "video/webm" : "video/mp4";
        info.codec = pick->codec;
        info.width = pick->width;
        info.height = pick->height;
        info.fps = pick->fps;
        info.itag = pick->itag;
        info.bitrateKbps = static_cast<int>(pick->bitrate / 1000);
        info.muxed = pick->muxed;
        info.staticImage = looksStatic(*pick, durationSec);
        info.expires = urlExpiry(info.url);
        info.fetched = started;
        const int status = urlCheck_ ? urlCheck_(info.url, info.contentLength) : probeYoutubeUrl(info.url, info.contentLength, ct);
        if (!refused(status)) {
#ifndef _WIN32
            family.keep("video stream", videoId);
#endif
            notePlays(info.url, status);
            ST_LOG_INFO("youtube", "video stream {}: itag {} {} {}x{}@{} {} kbps (average {} kbps){}", videoId, info.itag,
                        info.codec, info.width, info.height, info.fps, info.bitrateKbps, averageKbps(*pick, durationSec),
                        info.staticImage ? ", a still picture" : "");
            std::lock_guard lock(mutex_);
            if (videoStreams_.size() > 64) videoStreams_.clear();
            videoStreams_[key] = info;
            return info;
        }
        const std::string why = std::format("YouTube refused the video stream URL of {} (HTTP {}, itag {})", videoId, status, info.itag);
        if (!anonymous && signedInRefused(info.url, why)) {
            anonymous.emplace();
            continue;
        }
        if (!std::exchange(renewed, true) && renewYoutubeSession(info.fetched, why)) continue;
#ifndef _WIN32
        if (family.start(info.url)) continue;
        if (family.active()) {
            ST_LOG_WARN("youtube", "{}, also in a new session and over {}", why, http::familyName(family.to));
            throw StreamRefusedError(why);
        }
#endif
        ST_LOG_WARN("youtube", "{}, also in a new session", why);
        throw StreamRefusedError(why);
    }
}

StreamInfo MatchService::soundtrackStream(const std::string& videoId, const std::string& codec, bool allowWebm, const CT& ct) {
    return youtubeStream(videoId, allowWebm, false, ct, &codec);
}

Resolved MatchService::resolveForPlayback(const catalog::Track& track, bool allowWebm, bool lowQuality, bool refresh, const CT& ct) {
    Resolved r;
    try {
        const auto cached = refresh ? cachedMatch(track.id) : std::nullopt;
        r = cached ? Resolved{*cached, stream(cached->videoId, allowWebm, lowQuality, true, ct)} : resolve(track, allowWebm, lowQuality, ct);
        if (!lowQuality) r = preferPremium(track, std::move(r), allowWebm, ct);   // Maksimum: an official upload with it
    } catch (const yte::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        if (!alt_.enabled() || !soundCloudOn_ || track.durationMs <= 0) throw;
        ST_LOG_WARN("youtube", "\"{}\" has no playable YouTube stream ({}): trying SoundCloud", track.name, e.what());
        const auto original = std::current_exception();
        try {
            r = soundCloud(track, ct);
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& scError) {
            ST_LOG_WARN("soundcloud", "\"{}\": {}", track.name, scError.what());
            std::rethrow_exception(original);
        }
    }
    ST_LOG_INFO("youtube", "\"{}\" plays from {}{}", track.name, r.stream.source,
                r.match.videoId.empty() ? std::string{} : " (video " + r.match.videoId + ")");
    return r;
}

Resolved MatchService::soundCloud(const catalog::Track& track, const CT& ct) {
    const yte::Music::TrackMatcher ranker(client_);
    const auto served = soundCloud_.find(track, ranker, ct);
    const auto now = std::chrono::system_clock::now();
    Resolved r;
    r.match.title = served.track.title;
    r.match.channel = served.track.user;
    r.match.durationSec = served.track.durationMs / 1000;
    r.stream.url = served.stream.url;
    r.stream.contentLength = served.stream.contentLength;
    r.stream.mimeType = served.stream.mimeType;
    r.stream.codec = served.stream.codec;
    r.stream.bitrateKbps = served.stream.bitrate / 1000;
    r.stream.expires = now + kSoundCloudTtl;
    r.stream.source = "soundcloud";
    r.stream.fetched = now;
    ST_LOG_INFO("soundcloud", "\"{}\" served by soundcloud: \"{}\" by {} ({}), mp3 {} kbps, this play only", track.name,
                served.track.title, served.track.user, served.track.permalink, r.stream.bitrateKbps);
    return r;
}

Resolved MatchService::resolve(const catalog::Track& track, bool allowWebm, bool lowQuality, const CT& ct) {
    // A track that already knows its video (manual pick stored in the library, a YouTube Music song) skips matching. A
    // "yt:<videoId>" track is that video even when a copy of it lost Track::videoId (e.g. rebuilt from the history).
    std::string pinned = track.videoId;
    if (pinned.empty() && track.id.size() == 14 && track.id.rfind("yt:", 0) == 0) pinned = track.id.substr(3);
    if (!pinned.empty() && !cachedMatch(track.id)) {
        Match m;
        m.videoId = pinned;
        m.title = track.name;
        m.score = 100;
        m.manual = true;
        return {m, stream(pinned, allowWebm, lowQuality, false, ct)};
    }
    // A kept match that isn't the remix the track names: look for the remix once (this run). Found: it replaces the
    // kept one. Not found, or no network: the kept one plays as before.
    if (keptMatchStale(track)) {
        {
            std::lock_guard lock(mutex_);
            versionChecked_.insert(track.id);
        }
        try {
            const yte::Music::TrackMatcherOptions options;
            const auto query = toQuery(track);
            if (const auto found = find(query, options, ct);
                found && found->best.score >= options.minimumScore &&
                yte::Music::TrackMatcher::fitsVersion(query, found->best.video.title(), found->best.video.author().channelTitle())) {
                Match m = toMatch(found->best);
                ST_LOG_INFO("youtube", "\"{}\": the kept video isn't the remix it names; now {} ({:.0f})", track.name, m.videoId, m.score);
                std::lock_guard lock(mutex_);
                if (auto it = matches_.find(track.id); it != matches_.end() && !it->second.manual) {
                    it->second = std::move(m);
                    dirty_ = true;
                }
            } else {
                ST_LOG_INFO("youtube", "\"{}\": the kept video isn't the remix it names, and no remix was found; kept", track.name);
            }
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& e) {
            ST_LOG_WARN("youtube", "\"{}\": looking for its remix failed ({}); the kept video plays", track.name, e.what());
        }
    }
    std::string failedId;              // the cached video that just failed: not tried again as a candidate
    std::exception_ptr cachedError;
    // An earlier attempt failed for a reason that may pass (rate limit, network, an instance refusing that video):
    // whatever plays now is a stand-in for this play only, the persisted match is left alone.
    bool transient = false;
    if (auto cached = cachedMatch(track.id)) {
        try {
            return {*cached, stream(cached->videoId, allowWebm, lowQuality, false, ct)};
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const yte::Exceptions::VideoUnplayableException& e) {
            // Removed / region-locked since we cached it: re-match (unless pinned). The entry is only replaced once
            // another candidate plays: YouTube's bot check calls every video unavailable and must not wipe the cache.
            ST_LOG_WARN("youtube", "cached video {} unplayable: {}", cached->videoId, e.what());
            if (cached->manual) throw;
            failedId = cached->videoId;
            cachedError = std::current_exception();
        } catch (const std::exception& e) {
            // Neither YouTube nor the backup source plays it right now. Instances are often blocked per video, so
            // look for another upload for this play.
            if (!alt_.enabled() || cached->manual) throw;
            ST_LOG_WARN("youtube", "cached video {} failed ({}): trying other candidates", cached->videoId, e.what());
            failedId = cached->videoId;
            cachedError = std::current_exception();
            transient = true;
        }
    }

    const yte::Music::TrackMatcherOptions options;   // the matcher's defaults (minimum score 40)
    const auto found = find(toQuery(track), options, ct);
    // Try the best candidate, then the next ones that still match if YouTube refuses to play them.
    const auto order = found ? playOrder(*found, failedId, options.minimumScore) : std::vector<const yte::Music::TrackCandidate*>{};
    if (order.empty()) {
        if (cachedError) std::rethrow_exception(cachedError);
        throw NoMatchError("No YouTube match for \"" + track.name + "\"");
    }

    bool earlierFailure = !failedId.empty();
    for (const auto* candidate : order) {
        ct.throwIfCancellationRequested();
        Match m = toMatch(*candidate);
        try {
            auto s = stream(m.videoId, allowWebm, lowQuality, false, ct);
            // Persist only a match found without doubt (keepsMatch): a weaker candidate standing in for a refused
            // better one plays, but is saved only when it is a confident match itself.
            const bool persist = keepsMatch(transient, earlierFailure, s.source == "youtube", candidate != &found->best, m.score);
            if (persist && !track.id.empty()) {
                std::lock_guard lock(mutex_);
                matches_[track.id] = m;
                dirty_ = true;
            }
            ST_LOG_INFO("youtube", "matched \"{}\" -> {} ({:.0f}) via {}{}", track.name, m.videoId, m.score, s.source,
                        persist ? "" : ", this play only");
            return {std::move(m), std::move(s)};
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const yte::Exceptions::RequestLimitExceededException&) {
            if (!alt_.enabled()) throw;   // retrying other candidates would only make it worse
            // stream() opened the rate-limit window: the next candidates only ask the backup source.
            transient = earlierFailure = true;
        } catch (const yte::Exceptions::VideoUnplayableException& e) {
            ST_LOG_WARN("youtube", "candidate {} unplayable: {}", m.videoId, e.what());
            earlierFailure = true;
        } catch (const std::exception& e) {
            if (!alt_.enabled()) throw;   // with a backup source, failures can be specific to one video
            ST_LOG_WARN("youtube", "candidate {} failed: {}", m.videoId, e.what());
            transient = earlierFailure = true;
        }
    }
    throw NoMatchError("No playable YouTube match for \"" + track.name + "\"");
}

std::optional<Match> MatchService::findMatch(const catalog::Track& track, const CT& ct) {
    {
        // The kept match only: a listen-together guest's pin (sessionPins_) is the host's video for this session.
        std::lock_guard lock(mutex_);
        if (const auto it = matches_.find(track.id); it != matches_.end()) return it->second;
    }
    // As resolve(): a track that knows its video, and a "yt:<videoId>" track even when a copy lost Track::videoId.
    std::string own = track.videoId;
    if (own.empty() && track.id.size() == 14 && track.id.rfind("yt:", 0) == 0) own = track.id.substr(3);
    if (!own.empty()) {
        Match m;
        m.videoId = own;
        m.title = track.name;
        m.score = 100;
        m.manual = true;
        return m;
    }
    const yte::Music::TrackMatcherOptions options;   // the matcher's defaults (minimum score 40), as resolve()
    const auto found = find(toQuery(track), options, ct);
    if (!found || found->best.score < options.minimumScore) return std::nullopt;
    Match m = toMatch(found->best);
    if (!track.id.empty()) {
        std::lock_guard lock(mutex_);
        if (const auto it = matches_.find(track.id); it != matches_.end()) return it->second;   // matched meanwhile
        matches_[track.id] = m;
        dirty_ = true;
    }
    ST_LOG_INFO("youtube", "matched \"{}\" -> {} ({:.0f}) without a stream", track.name, m.videoId, m.score);
    return m;
}

std::optional<MatchService::PremiumAnswer> MatchService::premiumAvailable(const catalog::Track& track, bool allowWebm,
                                                                          const CT& ct) {
    if (!premiumActive()) return std::nullopt;
    PremiumSession::resetThreadFallback();
    const Resolved r = preferPremium(track, resolve(track, allowWebm, false, ct), allowWebm, ct);
    if (PremiumSession::threadFellBack() || r.stream.source != "youtube") return std::nullopt;
    return PremiumAnswer{isPremiumItag(r.stream.itag), r.match.videoId};
}

std::optional<bool> MatchService::premiumOfVideo(const std::string& videoId, bool allowWebm, const CT& ct) {
    if (!premiumActive() || videoId.empty()) return std::nullopt;
    const StreamInfo s = stream(videoId, allowWebm, false, false, ct);
    if (PremiumSession::threadFellBack() || s.source != "youtube") return std::nullopt;
    return isPremiumItag(s.itag);
}

bool MatchService::premiumSearchDue(const Match& m) const {
    if (!premiumActive() || m.manual || m.videoId.empty()) return false;
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return now - m.premiumChecked >= kPremiumRecheckDays * 86400;
}

Resolved MatchService::preferPremium(const catalog::Track& track, Resolved r, bool allowWebm, const CT& ct) {
    if (track.id.empty() || r.stream.source != "youtube" || isPremiumItag(r.stream.itag) || PremiumSession::threadFellBack() ||
        (premium_ && premium_->lacksPremium()) || !premiumSearchDue(r.match))
        return r;
    try {
        const yte::Music::TrackMatcherOptions options;
        const auto found = find(toQuery(track), options, ct);
        int asked = 0;
        if (found)
            for (const auto* candidate : playOrder(*found, r.match.videoId, kConfidentScore)) {
                if (asked++ >= kPremiumCandidates) break;
                Match m = toMatch(*candidate);
                try {
                    auto s = stream(m.videoId, allowWebm, false, false, ct);
                    if (PremiumSession::threadFellBack()) return r;   // the session failed: nothing learnt
                    if (s.source != "youtube" || !isPremiumItag(s.itag)) continue;
                    ST_LOG_INFO("youtube", "Max: \"{}\" -> {} ({:.0f}, {}) has Premium audio, {} ({}) has not: matched to it",
                                track.name, m.videoId, m.score, m.channel, r.match.videoId, r.match.channel);
                    std::lock_guard lock(mutex_);
                    matches_[track.id] = m;
                    dirty_ = true;
                    return {std::move(m), std::move(s)};
                } catch (const yte::Exceptions::OperationCanceledException&) {
                    throw;
                } catch (const yte::Exceptions::RequestLimitExceededException&) {
                    throw;
                } catch (const std::exception& e) {
                    ST_LOG_INFO("youtube", "Max: candidate {} for \"{}\" not asked: {}", m.videoId, track.name, e.what());
                }
            }
    } catch (const yte::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const yte::Exceptions::RequestLimitExceededException&) {
        throw;
    } catch (const std::exception& e) {
        ST_LOG_WARN("youtube", "Max: other candidates of \"{}\" not searched: {}", track.name, e.what());
        return r;   // tried again next time
    }
    // None of them has it: not searched again for a while.
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    r.match.premiumChecked = now;
    std::lock_guard lock(mutex_);
    if (auto it = matches_.find(track.id); it != matches_.end() && it->second.videoId == r.match.videoId) {
        it->second.premiumChecked = now;
        dirty_ = true;
    }
    ST_LOG_INFO("youtube", "Max: \"{}\" has no Premium audio on {} nor its other candidates", track.name, r.match.videoId);
    return r;
}

std::vector<const yte::Music::TrackCandidate*> MatchService::playOrder(const yte::Music::TrackMatch& found,
                                                                       const std::string& skipId, double minimumScore,
                                                                       size_t max) {
    std::vector<const yte::Music::TrackCandidate*> order;
    auto add = [&](const yte::Music::TrackCandidate& c) {
        if (order.size() < max && c.score >= minimumScore && c.video.id().value() != skipId) order.push_back(&c);
    };
    add(found.best);
    for (const auto& other : found.alternatives) add(other);
    return order;
}

std::vector<Match> MatchService::candidates(const catalog::Track& track, const CT& ct) {
    yte::Music::TrackMatcherOptions options;
    options.maxSearchResults = 20;
    options.minimumScore = -1000;  // show everything, ranked
    std::vector<Match> out;
    if (const auto found = find(toQuery(track), options, ct)) {
        out.push_back(toMatch(found->best));
        for (const auto& other : found->alternatives) out.push_back(toMatch(other));
    }
    // Keep the current (possibly manual) match visible at the top.
    if (auto current = cachedMatch(track.id)) {
        std::erase_if(out, [&](const Match& m) { return m.videoId == current->videoId; });
        out.insert(out.begin(), *current);
    }
    return out;
}

std::vector<Match> MatchService::searchCandidates(const catalog::Track& track, const std::string& text, size_t max,
                                                  const CT& ct) {
    std::vector<yte::Search::VideoSearchResult> results;
    auto viaAlt = [&] { appendAltResults(results, alt_.search(text, false, ct), max); };
    if (alt_.enabled() && (forceAlt_ || youtubeLimited())) {
        viaAlt();
    } else {
        try {
            results = client_.search().getVideos(text, max, ct);
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& e) {
            if (isRateLimit(e)) noteYoutubeLimited();
            if (!alt_.enabled()) throw;
            ST_LOG_WARN("youtube", "YouTube search failed ({}): searching via {}", e.what(), alt_.label());
            viaAlt();
        }
    }
    // Scored like the candidates; listed in the search's order (rank() sorts by score and drops repeats).
    const auto ranked = yte::Music::TrackMatcher(client_, {}).rank(toQuery(track), results);
    std::vector<Match> out;
    for (const auto& r : results)
        for (const auto& c : ranked)
            if (c.video.id().value() == r.id().value()) {
                if (std::none_of(out.begin(), out.end(), [&](const Match& m) { return m.videoId == r.id().value(); }))
                    out.push_back(toMatch(c));
                break;
            }
    return out;
}

Match MatchService::videoCandidate(const catalog::Track& track, const std::string& videoId, const CT& ct) {
    const auto video = client_.videos().get(yte::Videos::VideoId(videoId), ct);
    const std::vector<yte::Search::VideoSearchResult> one{
        {video.id(), video.title(), video.author(), video.duration(), video.thumbnails()}};
    const auto ranked = yte::Music::TrackMatcher(client_, {}).rank(toQuery(track), one);
    return toMatch(ranked.at(0));
}

std::optional<yte::Music::TrackMatch> MatchService::find(const yte::Music::TrackQuery& query,
                                                         const yte::Music::TrackMatcherOptions& options, const CT& ct) {
    if (alt_.enabled() && (forceAlt_ || youtubeLimited())) return altFind(query, options, ct);
    try {
        return yte::Music::TrackMatcher(client_, options).find(query, ct);
    } catch (const yte::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        if (isRateLimit(e)) noteYoutubeLimited();
        if (!alt_.enabled()) throw;
        ST_LOG_WARN("youtube", "YouTube search failed ({}): searching via {}", e.what(), alt_.label());
        const auto original = std::current_exception();
        try {
            return altFind(query, options, ct);
        } catch (const yte::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& altError) {
            ST_LOG_WARN("youtube", "{} search failed too: {}", alt_.label(), altError.what());
            std::rethrow_exception(original);
        }
    }
}

// The backup source's search results, ranked by TrackMatcher's own scorer (title / artist / duration / channel /
// unwanted variants). First the same video search as TrackMatcher::find (so both paths agree on matches); without a
// confident match, Piped's YouTube Music catalog ("music_songs") or, on Invidious, TrackMatcher's second phrasing.
std::optional<yte::Music::TrackMatch> MatchService::altFind(const yte::Music::TrackQuery& query,
                                                            const yte::Music::TrackMatcherOptions& options, const CT& ct) {
    const yte::Music::TrackMatcher ranker(client_, options);
    std::vector<yte::Search::VideoSearchResult> results;
    auto add = [&](const std::vector<alt::SearchItem>& items) { appendAltResults(results, items, options.maxSearchResults); };
    const std::string first = yte::Music::TrackMatcher::buildQuery(query);
    add(alt_.search(first, false, ct));
    auto ranked = ranker.rank(query, results);
    if (options.enableFallbackSearch && (ranked.empty() || ranked.front().score < options.minimumScore)) {
        const bool piped = alt_.kind() == alt::Kind::Piped;
        std::string second = query.title;
        for (const auto& artist : query.artists) second += " " + artist;
        try {
            add(alt_.search(piped ? first : second + " audio", piped, ct));
            ranked = ranker.rank(query, results);
        } catch (const alt::AltSourceError& e) {
            ST_LOG_WARN("youtube", "{} second search failed: {}", alt_.label(), e.what());
        }
    }
    if (ranked.empty() || ranked.front().score < options.minimumScore) return std::nullopt;
    ST_LOG_INFO("youtube", "{} search: {} candidate(s), best {} ({:.0f})", alt_.label(), ranked.size(),
                ranked.front().video.id().value(), ranked.front().score);
    yte::Music::TrackMatch match{std::move(ranked.front()), {}};
    match.alternatives.assign(std::make_move_iterator(ranked.begin() + 1), std::make_move_iterator(ranked.end()));
    return match;
}

} // namespace st::youtube
