#include "spotify/TokenRefresh.h"

#include "core/Log.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <utility>

namespace st::spotify {

TokenRefresher::TokenRefresher() : fetch_([](const std::string& spDc, const CT& ct) { return fetchAccessToken(spDc, ct); }) {}

void TokenRefresher::setFetch(Fetch fetch) {
    std::lock_guard lock(mutex_);
    fetch_ = fetch ? std::move(fetch) : Fetch([](const std::string& spDc, const CT& ct) { return fetchAccessToken(spDc, ct); });
}

void TokenRefresher::setTiming(std::chrono::milliseconds first, std::chrono::milliseconds cap, double jitter) {
    std::lock_guard lock(mutex_);
    backoff_.setTiming(first, cap, jitter);
}

void TokenRefresher::setOnFresh(std::function<void(const TokenBundle&)> fn) {
    std::lock_guard lock(mutex_);
    onFresh_ = std::move(fn);
}

void TokenRefresher::reset(std::string spDc, TokenBundle token) {
    std::lock_guard lock(mutex_);
    ++generation_;
    spDc_ = std::move(spDc);
    issued_.clear();
    if (token.valid()) issued_.push_back(token.accessToken);
    token_ = std::move(token);
    refused_ = false;
    lastError_.clear();
    backoff_.reset();
    failures_ = 0;
    done_.notify_all();   // waiters re-check against the new cookie
}

void TokenRefresher::retryNow() {
    std::lock_guard lock(mutex_);
    backoff_.reset();
    if (busy_) retryAfterFetch_ = true;   // the fetch under way may have been sent before the network came back
}

TokenRefresher::Status TokenRefresher::status() const {
    std::lock_guard lock(mutex_);
    Status s;
    s.token = token_;
    s.failures = failures_;
    s.refused = refused_;
    s.busy = busy_;
    s.ready = backoff_.ready();
    s.lastError = lastError_;
    return s;
}

TokenRefresher::Outcome TokenRefresher::renew(const std::string& stale, const CT& ct) {
    std::unique_lock lock(mutex_);
    for (;;) {
        Outcome o;
        if (spDc_.empty()) {
            o.error = "no Spotify cookie";
            return o;
        }
        // Someone else already brought a newer token for this cookie.
        if (token_.valid() && token_.accessToken != stale) {
            if (std::find(issued_.begin(), issued_.end(), stale) == issued_.end() && !stale.empty()) {
                o.error = "a token of another account";
                return o;
            }
            o.kind = Outcome::Kind::Fresh;
            o.token = token_;
            return o;
        }
        if (refused_) {
            o.kind = Outcome::Kind::Refused;
            o.error = lastError_;
            return o;
        }
        if (busy_) {   // one request at a time: wait for its answer, then look again
            done_.wait(lock);
            if (ct.isCancellationRequested()) throw YoutubeExplode::Exceptions::OperationCanceledException();
            continue;
        }
        if (!backoff_.ready()) {
            o.kind = Outcome::Kind::Waiting;
            o.error = lastError_.empty() ? "waiting before the next try" : lastError_;
            return o;
        }
        break;
    }

    busy_ = true;
    const uint64_t generation = generation_;
    const std::string cookie = spDc_;
    const Fetch fetch = fetch_;
    lock.unlock();
    Outcome o;
    o.fetched = true;
    std::exception_ptr cancelled;
    try {
        o.token = fetch(cookie, ct);
        o.kind = Outcome::Kind::Fresh;
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        cancelled = std::current_exception();
    } catch (const AuthError& e) {
        o.kind = e.refused ? Outcome::Kind::Refused : Outcome::Kind::Failed;
        o.error = e.what();
    } catch (const std::exception& e) {
        o.kind = Outcome::Kind::Failed;
        o.error = e.what();
    }
    lock.lock();
    busy_ = false;
    const bool again = std::exchange(retryAfterFetch_, false);
    if (generation != generation_) {   // the account changed meanwhile: this answer belongs to nobody
        done_.notify_all();
        if (cancelled) std::rethrow_exception(cancelled);
        o.kind = Outcome::Kind::Failed;
        o.error = "the account changed";
        o.token = {};
        return o;
    }
    if (cancelled) {
        done_.notify_all();
        std::rethrow_exception(cancelled);
    }
    switch (o.kind) {
    case Outcome::Kind::Fresh:
        token_ = o.token;
        issued_.push_back(o.token.accessToken);
        if (issued_.size() > 8) issued_.erase(issued_.begin());
        backoff_.reset();
        failures_ = 0;
        lastError_.clear();
        // Applied under the lock, before the waiters wake: a reset() for another account can't slip in between and
        // be overwritten with this token (the hook takes only the Api's own lock).
        if (onFresh_) onFresh_(o.token);
        break;
    case Outcome::Kind::Refused:
        refused_ = true;
        lastError_ = o.error;
        ST_LOG_WARN("spotify", "token refresh refused: {}", o.error);
        break;
    default: {
        lastError_ = o.error;
        ++failures_;
        if (again) {   // retryNow() came while this one was out: its failure says nothing about now, no wait
            ST_LOG_WARN("spotify", "token refresh failed ({} in a row): {}; the network changed meanwhile: next try now",
                        failures_, o.error);
            break;
        }
        const auto wait = backoff_.failed();
        ST_LOG_WARN("spotify", "token refresh failed ({} in a row): {}; next try in {} s", failures_, o.error,
                    (wait.count() + 999) / 1000);
        break;
    }
    }
    done_.notify_all();
    return o;
}

} // namespace st::spotify
