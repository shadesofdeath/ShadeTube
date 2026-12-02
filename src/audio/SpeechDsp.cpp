#include "audio/SpeechDsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace st::audio {

// ---- SilenceTrimmer ---------------------------------------------------------------------------------------------------
//
// Indices into buf_ / fpos_ (frames): [0, head_) handed out or dropped (compacted away now and then), [head_, decide_)
// decided "keep" and not handed out yet, quiet_ = the classified chunks from decide_ on (each chunk_ frames), then the
// frames not classified yet.

void SilenceTrimmer::configure(uint32_t sampleRate, uint32_t channels, Params params) {
    if (sampleRate == rate_ && channels == channels_ && params.threshold == params_.threshold && params.chunkMs == params_.chunkMs &&
        params.keepHeadMs == params_.keepHeadMs && params.keepTailMs == params_.keepTailMs)
        return;
    rate_ = sampleRate;
    channels_ = channels;
    params_ = params;
    chunk_ = std::max<size_t>(1, static_cast<size_t>(std::lround(sampleRate * params.chunkMs / 1000.0)));
    keepHead_ = static_cast<size_t>(std::ceil(params.keepHeadMs / params.chunkMs));
    keepTail_ = std::max<size_t>(1, static_cast<size_t>(std::ceil(params.keepTailMs / params.chunkMs)));
    clear();
}

void SilenceTrimmer::clear() {
    buf_.clear();
    fpos_.clear();
    head_ = 0;
    quiet_.clear();
    classified_ = 0;
    keepLeft_ = 0;
    quietRun_ = 0;
}

bool SilenceTrimmer::empty() const { return held() == 0; }

uint64_t SilenceTrimmer::takeDropped() { return std::exchange(dropped_, 0); }

bool SilenceTrimmer::fill(size_t want, double step, const Pull& pull) {
    if (!pull || want == 0) return false;
    const size_t ch = channels_;
    scratch_.resize(want * ch);
    int64_t fp = -1;
    const size_t got = pull(scratch_.data(), want, fp);
    if (got == 0) return false;
    buf_.insert(buf_.end(), scratch_.begin(), scratch_.begin() + static_cast<std::ptrdiff_t>(got * ch));
    fpos_.reserve(fpos_.size() + got);
    for (size_t i = 0; i < got; ++i) fpos_.push_back(static_cast<double>(fp) + static_cast<double>(i) * step);
    return true;
}

// Classifies the complete chunks after the decided frames.
void SilenceTrimmer::classify() {
    const size_t ch = channels_;
    const size_t decide = head_ + keepLeft_;
    while (decide + classified_ + chunk_ <= fpos_.size()) {
        const float* p = buf_.data() + (decide + classified_) * ch;
        float peak = 0;
        for (size_t i = 0; i < chunk_ * ch; ++i) peak = std::max(peak, std::fabs(p[i]));
        quiet_.push_back(peak < params_.threshold ? 1 : 0);
        classified_ += chunk_;
    }
}

void SilenceTrimmer::compact() {
    if (head_ == 0 || (head_ < 8192 && head_ * 2 < fpos_.size())) return;
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(head_ * channels_));
    fpos_.erase(fpos_.begin(), fpos_.begin() + static_cast<std::ptrdiff_t>(head_));
    head_ = 0;
}

size_t SilenceTrimmer::process(float* out, size_t frames, int64_t& firstPos, double step, const Pull& pull,
                               const std::function<bool()>& inputEnded) {
    firstPos = -1;
    if (!channels_ || frames == 0) return 0;
    const size_t ch = channels_;
    const size_t want = std::max(frames, chunk_ * (keepTail_ + 2));
    auto ended = [&] { return inputEnded && inputEnded(); };
    size_t produced = 0;
    while (produced < frames) {
        if (keepLeft_ > 0) {   // decided frames first
            const size_t k = std::min(keepLeft_, frames - produced);
            if (produced == 0) firstPos = std::llround(fpos_[head_]);
            std::memcpy(out + produced * ch, buf_.data() + head_ * ch, k * ch * sizeof(float));
            head_ += k;
            keepLeft_ -= k;
            produced += k;
            continue;
        }
        classify();
        auto keepChunk = [&] {
            quiet_.pop_front();
            classified_ -= chunk_;
            keepLeft_ = chunk_;
        };
        if (quiet_.empty()) {   // not a whole chunk held
            if (fill(want, step, pull)) continue;
            if (ended() && held() > 0) {   // the end of the source: the rest goes out as it is
                keepLeft_ = held();
                quiet_.clear();
                classified_ = 0;
                quietRun_ = 0;
                continue;
            }
            break;
        }
        if (!quiet_.front()) {
            quietRun_ = 0;
            keepChunk();
            continue;
        }
        if (quietRun_ < keepHead_) {   // the start of a pause stays
            ++quietRun_;
            keepChunk();
            continue;
        }
        if (quiet_.size() < 1 + keepTail_) {   // can't see far enough yet
            if (fill(want, step, pull)) continue;
            if (ended()) {
                ++quietRun_;
                keepChunk();
                continue;
            }
            break;
        }
        bool restQuiet = true;
        for (size_t i = 1; i <= keepTail_ && restQuiet; ++i) restQuiet = quiet_[i] != 0;
        ++quietRun_;
        if (!restQuiet) {   // the end of the pause: the breath before the next word stays
            keepChunk();
            continue;
        }
        // The middle of a long pause: dropped. A block ends at the cut, so its frames stay contiguous in the track.
        quiet_.pop_front();
        classified_ -= chunk_;
        head_ += chunk_;
        dropped_ += chunk_;
        droppedTotal_ += chunk_;
        if (produced > 0) break;
    }
    compact();
    return produced;
}

// ---- VoiceBoost ---------------------------------------------------------------------------------------------------------

namespace {
constexpr double kThresholdDb = -24, kRatio = 3, kKneeDb = 6, kMakeupDb = 7;
}

void VoiceBoost::configure(uint32_t sampleRate, uint32_t channels) {
    if (sampleRate == rate_ && channels == channels_) return;
    rate_ = sampleRate;
    channels_ = channels;
    PeqProfile curve;
    curve.enabled = true;
    curve.filters = {{PeqType::HighPass, 70.f, 0.f, 0.7071f}, {PeqType::Peaking, 300.f, -2.5f, 1.0f}, {PeqType::Peaking, 2800.f, 3.5f, 1.0f}};
    eq_.configure(curve, sampleRate, channels);
    const double rate = std::max<uint32_t>(1, sampleRate);
    envCoef_ = std::exp(-1.0 / (0.010 * rate));
    attack_ = std::exp(-1.0 / (0.008 * rate));
    release_ = std::exp(-1.0 / (0.150 * rate));
    makeup_ = static_cast<float>(std::pow(10.0, kMakeupDb / 20.0));
    reset();
}

void VoiceBoost::reset() {
    eq_.reset();
    env_ = 0;
    grDb_ = 0;
}

void VoiceBoost::process(float* p, size_t frames) {
    if (!channels_ || frames == 0) return;
    eq_.process(p, frames);
    const uint32_t ch = channels_;
    constexpr double slope = 1.0 - 1.0 / kRatio;
    for (size_t i = 0; i < frames; ++i) {
        float* f = p + i * ch;
        double m = 0;
        for (uint32_t c = 0; c < ch; ++c) m = std::max(m, double(f[c]) * f[c]);
        env_ = envCoef_ * env_ + (1 - envCoef_) * m;
        // RMS in dBFS (a full-scale sine reads -3 dB), then the soft-knee gain computer.
        const double level = 10 * std::log10(env_ * 2 + 1e-12);
        const double over = level - kThresholdDb;
        double gr = 0;
        if (2 * over >= kKneeDb) gr = slope * over;
        else if (2 * over > -kKneeDb) gr = slope * (over + kKneeDb / 2) * (over + kKneeDb / 2) / (2 * kKneeDb);
        const double coef = gr > grDb_ ? attack_ : release_;
        grDb_ = coef * grDb_ + (1 - coef) * gr;
        const float g = makeup_ * static_cast<float>(std::pow(10.0, -grDb_ / 20.0));
        for (uint32_t c = 0; c < ch; ++c) f[c] *= g;
    }
    if (env_ < 1e-20) env_ = 0;
}

} // namespace st::audio
