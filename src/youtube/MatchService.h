#pragma once
// Catalog track -> YouTube video -> playable audio stream.
//
// Layers (fastest first):
//   1. stream cache   videoId -> StreamInfo, in memory, until the googlevideo URL's `expire` - 10 min
//   2. match cache    trackId -> Match, persistent (cache/matches.json); manual picks are pinned forever
//   3. TrackMatcher   YouTube search + ranking (YoutubeExplode::Music), ~1 request
// A cached match costs a single getManifest() request on the next play, plus a 1 KB range request: the chosen stream
// URL is tried before it is handed to the engine. YouTube refuses the URLs of a whole session now and then (HTTP 403;
// seen on 2026-10-06 for every stream of one run while a restart played fine); a refused URL starts a new YouTube
// session (fresh visitor data and cookies) and resolves once more, and so does a URL that fails in the engine shortly
// after it was handed out. Only then the backup sources are asked.
//
// Backup source (Settings::altSource, off by default): when YoutubeExplode cannot deliver a stream or a search, the
// Piped / Invidious instances (youtube/AltSource; the chosen kind first, then the other, by remembered health) are
// asked instead; their search results are ranked by the same TrackMatcher scorer. When none plays the song either,
// resolveForPlayback() looks for it on SoundCloud (youtube/SoundCloud, Settings::altSoundCloud): a full-length upload
// with the track's duration, played for this time only. StreamInfo::source tells which one served a stream and is
// logged for every track. A YouTube 429 leaves YouTube alone for 3 minutes while the backup is on. Turning the backup
// off / changing it drops every stream it served. A stand-in found after a failure that may pass is played but not
// persisted as the track's match. When YouTube refuses the best candidate, only the others that still score as a match
// are tried, and one becomes the saved match only when it is a confident match (playOrder, keepsMatch).
//
// Blocking and thread-safe: call from worker threads.
#include "catalog/Models.h"
#include "youtube/AltSource.h"
#include "youtube/PremiumSession.h"
#include "youtube/SoundCloud.h"
#include "youtube/VideoStreams.h"

#include <YoutubeExplode/Common/Cancellation.hpp>
#include <YoutubeExplode/Music/TrackMatcher.hpp>
#include <YoutubeExplode/YoutubeClient.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace st::youtube {

using CT = YoutubeExplode::CancellationToken;

struct Match {
    std::string videoId;
    std::string title;
    std::string channel;
    int durationSec = 0;
    double score = 0;          // TrackMatcher score (0..100); 100 for manual picks
    bool manual = false;       // pinned by the user via "Yanlış eşleşme?"
    std::string thumbnailUrl;
    // Maksimum: when the other candidates were last searched for a Premium stream because this video has none (unix
    // seconds; 0 = never). MatchService looks again after kPremiumRecheckDays.
    int64_t premiumChecked = 0;
};

struct StreamInfo {
    std::string url;
    int64_t contentLength = 0;
    std::string mimeType;      // "audio/mp4" | "audio/webm"
    std::string codec;         // "mp4a.40.2" | "opus"
    int bitrateKbps = 0;
    int itag = 0;
    std::optional<double> loudnessDb;   // YouTube's loudness of the stream vs. its -14 LUFS reference (dB); none = unknown
    std::chrono::system_clock::time_point expires{};
    std::string source;        // "youtube" | "piped <host>" | "invidious <host>" | "soundcloud"
    std::chrono::system_clock::time_point fetched{};
};

struct Resolved {
    Match match;
    StreamInfo stream;
};

// Video mode (app/VideoMode): the picture stream of a video, picked by youtube/VideoStreams.
struct VideoStreamInfo {
    std::string url;
    int64_t contentLength = 0;
    std::string mimeType;      // "video/mp4" | "video/webm"
    std::string codec;         // "avc1.4d401f", "vp9", ...
    int width = 0, height = 0, fps = 0, itag = 0, bitrateKbps = 0;
    bool muxed = false;        // itag 18: audio + video (only the video is decoded)
    bool staticImage = false;  // looksStatic(): one still picture (an Art Track, a lyric / audio upload)
    std::chrono::system_clock::time_point expires{};
    std::chrono::system_clock::time_point fetched{};
};

struct NoMatchError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// YouTube handed out a stream URL and then refused it (HTTP 403 / 404 / 410), also after a new session.
struct StreamRefusedError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class MatchService {
public:
    // Reads the backup source from Settings (construct on the UI thread) and SHADETUBE_FORCE_ALT.
    explicit MatchService(YoutubeExplode::YoutubeClient client);
    ~MatchService();

    // allowWebm: pick Opus/WebM when it has the best bitrate (only when the engine can decode it).
    // lowQuality: cap to <= 128 kbps AAC (data saver).
    Resolved resolve(const catalog::Track& track, bool allowWebm, bool lowQuality, const CT& ct = {});

    // The player's resolve: like resolve(), and with refresh the cached match's stream is fetched anew (its URL failed
    // in the engine). When nothing plays and the backup source is on, a SoundCloud stand-in (Match::videoId empty).
    Resolved resolveForPlayback(const catalog::Track& track, bool allowWebm, bool lowQuality, bool refresh, const CT& ct = {});

    // Stream for an explicit video (manual pick / re-resolve after URL expiry).
    StreamInfo stream(const std::string& videoId, bool allowWebm, bool lowQuality, bool bypassCache, const CT& ct = {});

    // Video mode: the picture stream of `videoId` up to `maxRows` (480 / 720 / 1080), tried like an audio URL (a
    // refused one starts a new YouTube session once). `durationSec` (the video's length) tells a still picture apart.
    // Cached until the URL expires; bypassCache after the URL failed. YouTube only (the backup servers are not asked).
    // Throws NoMatchError when the video has no picture stream this machine decodes.
    VideoStreamInfo videoStream(const std::string& videoId, int maxRows, const VideoDecoders& decoders, double durationSec,
                                bool bypassCache, const CT& ct = {});

    // Video mode's official video (app/OfficialVideo): the smallest audio-only stream of `videoId` in `codec` ("opus",
    // "mp4a.40.2": the codec of the stream the engine plays, so both soundtracks carry the same decoder delay), else the
    // smallest of any codec (Opus / WebM only with allowWebm). Its sound is aligned with the song's. YouTube only, tried
    // like an audio URL; not cached (the decision it serves is).
    StreamInfo soundtrackStream(const std::string& videoId, const std::string& codec, bool allowWebm, const CT& ct = {});

    // Candidates for the "wrong match?" picker (best first; includes the current match).
    std::vector<Match> candidates(const catalog::Track& track, const CT& ct = {});
    // The picker's own search: YouTube's video results for the text the user typed (the backup source's when YouTube
    // can't be asked, as in find()), at most `max`, in the search's order (the words typed say what is wanted, not the
    // ranking) but scored against the track like the candidates. A video given by its id: that video alone.
    std::vector<Match> searchCandidates(const catalog::Track& track, const std::string& text, size_t max = 20,
                                        const CT& ct = {});
    Match videoCandidate(const catalog::Track& track, const std::string& videoId, const CT& ct = {});

    // The track's video without fetching a stream (the YouTube Music sync, app/YtmSync): the kept or pinned match (not a
    // listen-together pin), else the track's own video (a YouTube Music song, a "yt:" link), else the matcher's best
    // result that still scores as a match, which is kept as the track's match like a played one (its first play checks
    // the stream and re-matches an unplayable video, as with any cached match). nullopt: no match. Throws on network
    // errors and cancellation.
    std::optional<Match> findMatch(const catalog::Track& track, const CT& ct = {});

    void pin(const std::string& trackId, Match match);
    // A kept match that isn't the remix its track names ("Summer - R3hab Remix" playing the song itself or another
    // remix: TrackMatcher::fitsVersion), kept before the matcher knew remixes. Not the user's pick, not a listen-together
    // pin, and once per run: resolve() looks for the remix then and keeps it when it finds one. Player and the
    // downloads skip the song cache for such a track meanwhile.
    bool keptMatchStale(const catalog::Track& track) const;
    // Listen together (app/Together): a guest plays exactly the host's video for a track. Kept in memory for this
    // session only (never in matches.json) and asked before the persisted match; not `manual`, so a video this
    // machine can't play (region lock) still falls back to a search. clearSessionPins() when the session ends.
    void pinForSession(const std::string& trackId, Match match);
    void clearSessionPins();
    std::optional<Match> cachedMatch(const std::string& trackId) const;
    void forgetStream(const std::string& videoId);

    // Persist the match cache if it changed (called by App on a debounce and at exit).
    void flush();

    YoutubeExplode::YoutubeClient& client() { return client_; }

    // Backup source: Settings::altSource ("off" | "piped" | "invidious") + altSourceInstance ("" = built-in list).
    // Any thread; the Settings page calls it on change. Cached streams served by a backup server are dropped.
    void setAltSource(const std::string& kind, const std::string& instance);
    // Max quality (youtube/PremiumSession): while it is active, manifests are asked with the signed-in session and
    // streams are cached apart from the anonymous ones. App owns the session object (the client's options call it).
    void setPremium(std::shared_ptr<PremiumSession> premium) { premium_ = std::move(premium); }
    // False too while the session is paused (YouTube refuses its stream URLs): then Max is asked and cached as High is.
    bool premiumActive() const { return premium_ && premium_->active() && !premium_->paused(); }
    // Maksimum's check (app/MaxCheck): whether `track` has YouTube Premium's audio, asked like a play (resolve(): the
    // match is kept, the stream cached for a play soon after; no audio is fetched). nullopt when it cannot tell: Max is
    // not active, the signed-in manifest fell back to the anonymous one, a backup server answered. Throws like resolve().
    struct PremiumAnswer {
        bool has = false;
        std::string videoId;   // the video the song is matched to now (the one with Premium's audio when `has`)
    };
    std::optional<PremiumAnswer> premiumAvailable(const catalog::Track& track, bool allowWebm, const CT& ct = {});
    // Maksimum: a song whose video has no Premium stream gets its other good candidates searched for one (an official
    // upload instead of a lyric video or a re-upload), at most every kPremiumRecheckDays per match (Match::premiumChecked).
    // True when that search is due for `m` (Maksimum active, not a manual pick). Any thread.
    bool premiumSearchDue(const Match& m) const;
    // Maksimum: whether the video `videoId` has Premium's audio, asked with the signed-in session (the "Yanlış eşleşme?"
    // dialog marks its candidates; the stream is cached for a play soon after). nullopt when it cannot tell.
    std::optional<bool> premiumOfVideo(const std::string& videoId, bool allowWebm, const CT& ct = {});
    static constexpr int64_t kPremiumRecheckDays = 30;
    static constexpr int kPremiumCandidates = 2;   // the other candidates asked (a confident score each)
    const PremiumSession* premium() const { return premium_.get(); }
    void setSoundCloud(bool on) { soundCloudOn_ = on; }   // Settings::altSoundCloud (only with the backup source on)
    alt::AltSource& altSource() { return alt_; }
    // Test switch (also env SHADETUBE_FORCE_ALT=1): skip YoutubeExplode entirely while a backup source is set, so the
    // fallback path runs. Off by default.
    void forceAltSource(bool on) { forceAlt_ = on; }
    // Test hook (set before use): replaces the check of a YouTube stream URL; (url, content length) -> HTTP status, 0 =
    // could not tell.
    void setUrlCheck(std::function<int(const std::string&, int64_t)> check) { urlCheck_ = std::move(check); }

    // The candidates resolve() tries in turn when YouTube refuses to play one (region lock, removed, age gate): the best,
    // then the alternatives that are still a match (score >= `minimumScore`; the ranking puts other songs, covers and
    // karaoke below it, often below zero), never `skipId`, at most `max`.
    static std::vector<const YoutubeExplode::Music::TrackCandidate*> playOrder(const YoutubeExplode::Music::TrackMatch& found,
                                                                                 const std::string& skipId, double minimumScore,
                                                                                 size_t max = 4);
    // A candidate that plays in place of a refused better one becomes the track's saved match only from this score up
    // (a confident match: title, artist and length agree); below it, it plays this time only and the next play matches
    // again.
    static constexpr double kConfidentScore = 60;
    // Whether the candidate resolve() plays becomes the track's saved match: not after a failure that may pass
    // (`transient`), not a backup-served stream standing in for a video YouTube refused (while YouTube is blocked it
    // refuses everything), and a `fallback` (not the ranking's best) only as a confident match.
    static bool keepsMatch(bool transient, bool earlierFailure, bool servedByYoutube, bool fallback, double score) {
        return !transient && !(earlierFailure && !servedByYoutube) && (!fallback || score >= kConfidentScore);
    }

private:
    void load();
    // smallestOf (soundtrackStream): the lowest bit rate in that codec (else any) instead of the best stream.
    StreamInfo youtubeStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct,
                             const std::string* smallestOf = nullptr);
    // Maksimum: `r` has no Premium stream: tries the other confident candidates for one (preferPremium above); the
    // one that has it becomes the song's match. Otherwise `r`, its match marked as checked.
    Resolved preferPremium(const catalog::Track& track, Resolved r, bool allowWebm, const CT& ct);
    StreamInfo pickYoutubeStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct,
                                 const std::string* smallestOf = nullptr);
    // Starts a new YouTube session unless one started after `failedAt` (that one is new enough) or in the last 20 s.
    // True when the session is newer than `failedAt`, i.e. resolving again is worth it.
    bool renewYoutubeSession(std::chrono::system_clock::time_point failedAt, const std::string& why);
    // A stream URL of the signed-in manifest (Maksimum) was refused / plays: noted in the session. signedInRefused()
    // is false for any other URL; true = resolve the video again without the session (PremiumSession::Anonymous).
    bool signedInRefused(const std::string& url, const std::string& why);
    void notePlays(const std::string& url, int status);
    Resolved soundCloud(const catalog::Track& track, const CT& ct);
    // `generation`: the AltSource configuration the stream was fetched under.
    StreamInfo altStream(const std::string& videoId, bool allowWebm, bool lowQuality, const CT& ct, uint64_t& generation);
    bool youtubeLimited() const;   // a 429 was seen in the last few minutes
    void noteYoutubeLimited();
    // TrackMatcher::find with the backup source's search as the fallback (same ranking).
    std::optional<YoutubeExplode::Music::TrackMatch> find(const YoutubeExplode::Music::TrackQuery& query,
                                                          const YoutubeExplode::Music::TrackMatcherOptions& options,
                                                          const CT& ct);
    std::optional<YoutubeExplode::Music::TrackMatch> altFind(const YoutubeExplode::Music::TrackQuery& query,
                                                             const YoutubeExplode::Music::TrackMatcherOptions& options,
                                                             const CT& ct);
    YoutubeExplode::YoutubeClient client_;
    alt::AltSource alt_;
    soundcloud::SoundCloud soundCloud_;
    std::atomic<bool> soundCloudOn_{true};
    std::atomic<bool> forceAlt_{false};
    std::shared_ptr<PremiumSession> premium_;
    std::function<int(const std::string&, int64_t)> urlCheck_;
    std::mutex sessionMutex_;
    std::chrono::system_clock::time_point sessionStarted_{};   // last renewYoutubeSession (epoch = the first session)
    std::atomic<std::chrono::steady_clock::rep> youtubeLimitedUntil_{0};
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Match> matches_;
    std::unordered_map<std::string, Match> sessionPins_;   // pinForSession(): asked first, never persisted
    std::unordered_set<std::string> versionChecked_;       // keptMatchStale() tracks matched again this run
    std::unordered_map<std::string, StreamInfo> streams_;
    std::unordered_map<std::string, VideoStreamInfo> videoStreams_;   // "<id>|<rows>"
    bool dirty_ = false;
};

} // namespace st::youtube
