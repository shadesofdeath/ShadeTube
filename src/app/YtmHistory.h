#pragma once
// The YouTube Music listening history (issue #3): the songs really listened to in ShadeTube are added to the history of
// the user's Google account, the way music.youtube.com's own player reports a play. Optional, off by default
// (Settings::ytmHistoryEnabled) and only with a session the user signed in with.
//
// What is sent: once per play, when the Last.fm rule is met (app/Scrobbler's onListened: a track over 30 s, half of it
// or 4 minutes actually played, seeks not counted; a repeat is a new play), the `player` answer of the song's YouTube
// video is asked as WEB_REMIX with the user's session and its playbackTracking.videostatsPlaybackUrl is called with
// ver=2, c=WEB_REMIX and a fresh cpn: what ytmusicapi's add_history_item() does. No watch-time reports. App reports only
// songs with a YouTube video, outside a private session: never local files, the backup server's songs, radio stations or
// podcast episodes.
//
// The session: the youtube.com cookies of a Google sign-in (LoginWindow with loginSpec(), or pasted from a browser:
// ytmh::parseCookies), checked with account/account_menu (the account's name) before it is kept. Requests carry them as
// the Cookie header plus Authorization: SAPISIDHASH <time>_<sha1("<time> <SAPISID> <origin>")>. Set-Cookie answers
// refresh the kept cookies. An answer that says "logged out" (or a 401) keeps the session but marks it refused
// (needsSignIn()): plays wait until the user signs in again.
//
// Stored encrypted (core/Secret: DPAPI on Windows, the keyring key on Linux) as JSON in <appData>/ytmusic.dat; cookie
// values are never logged. Plays that could not be sent (no network, 429, 5xx) wait in memory (at most 50, the oldest
// dropped) and are tried again a minute later, then with the next play; a play that failed 5 times is dropped.
//
// Threading: every public member is UI-thread only (a Lifetime guards continuations); the network runs on workers.
// Standalone: core + nlohmann::json (+ YoutubeExplode's MusicClient::clientVersion, app/LoginWindow.h's LoginSpec).
// Dev / tests: SHADETUBE_YTM_BASE replaces https://music.youtube.com as the address asked (the ping URL is the one its
// player answer names).
//
// The same session serves the YouTube Music sync (app/YtmSync, issue #21): sessionCookies() hands it a copy for its own
// requests (ytmh::post, the headers above), sessionAnswered() takes back what Google said (refreshed cookies, a refusal).
#include "app/LoginWindow.h"
#include "core/Async.h"
#include "core/Http.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::app {

namespace ytmh {

using Cookies = std::vector<std::pair<std::string, std::string>>;

constexpr const char* kOrigin = "https://music.youtube.com";

// A session pasted from a browser: the Cookie header of a request to music.youtube.com ("Cookie: a=b; c=d" or just
// "a=b; c=d"), a block of request headers holding it, or a "Copy as cURL" command (-H 'cookie: ...' / -b '...', bash or
// cmd quoting). Name/value pairs in order; empty when nothing usable is found.
Cookies parseCookies(std::string_view text);
std::string joinCookies(const Cookies& jar);                         // "a=b; c=d"
std::string cookieValue(const Cookies& jar, std::string_view name);  // the first one; "" when missing
// The SAPISID the authorization hash is made from: SAPISID, else __Secure-3PAPISID (as ytmusicapi does).
std::string sapisidOf(const Cookies& jar);
// Looks like a signed-in youtube.com session: a SAPISID (or __Secure-3PAPISID) and a SID-type cookie.
bool looksSignedIn(const Cookies& jar);
// Refreshes the jar from Set-Cookie headers: only cookies it already has, only with a usable new value (not empty, not
// expiring at once). Returns true when something changed.
bool refreshCookies(Cookies& jar, const std::vector<std::string>& setCookieHeaders);

std::string sha1Hex(std::string_view bytes);   // lowercase hex (Windows CNG / GLib)
// "SAPISIDHASH <unixSeconds>_<sha1hex("<unixSeconds> <sapisid> <origin>")>"
std::string sapisidHash(std::string_view sapisid, std::string_view origin, int64_t unixSeconds);
// A client playback nonce: 16 characters of [A-Za-z0-9-_], random.
std::string makeCpn();

// The player answer's history URL (playbackTracking.videostatsPlaybackUrl.baseUrl); "" when it has none (not playable).
std::string playbackUrlFrom(const nlohmann::json& player);
// The ping itself: baseUrl + ver=2, c=WEB_REMIX and the cpn.
std::string pingUrl(const std::string& baseUrl, const std::string& cpn);
// responseContext.mainAppWebResponseContext.loggedOut is true: the session was not accepted.
bool loggedOut(const nlohmann::json& response);

struct Account {
    std::string name;     // "Ada Lovelace"
    std::string handle;   // "@ada" ("" when the account has no channel)
};
// account/account_menu's activeAccountHeaderRenderer; nullopt when the answer holds no signed-in account.
std::optional<Account> accountFrom(const nlohmann::json& menu);

// A request with the session (worker thread): POST <base>/youtubei/v1/<endpoint>?prettyPrint=false[&<query>] as
// WEB_REMIX, `body` with the client context added, and the session's headers (Cookie, SAPISIDHASH authorization for
// `unixSeconds`, Origin / X-Origin / Referer, X-Goog-AuthUser, a desktop browser's user agent). Never logged.
http::HttpResponse post(const std::string& base, const std::string& endpoint, nlohmann::json body, const Cookies& jar,
                        int64_t unixSeconds, const std::string& query = {}, const http::CancellationToken& ct = {});
// The address asked: SHADETUBE_YTM_BASE (dev / tests), else https://music.youtube.com.
std::string defaultBase();
// Overwrites the cookie values in memory and empties the jar (a copy that is no longer needed).
void wipe(Cookies& jar);

} // namespace ytmh

class YtmHistory {
public:
    // storeFile: where the encrypted session lives; empty = <appData>/ytmusic.dat.
    explicit YtmHistory(std::filesystem::path storeFile = {});
    ~YtmHistory();
    YtmHistory(const YtmHistory&) = delete;
    YtmHistory& operator=(const YtmHistory&) = delete;

    // Reads ytmusic.dat; also removes a sign-in browser folder left behind. Once at startup on the UI thread.
    void load();

    bool connected() const { return !jar_.empty(); }
    bool needsSignIn() const { return connected() && refused_; }   // Google no longer accepts the kept session
    std::string accountName() const { return account_.name; }
    std::string accountHandle() const { return account_.handle; }
    // Which account the session is: its handle, else its name ("" when not connected). Records another feature keeps
    // about the account (app/YtmSync's ledger) belong to this one.
    std::string accountKey() const { return account_.handle.empty() ? account_.name : account_.handle; }

    // The session for another feature's requests (app/YtmSync; Max quality's manifests: app/App,
    // youtube/PremiumSession): a copy of the cookies, empty when not connected or refused; never logged (the caller
    // wipes it with ytmh::wipe when done).
    ytmh::Cookies sessionCookies() const { return connected() && !refused_ ? jar_ : ytmh::Cookies{}; }
    // What Google answered that feature: Set-Cookie headers refresh the kept cookies; `refused` (a 401 or a "logged out"
    // answer) marks the session refused, as a play's answer would.
    void sessionAnswered(const std::vector<std::string>& setCookies, bool refused);

    // Checks the session (a pasted text or the sign-in window's cookies) with account/account_menu and keeps it:
    // done(true, the account's name) or done(false, a message for the user). Plays waiting for a sign-in go out after.
    void connect(std::string cookieText, std::function<void(bool ok, std::wstring nameOrError)> done);
    void disconnect();   // forgets the session on this computer (and the plays waiting)

    // A play of the YouTube video `videoId` qualified. Ignored unless enabled and connected; queued and sent on a worker.
    void report(std::string videoId, std::string title);

    bool enabled = false;                     // Settings::ytmHistoryEnabled
    std::function<void()> onChanged;          // connected / refused / account changed (UI thread)

    size_t pending() const { return queue_.size(); }
    bool sending() const { return busy_; }      // a play is on its way (tests)
    int sentThisRun() const { return sent_; }   // plays added since the app started (Ayarlar shows it)

    // The Google sign-in window (LoginWindow): accounts.google.com, back to music.youtube.com, every youtube.com cookie.
    static LoginSpec loginSpec();
    // The sign-in window's browser profile: a folder of its own, removed before and after each sign-in (it holds the
    // cookies unencrypted while the window is open).
    static std::filesystem::path loginDir();
    static void removeLoginDir(int retries = 3);   // retried a few seconds later while the browser still holds it

    // Tests: the address asked instead of https://music.youtube.com (also SHADETUBE_YTM_BASE).
    std::string base;
    // Tests: unix seconds for the authorization hash (default: the system clock).
    std::function<int64_t()> clock;

private:
    struct Play {
        std::string videoId;
        std::string title;   // for the log only
        int attempts = 0;    // failed sends (network / 5xx / 429): dropped after a few, so one cannot block the rest
    };

    void save() const;
    void flush();
    void scheduleRetry();
    void changed();
    int64_t unixNow() const;

    std::filesystem::path file_;
    Lifetime life_;
    ytmh::Cookies jar_;          // never logged
    ytmh::Account account_;
    bool refused_ = false;
    std::deque<Play> queue_;
    bool busy_ = false;
    bool retryQueued_ = false;
    int failures_ = 0;           // in a row (network / 5xx / 429): the timed retries stop after a few
    int sent_ = 0;
    uint64_t gen_ = 0;           // bumped on connect / disconnect: answers for an older session are ignored
};

} // namespace st::app
