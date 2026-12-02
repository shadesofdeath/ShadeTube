#pragma once
// The active account's web-player token, renewed by one request at a time. Two kinds of callers: the Session's
// housekeeping (the token is about to expire) and the Api on any worker that got HTTP 401 for a token Spotify no longer
// takes. Whoever comes first fetches; the others wait for that answer instead of sending their own. Failures back off
// exponentially with jitter (core/Backoff: 5 s doubling up to 5 min; reset on success or when the network comes back),
// and nothing is sent while the wait runs. A refused cookie (AuthError::refused: the account must sign in again) stops
// all renewals until reset() brings a new cookie. Thread-safe.
#include "core/Backoff.h"
#include "spotify/Auth.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace st::spotify {

class TokenRefresher {
public:
    // How a token is fetched (worker thread; throws AuthError). Unset = fetchAccessToken.
    using Fetch = std::function<TokenBundle(const std::string& spDc, const CT& ct)>;

    TokenRefresher();

    void setFetch(Fetch fetch);
    void setTiming(std::chrono::milliseconds first, std::chrono::milliseconds cap, double jitter);
    // Called with every fetched token, on the fetching thread under the refresher's lock, before anyone gets it (the
    // Session hands it to the Api). Must not call back into the refresher.
    void setOnFresh(std::function<void(const TokenBundle&)> fn);

    // A new account / cookie and its token: the backoff, the refusal and the tokens issued so far are forgotten; a fetch
    // still running for the old cookie is ignored when it ends.
    void reset(std::string spDc, TokenBundle token);
    void clear() { reset({}, {}); }

    struct Outcome {
        enum class Kind { Fresh, Failed, Waiting, Refused };
        Kind kind = Kind::Failed;
        TokenBundle token;    // Fresh: the token to use
        std::string error;    // Failed / Waiting / Refused: why
        bool fetched = false; // this call sent the request (else it took another caller's answer or sent nothing)
    };
    // Worker threads. A token newer than `stale` (the one the caller had: expired, or answered with 401) — fetched now,
    // or already by another caller in the meantime. A `stale` the current cookie never issued (from an account switched
    // away from) gets Failed. Waiting: a backoff wait is running, nothing was sent.
    Outcome renew(const std::string& stale, const CT& ct = {});

    // The network is back (or the user asked): the next renew() goes out at once. A fetch under way that then fails
    // leaves no wait either (it may have been sent before the network came back).
    void retryNow();

    struct Status {
        TokenBundle token;
        int failures = 0;      // consecutive failed fetches (0 = the last one worked)
        bool refused = false;
        bool busy = false;     // a fetch is running
        bool ready = true;     // no backoff wait running
        std::string lastError;
    };
    Status status() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable done_;
    Fetch fetch_;
    std::function<void(const TokenBundle&)> onFresh_;
    std::string spDc_;
    TokenBundle token_;
    std::vector<std::string> issued_;   // tokens of the current cookie, newest last (a few)
    uint64_t generation_ = 0;
    bool busy_ = false;
    bool retryAfterFetch_ = false;   // retryNow() while busy_: a failure of that fetch sets no wait
    bool refused_ = false;
    std::string lastError_;
    Backoff backoff_;
    int failures_ = 0;               // consecutive failed fetches (retryNow() resets the wait, not this)
};

} // namespace st::spotify
