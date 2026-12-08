#pragma once
// The YouTube Music sync (issue #21): ShadeTube's library kept in step with the user's YouTube Music account, one way,
// with the sign-in of the listening history (app/YtmHistory). Off by default; what syncs is picked in Ayarlar ›
// Bağlantılar › YouTube Music (app/YtmSyncUi.cpp):
//   - Beğenilen Şarkılar -> the account's likes (Liked music);
//   - picked playlists -> private YouTube Music playlists that ShadeTube creates and keeps in step.
// Every song goes as its current YouTube match (youtube/MatchService); songs without one are skipped and counted.
//
// Safety, as this writes to the user's account:
//   - Additive: a local ledger records exactly what ShadeTube added (the video of each like, the playlist and the row
//     (setVideoId) of each playlist item). Only those are ever removed or swapped; a like or a row the user made on
//     YouTube Music is never touched. Videos the account had liked already when ShadeTube looked (its Liked music list)
//     are left alone and never become ShadeTube's.
//   - Before the first write, and before any pass that would change more than kConfirmAbove songs, the plan waits for a
//     confirmation (pending(): "142 şarkı beğenilecek, 3 liste oluşturulacak, 7 şarkının eşleşmesi yok").
//   - Removals need a complete picture: a collection whose listing failed, came back empty, or has songs whose match
//     could not be looked up this time removes nothing in that pass. Turning a collection off removes nothing either.
//   - Paced: one write at a time, paceMs (1 s) apart; playlist rows go kBatch to a request. A 401 / "logged out"
//     answer, 403 or 429 stops the queue (stop()); network errors are tried twice more, then stop too; any answer that
//     is not what was expected stops it as well (never a loop). The queue and the ledger are saved after every write,
//     so a restart resumes where it stopped (after a 429 or a network stop by itself; after 401 with the next sign-in;
//     after 403 / an unexpected answer / the user's "Durdur" with "Sürdür").
//   - Nothing is sent during a private session: the queue waits until it ends.
//   - The ledger belongs to the YouTube Music account it was made with (YtmHistory::accountKey()): another account
//     starts a new one (and asks again before its first write).
//
// Requests (what ytmusicapi does), POST music.youtube.com/youtubei/v1/<endpoint> as WEB_REMIX with the session's
// headers (ytmh::post; cookies and headers are never logged):
//   like/like, like/removelike            {"target": {"videoId"}}
//   playlist/create                       {"title", "description", "privacyStatus": "PRIVATE", "videoIds": [<= kBatch]}
//   browse/edit_playlist                  {"playlistId", "actions": [ACTION_ADD_VIDEO (dedupe: skip) |
//                                          ACTION_REMOVE_VIDEO with the row's setVideoId], <= kBatch actions}
//   browse                                {"browseId": "VLLM"} (the account's liked videos) / "VL<playlistId>" (a
//                                          created playlist's rows), continuations in the body or the URL
//
// Storage: <appData>/ytmsync.json (what is synced, the ledger, the account's known likes, the queue, the stop reason).
//
// Threading: the public members are UI-thread only (a Lifetime guards continuations); requests run on workers. The
// library side (listing the collections, matching their songs) is the app's: `collect`. Standalone (core +
// nlohmann::json + app/YtmHistory's request helpers) so tests compile it directly.
#include "app/YtmHistory.h"
#include "core/Async.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace YoutubeExplode {
class CancellationTokenSource;
}

namespace st::app {

namespace ytms {

inline constexpr size_t kBatch = 50;          // videos in one playlist/create or edit_playlist request
inline constexpr int kConfirmAbove = 20;      // song changes a pass may make without asking
// The liked source: the Liked Songs on this PC. Likes a version before 0.18 made for a Spotify account's Liked Songs
// carry that account ("spotify:user:<id>"): no pass lists it any more, so they are never undone.
inline constexpr const char* kLocalLiked = "local";

// One collection as ShadeTube has it now, its songs matched to YouTube videos (app side: `collect`).
struct Wanted {
    std::string key;          // Liked Songs: the liked source (kLocalLiked); a list: its id
    std::string name;         // a list's name (the created playlist's title)
    bool listed = false;      // the listing worked; false: nothing of this collection changes this time
    bool complete = false;    // every song settled (matched, or surely without a match): only then removals
    std::vector<std::string> videos;   // in the collection's order, each once
};

struct Desired {
    std::optional<Wanted> liked;   // unset: Liked Songs are not synced, or their source is not available now
    std::vector<Wanted> lists;
    int unmatched = 0;             // songs without a YouTube match (no result, the user's own files): skipped
    int unsettled = 0;             // songs whose match could not be looked up now: tried again with the next pass
};

// What ShadeTube added to the account. Only these are ever removed or swapped.
struct Like {
    std::string videoId;
    std::vector<std::string> sources;   // the liked sources that want it (a like is undone when none does any more)
    int64_t at = 0;
};
struct Item {
    std::string videoId;
    std::string setVideoId;   // the playlist row; "" = the video is in the list but the row is not ShadeTube's to remove
};
struct List {
    std::string key;          // the ShadeTube collection (a local playlist id)
    std::string playlistId;   // the YouTube Music playlist ShadeTube created for it
    std::string name;
    std::vector<Item> items;
    int64_t createdAt = 0;
};
struct Ledger {
    std::vector<Like> likes;
    std::vector<List> lists;
    Like* like(const std::string& videoId);
    const Like* like(const std::string& videoId) const;
    List* list(const std::string& key);
    const List* list(const std::string& key) const;
};

enum class OpKind { Like, Unlike, Create, Add, Remove };
struct Op {
    OpKind kind = OpKind::Like;
    std::string key;                   // Like / Unlike: the liked source; Create / Add / Remove: the list's key
    std::string name;                  // Create: the playlist's title
    std::vector<std::string> videos;   // Like / Unlike: one; Create / Add: up to kBatch
    std::vector<Item> items;           // Remove: up to kBatch rows
    int songs() const;                 // songs it changes (what the progress counts)
};

struct Plan {
    std::vector<Op> ops;               // additions first (creates, adds, likes), then the removals
    // Ledger-only changes (no request): a liked source joins / leaves a like ShadeTube made already; a row that was not
    // ShadeTube's to remove leaves the ledger together with its song.
    std::vector<std::pair<std::string, std::string>> claims;     // (videoId, source)
    std::vector<std::pair<std::string, std::string>> releases;   // (videoId, source)
    std::vector<std::pair<std::string, std::string>> forgets;    // (list key, videoId)
    int likes = 0, unlikes = 0, creates = 0, adds = 0, removes = 0;
    int alreadyLiked = 0;              // wanted, and liked on YouTube Music already (the user's own like): left alone
    int unmatched = 0, unsettled = 0;
    int songs() const { return likes + unlikes + adds + removes; }
};

// The requests and ledger changes that bring the account to `d`. `likedOnYtm`: the videos the account had liked when
// ShadeTube last looked (its Liked music list).
Plan plan(const Desired& d, const Ledger& l, const std::unordered_set<std::string>& likedOnYtm);
// The plan's ledger-only changes.
void applyLocal(Ledger& l, const Plan& p);

nlohmann::json toJson(const Ledger& l);
Ledger ledgerFromJson(const nlohmann::json& j);
nlohmann::json toJson(const Op& op);
std::optional<Op> opFromJson(const nlohmann::json& j);

// ---- Answers (tolerant: anything unexpected reads as empty / false) --------------------------------------------------
std::string playlistIdFrom(const nlohmann::json& createAnswer);        // playlist/create's "playlistId"
bool editSucceeded(const nlohmann::json& editAnswer);                  // edit_playlist's "status": "STATUS_SUCCEEDED"
std::vector<Item> addedItemsFrom(const nlohmann::json& editAnswer);    // its playlistEditVideoAddedResultData rows
struct Page {
    std::vector<Item> items;      // the rows (playlistItemData: videoId, playlistSetVideoId)
    std::string continuation;     // "" = the last page
    bool continuationInUrl = false;   // an old-style token (ctoken / continuation URL parameters), else in the body
};
Page playlistPageFrom(const nlohmann::json& browseAnswer);
std::string continuationQuery(const std::string& token);   // "ctoken=<t>&continuation=<t>&type=next"

enum class Stop { None, User, SignedOut, Forbidden, RateLimited, Network, Unexpected };
const char* stopName(Stop s);
Stop stopFromName(const std::string& s);

} // namespace ytms

class YtmSync {
public:
    enum class Phase {
        Off,        // nothing picked
        Waiting,    // something picked, but no session (or a refused one), or a private session
        Idle,       // up to date
        Preparing,  // the library being listed and matched (collect)
        Reading,    // the account's liked videos being read
        Confirm,    // a plan waits for the user (pending())
        Sending,    // writing (done() / total())
        Stopped,    // stopped (stopReason()); the queue waits
    };
    struct Session {
        ytmh::Cookies jar;
        std::string account;   // YtmHistory::accountKey()
    };

    // stateFile: where the state lives; empty = <appData>/ytmsync.json.
    explicit YtmSync(std::filesystem::path stateFile = {});
    ~YtmSync();
    YtmSync(const YtmSync&) = delete;
    YtmSync& operator=(const YtmSync&) = delete;

    void load();
    // Serialized here, written on a worker (`now`: at once; the exit, tests).
    void save(bool now = false);

    // ---- What syncs (UI thread). A change starts a pass soon (syncSoon). --------------------------------------------
    bool likedOn() const { return liked_; }
    void setLikedOn(bool on);
    const std::vector<std::pair<std::string, std::string>>& lists() const { return lists_; }   // (key, name)
    bool listPicked(const std::string& key) const;
    void setListPicked(const std::string& key, const std::string& name, bool on);
    bool active() const { return liked_ || !lists_.empty(); }

    // ---- The plumbing (the app's; tests set their own) ---------------------------------------------------------------
    std::function<std::optional<Session>()> session;   // nullopt: not signed in, or the session is refused
    // What the answers said: Set-Cookie refreshes, a refusal (401 / logged out).
    std::function<void(const std::vector<std::string>& setCookies, bool refused)> answered;
    std::function<bool()> privateSession;              // true: nothing is sent
    // Lists and matches the library's side: done(the collections, or nullopt when that failed) on the UI thread, and
    // progress(songs matched, songs) meanwhile.
    using CollectDone = std::function<void(std::optional<ytms::Desired>)>;
    using Progress = std::function<void(int done, int total)>;
    std::function<void(CollectDone done, Progress progress)> collect;
    std::function<void(bool userAsked)> onConfirmNeeded;   // a plan waits (pending()); userAsked: the user started it
    std::function<void(ytms::Stop)> onStopped;              // the queue stopped (not for the user's own "Durdur")
    // Fired on the UI thread when the state changes (phase, progress, the ledger). Dies with its Lifetime.
    void subscribe(Lifetime::Ref owner, std::function<void()> fn);

    // ---- Passes ------------------------------------------------------------------------------------------------------
    // A change in the library: a pass after `delayMs` (later changes push it back). userAsked: a plan that needs a
    // confirmation asks at once (onConfirmNeeded(true)) instead of waiting quietly.
    void syncSoon(int delayMs, bool userAsked = false);
    void syncNow();     // "Şimdi senkronize et"
    void confirm();     // the preview's "Senkronize et": the pending plan goes out
    void decline();     // "Vazgeç": the plan waits (Phase::Confirm) until the user looks again or something changes
    void resume();      // "Sürdür": after a stop
    void stop();        // "Durdur": the request on its way finishes, the rest waits
    // Housekeeping (~2 s): goes on after a private session or a new sign-in, the periodic pass (kPeriodic).
    void tick();
    // The exit: the pass on its way stops (its listing cancelled), the state saved.
    void shutdown();

    Phase phase() const { return phase_; }
    int done() const { return done_; }          // Preparing: songs matched; Sending: songs changed
    int total() const { return total_; }
    const std::optional<ytms::Plan>& pending() const { return pending_; }
    ytms::Stop stopReason() const { return stop_; }
    const std::string& stopDetail() const { return stopDetail_; }   // "HTTP 404" (for the log and the row)
    int64_t lastSync() const { return lastSync_; }
    int lastUnmatched() const { return lastUnmatched_; }   // songs without a match in the last pass
    size_t queued() const { return queue_.size(); }
    int queuedSongs() const;
    const ytms::Ledger& ledger() const { return ledger_; }
    bool confirmed() const { return confirmed_; }
    const std::unordered_set<std::string>& likedOnYtm() const { return likedOnYtm_; }

    // Tests: the address asked (also SHADETUBE_YTM_BASE), the clock (unix seconds), the pause between writes.
    std::string base;
    std::function<int64_t()> clock;
    int paceMs = 1000;

    static constexpr int kDebounceMs = 30'000;           // after a change in the library
    static constexpr int64_t kPeriodic = 3 * 3600;      // a pass at least this often (changes made elsewhere)
    static constexpr int64_t kLikedTtl = 24 * 3600;     // the account's liked videos are read again after this
    static constexpr int kMaxLikedPages = 100;          // ~10 000 liked videos

    struct Outcome;   // a request's (or a read's) result, from the worker

private:
    void runPass(bool userAsked);
    void onCollected(std::optional<ytms::Desired> d, bool userAsked, uint64_t gen);
    void makePlan(const ytms::Desired& d, bool userAsked);
    void enqueue(const ytms::Plan& p);
    void sendNext();
    void onSent(const ytms::Op& op, Outcome r, uint64_t gen);
    void finish();
    void halt(ytms::Stop why, std::string detail);
    void apply(const ytms::Op& op, const Outcome& r);
    bool trim(ytms::Op& op);         // drops what the ledger says is done already; false: nothing left
    void dropQueued(const std::function<bool(const ytms::Op&)>& which);   // never the op on its way
    // Records the session's account; false when it is another one than the ledger's (the ledger, the queue and the
    // confirmation were reset for it).
    bool checkAccount(const Session& s);
    void setPhase(Phase p);
    void changed();
    int64_t now() const;

    std::filesystem::path file_;
    Lifetime life_;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> cts_;
    // What syncs.
    bool liked_ = false;
    std::vector<std::pair<std::string, std::string>> lists_;
    // The account's state.
    std::string account_;              // the ledger's YouTube Music account ("" = none yet)
    bool confirmed_ = false;           // the user confirmed a first write for this account
    ytms::Ledger ledger_;
    std::unordered_set<std::string> likedOnYtm_;   // its liked videos when last read
    int64_t likedReadAt_ = 0;
    // The work.
    std::vector<ytms::Op> queue_;
    std::optional<ytms::Plan> pending_;
    Phase phase_ = Phase::Off;
    ytms::Stop stop_ = ytms::Stop::None;
    std::string stopDetail_;
    int done_ = 0, total_ = 0;
    int retries_ = 0;                  // network failures of the op at the front, in a row
    bool busy_ = false;                // a request or a listing is on its way
    bool again_ = false;               // a change came while busy: another pass after this one
    bool againAsked_ = false;
    uint64_t gen_ = 0;                 // bumped by stop / shutdown / an account change: older answers are dropped
    uint64_t timer_ = 0;               // the debounce timer (Dispatcher::postDelayed id)
    bool timerAsked_ = false;
    int64_t lastSync_ = 0;
    int64_t lastPassAt_ = 0;
    int lastUnmatched_ = 0;
    bool quitting_ = false;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners_;
};

} // namespace st::app
