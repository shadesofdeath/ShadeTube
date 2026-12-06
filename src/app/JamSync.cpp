// Listen together: clock offset estimation and the guest's reconciliation (see JamSync.h).
#include "app/JamSync.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace st::app::jam {

namespace {

int64_t median(std::vector<int64_t> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

} // namespace

// ---- Clock --------------------------------------------------------------------------------------------------------------

void ClockEstimator::add(int64_t t1, int64_t t2, int64_t t3, int64_t t4) {
    const int64_t rtt = (t4 - t1) - (t3 - t2);
    if (t4 < t1 || t3 < t2 || rtt < 0) return;
    const int64_t offset = ((t2 - t1) + (t3 - t4)) / 2;
    samples_.push_back({offset, rtt});
    while (samples_.size() > kMaxSamples) samples_.pop_front();
}

int64_t ClockEstimator::offsetMs() const {
    if (samples_.empty()) return 0;
    std::vector<Sample> s(samples_.begin(), samples_.end());
    std::sort(s.begin(), s.end(), [](const Sample& a, const Sample& b) { return a.rtt < b.rtt; });
    s.resize((s.size() + 1) / 2);   // the faster half
    std::vector<int64_t> offsets;
    for (const auto& x : s) offsets.push_back(x.offset);
    return median(std::move(offsets));
}

int64_t ClockEstimator::rttMs() const {
    if (samples_.empty()) return 0;
    std::vector<Sample> s(samples_.begin(), samples_.end());
    std::sort(s.begin(), s.end(), [](const Sample& a, const Sample& b) { return a.rtt < b.rtt; });
    s.resize((s.size() + 1) / 2);
    std::vector<int64_t> rtts;
    for (const auto& x : s) rtts.push_back(x.rtt);
    return median(std::move(rtts));
}

// ---- Reconciliation -----------------------------------------------------------------------------------------------------

bool hostAdvancing(const SessionState& s) { return s.playing && s.status == HostStatus::Playing; }

int64_t expectedPosition(const SessionState& s, int64_t hostNowMs) {
    int64_t pos = s.positionMs;
    if (hostAdvancing(s)) {
        const int64_t elapsed = std::max<int64_t>(0, hostNowMs - s.atHostMs);
        // An episode at 1.5x advances 1.5 s of audio per second (songs are always at 1).
        pos += std::fabs(s.speed - 1.0) > 0.001 ? static_cast<int64_t>(std::llround(static_cast<double>(elapsed) * s.speed)) : elapsed;
    }
    if (const QueueItem* cur = s.currentItem(); cur && cur->durationMs > 0) pos = std::min(pos, cur->durationMs);
    return std::max<int64_t>(0, pos);
}

void learnSeekLead(SyncMemory& mem, int64_t residualMs) {
    // Behind after the seek (residual < 0): aim further ahead next time; ahead: less. Half the error per seek.
    mem.seekLeadMs = std::clamp<int64_t>(mem.seekLeadMs - residualMs / 2, 0, 1500);
}

void learnLoadLead(SyncMemory& mem, int64_t residualMs) {
    mem.loadLeadMs = std::clamp<int64_t>(mem.loadLeadMs - residualMs / 2, 0, 4000);
}

Decision decide(const SessionState& host, int64_t hostNowMs, int64_t guestNowMs, const LocalView& local, SyncMemory& mem,
                const SyncTuning& tuning) {
    Decision d;
    // Play / pause go out once: the player reports the change a moment later, and asking again would only repeat it.
    auto wantPause = [&] {
        if (local.playing && guestNowMs - mem.lastPauseAt >= 1000) {
            d.pause = true;
            mem.lastPauseAt = guestNowMs;
        }
    };
    auto wantPlay = [&] {
        if (guestNowMs - mem.lastPlayAt >= 1000) {
            d.play = true;
            mem.lastPlayAt = guestNowMs;
        }
    };
    const QueueItem* cur = host.currentItem();
    auto holdPaused = [&](Decision::Hold why) {
        d.hold = why;
        wantPause();
        return d;
    };
    if (!local.playing || local.buffering) mem.playingSince = -1;
    else if (mem.playingSince < 0) mem.playingSince = guestNowMs;
    if (!cur || (host.status == HostStatus::Idle && !host.playing)) return holdPaused(Decision::Hold::Idle);
    if (cur->kind == ItemKind::Unsupported) return holdPaused(Decision::Hold::Unsupported);
    if (mem.failed.count(cur->id)) return holdPaused(Decision::Hold::Failed);

    const bool advancing = hostAdvancing(host);
    const bool live = isLive(cur->kind);   // a station: the same station is all there is to follow
    const int64_t expected = expectedPosition(host, hostNowMs);
    const int64_t duration = cur->durationMs > 0 ? cur->durationMs : local.durationMs;
    auto clampSeek = [&](int64_t ms) {
        const int64_t top = duration > 0 ? std::max<int64_t>(0, duration - 250) : ms;
        return std::clamp<int64_t>(ms, 0, top);
    };
    std::vector<std::string> hostUpcoming;
    for (size_t i = static_cast<size_t>(host.current) + 1; i < host.queue.size(); ++i)
        if (host.queue[i].kind != ItemKind::Unsupported) hostUpcoming.push_back(host.queue[i].id);   // never queued here
    auto noteAttempt = [&] {
        if (mem.attemptId == cur->id) ++mem.attempts;
        else {
            mem.attemptId = cur->id;
            mem.attempts = 1;
        }
        mem.errorSeen = false;
    };
    // The host's queue from its current item at its position (+ what a load takes to be heard: finding the stream,
    // buffering), for this video.
    const std::string videoKey = (cur->kind == ItemKind::Song || cur->kind == ItemKind::File) && !cur->videoId.empty()
                                     ? cur->id + '|' + cur->videoId
                                     : std::string();
    auto loadAtHost = [&] {
        d.load = Decision::Load::Queue;
        d.autoplay = advancing;
        d.seekMs = clampSeek(advancing ? expected + mem.loadLeadMs : host.positionMs);
        mem.lastSeekAt = guestNowMs;
        mem.pending = advancing && d.seekMs > 0 ? SyncMemory::Pending::Load : SyncMemory::Pending::None;
        mem.videoLoaded = videoKey;
    };
    if (mem.fineItemId != cur->id) {   // a new item: its own fine corrections
        mem.fineItemId = cur->id;
        mem.fineSeeks = 0;
    }

    if (local.currentId != cur->id) {
        // The host is still finding the YouTube video of a song: wait for it (the next state names it).
        if (cur->kind == ItemKind::Song && cur->videoId.empty() && host.status == HostStatus::Loading)
            return holdPaused(Decision::Hold::Waiting);
        if (mem.attemptId == cur->id && mem.attempts >= tuning.maxLoadAttempts) {
            mem.failed.insert(cur->id);
            return holdPaused(Decision::Hold::Failed);
        }
        int k = -1;
        for (int i = 0; i < static_cast<int>(local.upcomingIds.size()) && i < tuning.jumpLookahead; ++i)
            if (local.upcomingIds[static_cast<size_t>(i)] == cur->id) {
                k = i;
                break;
            }
        // About to hand over to it by itself (gapless / crossfade): let it.
        if (k == 0 && local.playing && !local.buffering && local.durationMs > 0 && local.durationMs - local.positionMs < 1500) {
            d.hold = Decision::Hold::Waiting;
            return d;
        }
        noteAttempt();
        mem.pending = SyncMemory::Pending::None;
        if (k >= 0) {
            d.load = Decision::Load::Jump;
            d.jumpIndex = k;
            d.pause = !advancing && !host.playing;
        } else if (live) {
            d.load = Decision::Load::Queue;
            d.autoplay = host.playing;   // a station starts live wherever it is: no position to aim at
            d.seekMs = 0;
            mem.lastSeekAt = guestNowMs;
        } else {
            loadAtHost();
        }
        return d;
    }

    // The same item.
    d.replaceUpcoming = local.upcomingIds != hostUpcoming;
    if (local.error) {
        if (mem.attemptId != cur->id) {
            mem.attemptId = cur->id;
            mem.attempts = 0;
            mem.errorSeen = false;
        }
        if (!mem.errorSeen) {
            ++mem.attempts;
            mem.errorSeen = true;
        }
        if (mem.attempts >= tuning.maxLoadAttempts) {
            mem.failed.insert(cur->id);
            d.hold = Decision::Hold::Failed;
        }
        return d;
    }
    if (local.buffering) return d;   // positions mean nothing yet; follow once it plays
    if (local.playing && mem.attemptId == cur->id) {   // it plays: earlier failures of this item are forgiven
        mem.attempts = 0;
        mem.errorSeen = false;
    }
    // The host picked another video for this song ("Yanlış eşleşme?"): load it again at the host's position. Once per
    // video: one this PC can't play falls back to a search, and stays different from the host's.
    if (!videoKey.empty() && !local.currentVideoId.empty() && local.currentVideoId != cur->videoId &&
        mem.videoLoaded != videoKey) {
        noteAttempt();
        d.replaceUpcoming = false;   // the load replaces them too
        loadAtHost();
        return d;
    }
    if (live) {   // the same station: only play / pause follow (resuming a station plays live again)
        if (host.playing) {
            if (!local.playing) wantPlay();
        } else {
            wantPause();
        }
        return d;
    }

    const int64_t target = advancing ? expected : host.positionMs;
    d.driftMs = local.positionMs - target;
    d.hasDrift = true;
    const int64_t sinceSeek = guestNowMs - mem.lastSeekAt;
    const bool nearEnd = duration > 0 && expected >= duration - tuning.endGuardMs;
    auto seekTo = [&](int64_t ms, SyncMemory::Pending measure) {
        d.seekMs = clampSeek(ms);
        mem.lastSeekAt = guestNowMs;
        mem.pending = measure;
    };
    if (advancing) {
        // How the last seek / load landed, once it has played a moment: the leads learn from it.
        if (mem.pending != SyncMemory::Pending::None && mem.playingSince >= 0 &&
            guestNowMs - std::max(mem.lastSeekAt, mem.playingSince) >= 800) {
            if (mem.pending == SyncMemory::Pending::Seek) learnSeekLead(mem, d.driftMs);
            else learnLoadLead(mem, d.driftMs);
            mem.pending = SyncMemory::Pending::None;
        }
        if (!local.playing) {
            wantPlay();
            // Starting anyway: line up now (no audible jump) unless it is already close.
            if (std::llabs(d.driftMs) > 150 && !nearEnd && sinceSeek >= 1500) seekTo(expected + mem.seekLeadMs, SyncMemory::Pending::Seek);
        } else if (std::llabs(d.driftMs) > tuning.driftThresholdMs && sinceSeek >= tuning.seekCooldownMs && !nearEnd) {
            seekTo(expected + mem.seekLeadMs, SyncMemory::Pending::Seek);
        } else if (std::llabs(d.driftMs) > tuning.fineThresholdMs && sinceSeek >= tuning.fineSettleMs && mem.playingSince >= 0 &&
                   guestNowMs - mem.playingSince >= 2000 && mem.fineSeeks < tuning.maxFineSeeks && !nearEnd) {
            // A steady offset under the threshold (a load that took longer than expected): a few fine corrections
            // per song, with what the leads have learned.
            ++mem.fineSeeks;
            seekTo(expected + mem.seekLeadMs, SyncMemory::Pending::Seek);
        }
        return d;
    }
    // The host doesn't advance: paused (follow the pause and its position) or loading (a short rebuffer: keep going,
    // the next state corrects the position).
    if (host.status == HostStatus::Loading && host.playing) return d;
    wantPause();
    if (std::llabs(d.driftMs) > tuning.driftThresholdMs && sinceSeek >= tuning.seekCooldownMs)
        seekTo(host.positionMs, SyncMemory::Pending::None);
    return d;
}

} // namespace st::app::jam
