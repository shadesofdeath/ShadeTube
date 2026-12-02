#pragma once
// Exponential backoff with jitter for something retried in the background (a Spotify token, a connect at startup): the
// first retry after `first`, each further failure doubles the wait up to `cap`, every wait +-`jitter` (a share, 0.2 =
// +-20 %) so many clients that lost the network together don't all come back in the same second. A success (or the
// network coming back) resets it. Not thread-safe: one owner (or a lock around it).
#include <algorithm>
#include <chrono>
#include <random>

namespace st {

class Backoff {
public:
    using Clock = std::chrono::steady_clock;

    explicit Backoff(std::chrono::milliseconds first = std::chrono::seconds(5), std::chrono::milliseconds cap = std::chrono::minutes(5),
                     double jitter = 0.2)
        : first_(first), cap_(cap), jitter_(jitter) {}

    void setTiming(std::chrono::milliseconds first, std::chrono::milliseconds cap, double jitter) {
        first_ = first;
        cap_ = cap;
        jitter_ = jitter;
    }

    // A failed attempt at `now`: the next one waits first, 2 x first, 4 x first ... up to the cap (+- jitter). Returns
    // the wait.
    std::chrono::milliseconds failed(Clock::time_point now = Clock::now()) {
        const double base = std::min<double>(static_cast<double>(cap_.count()),
                                             static_cast<double>(first_.count()) * static_cast<double>(1ull << std::min(failures_, 20)));
        double wait = base;
        if (jitter_ > 0) {
            thread_local std::mt19937 rng{std::random_device{}()};
            wait *= std::uniform_real_distribution<double>(1.0 - jitter_, 1.0 + jitter_)(rng);
        }
        ++failures_;
        const auto ms = std::chrono::milliseconds(static_cast<long long>(wait));
        next_ = now + ms;
        return ms;
    }
    // A success, or a reason to believe the next attempt will work (the network came back): no wait, the growth starts
    // over.
    void reset() {
        failures_ = 0;
        next_ = {};
    }
    bool ready(Clock::time_point now = Clock::now()) const { return now >= next_; }
    int failures() const { return failures_; }
    Clock::time_point next() const { return next_; }

private:
    std::chrono::milliseconds first_, cap_;
    double jitter_;
    int failures_ = 0;
    Clock::time_point next_{};
};

} // namespace st
