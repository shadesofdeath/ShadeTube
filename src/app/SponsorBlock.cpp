#include "app/SponsorBlock.h"

#include "core/Http.h"
#include "core/Log.h"

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include <CommonCrypto/CommonDigest.h>
#else
#include <glib.h>   // SHA-256 (GChecksum)
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <stdexcept>
#include <utility>

namespace st::app {

namespace {

constexpr const char* kApi = "https://sponsor.ajay.app/api/skipSegments";

constexpr int64_t kMinSegmentMs = 1000;         // shorter: the seek's rebuffer blip costs more than it saves
constexpr int64_t kMergeGapMs = 500;            // neighbours this close are skipped in one seek
constexpr int64_t kDurationToleranceMs = 3000;  // videoDuration vs. real length: more = outdated submission
constexpr int64_t kRearmLeadMs = 250;           // playhead seen this far before a segment -> re-arm it
constexpr int64_t kRestartWindowMs = 1000;      // backward jump landing within a segment's first second
constexpr int64_t kBackJumpMs = 1500;           // position went back by more than this -> user seek/restart
constexpr int64_t kMinRemainingMs = 500;        // don't seek for the last half second of a segment
constexpr int64_t kRetryAfterMs = 30000;        // failed lookup: retry from check() after this long
constexpr size_t kCacheSize = 32;

int64_t steadyNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t secondsToMs(double s) { return static_cast<int64_t>(std::llround(s * 1000.0)); }

std::string stringField(const nlohmann::json& obj, const char* name) {
    const auto it = obj.find(name);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// One element of the direct response / of a hash-bucket entry's "segments".
void parseSegment(const nlohmann::json& e, std::vector<SponsorBlock::Segment>& out) {
    if (!e.is_object()) return;
    // actionType is always present today; very old responses omitted it and meant "skip".
    const auto action = e.find("actionType");
    if (action != e.end() && !(action->is_string() && action->get_ref<const std::string&>() == "skip")) return;
    const auto seg = e.find("segment");
    if (seg == e.end() || !seg->is_array() || seg->size() < 2 || !(*seg)[0].is_number() || !(*seg)[1].is_number())
        return;
    SponsorBlock::Segment s;
    s.startMs = secondsToMs((*seg)[0].get<double>());
    s.endMs = secondsToMs((*seg)[1].get<double>());
    s.category = stringField(e, "category");
    if (const auto d = e.find("videoDuration"); d != e.end() && d->is_number() && d->get<double>() > 0)
        s.videoDurationMs = secondsToMs(d->get<double>());
    out.push_back(std::move(s));
}

std::vector<SponsorBlock::Segment> keepCategories(std::vector<SponsorBlock::Segment> segs,
                                                  const std::vector<std::string>& categories) {
    std::erase_if(segs, [&](const SponsorBlock::Segment& s) {
        return std::find(categories.begin(), categories.end(), s.category) == categories.end();
    });
    return segs;
}

bool sameSegments(const std::vector<SponsorBlock::Segment>& a, const std::vector<SponsorBlock::Segment>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.startMs == y.startMs && x.endMs == y.endMs && x.category == y.category;
    });
}

} // namespace

std::string SponsorBlock::categoriesKey(const std::vector<std::string>& cats) {
    std::string key = "c:";   // never empty, so "" can mean "not requested yet"
    for (const auto& c : cats) {
        key += c;
        key.push_back(',');
    }
    return key;
}

std::string SponsorBlock::segmentsToJson(const std::vector<Segment>& raw) {
    nlohmann::json j = nlohmann::json::array();
    for (const auto& s : raw) j.push_back({s.startMs, s.endMs, s.category, s.videoDurationMs});
    return j.dump();
}

std::vector<SponsorBlock::Segment> SponsorBlock::segmentsFromJson(std::string_view text) {
    std::vector<Segment> out;
    const auto j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (!j.is_array()) return out;
    for (const auto& e : j) {
        if (!e.is_array() || e.size() < 4 || !e[0].is_number_integer() || !e[1].is_number_integer() || !e[2].is_string() ||
            !e[3].is_number_integer())
            return {};
        out.push_back({e[0].get<int64_t>(), e[1].get<int64_t>(), e[2].get<std::string>(), e[3].get<int64_t>()});
    }
    return out;
}

SponsorBlock::SponsorBlock() : categories(defaultCategories()) {}
SponsorBlock::~SponsorBlock() = default;   // life_ dies with us: an in-flight lookup's result is dropped

std::vector<std::string> SponsorBlock::defaultCategories() {
    return {"music_offtopic", "sponsor", "selfpromo", "interaction"};
}

// --- UI-thread API ----------------------------------------------------------------------------------------

void SponsorBlock::setVideo(const std::string& videoId, int64_t videoDurationMs) {
    if (!videoId.empty() && videoId == videoId_) return;   // same video: keep segments + armed state
    life_.renew();                                          // drop the previous video's lookup result
    videoId_ = videoId;
    videoDurationMs_ = std::max<int64_t>(0, videoDurationMs);
    requestKey_.clear();
    segments_.clear();
    armed_.clear();
    lastSkipped_ = -1;
    lastPos_ = -1;
    state_ = State::Idle;
    ensureFetched();
}

void SponsorBlock::ensureFetched() {
    if (!enabled || videoId_.empty()) return;
    const std::string cats = categoriesKey(categories);
    if (cats == requestKey_) return;   // loaded, in flight or failed for exactly this configuration
    life_.renew();
    requestKey_ = cats;
    segments_.clear();
    armed_.clear();
    lastSkipped_ = -1;
    if (categories.empty()) {
        state_ = State::Ready;
        return;
    }
    std::string key = videoId_ + '\n' + cats;
    if (const auto* hit = findCache(key)) {
        apply(*hit);
        state_ = State::Ready;
        return;
    }
    // A copy from an earlier session (a cached song): skips right away, also offline; the lookup refreshes it.
    bool fromStore = false;
    if (stored)
        if (const auto json = stored(videoId_, cats)) {
            apply(segmentsFromJson(*json));
            fromStore = true;
            ST_LOG_INFO("sponsorblock", "{}: {} stored segment(s) to skip", videoId_, segments_.size());
        }
    state_ = fromStore ? State::Ready : State::Loading;
    st::async(
        Priority::High, life_.ref(),
        [id = videoId_, wanted = categories] { return fetchSegments(id, wanted, true); },
        [this, id = videoId_, key = std::move(key), cats, fromStore](Result<std::vector<Segment>> r) {
            if (id != videoId_) return;   // belt and braces: renew() already guards this
            if (!r) {
                ST_LOG_WARN("sponsorblock", "lookup failed for {}: {}{}", id, r.errorMessage(), fromStore ? " (the stored segments stay)" : "");
                if (fromStore) return;   // Ready with the stored ones; no retry loop
                state_ = State::Failed;
                failedAtMs_ = steadyNowMs();
                return;
            }
            // Unchanged stored segments keep their armed state (one the user seeked back into stays unskipped).
            if (!fromStore || !sameSegments(normalize(*r, videoDurationMs_), segments_)) apply(*r);
            if (onFetched) onFetched(id, cats, segmentsToJson(*r));
            storeCache(key, std::move(*r));
            state_ = State::Ready;
            ST_LOG_INFO("sponsorblock", "{}: {} segment(s) to skip", id, segments_.size());
        });
}

void SponsorBlock::apply(const std::vector<Segment>& raw) {
    segments_ = normalize(raw, videoDurationMs_);
    armed_.assign(segments_.size(), 1);
    lastSkipped_ = -1;
}

void SponsorBlock::setSegments(std::vector<Segment> raw) {
    life_.renew();
    requestKey_ = categoriesKey(categories);   // counts as loaded: check() won't start a lookup
    apply(raw);
    lastPos_ = -1;
    state_ = State::Ready;
}

std::optional<int64_t> SponsorBlock::check(int64_t positionMs) {
    const int64_t last = lastPos_;
    lastPos_ = positionMs;
    if (!enabled) return std::nullopt;
    if (state_ == State::Failed && steadyNowMs() - failedAtMs_ >= kRetryAfterMs) requestKey_.clear();
    ensureFetched();
    if (segments_.empty()) return std::nullopt;

    // Re-arm skipped segments the playhead has come back in front of (seek back, restart, repeat-one).
    const bool jumpedBack = last >= 0 && positionMs < last - kBackJumpMs;
    for (size_t i = 0; i < segments_.size(); ++i) {
        if (armed_[i]) continue;
        const Segment& s = segments_[i];
        if (positionMs < s.startMs - kRearmLeadMs || (jumpedBack && positionMs <= s.startMs + kRestartWindowMs))
            armed_[i] = 1;
    }
    // 0 is what Player reports while tracks switch (possibly for the NEXT video): never act on it.
    if (positionMs <= 0) return std::nullopt;

    for (size_t i = 0; i < segments_.size(); ++i) {
        const Segment& s = segments_[i];
        if (positionMs < s.startMs) break;   // sorted and non-overlapping
        if (positionMs >= s.endMs || !armed_[i]) continue;
        armed_[i] = 0;
        if (s.endMs - positionMs < kMinRemainingMs) return std::nullopt;
        lastSkipped_ = static_cast<int>(i);
        ST_LOG_INFO("sponsorblock", "skipping {} {} -> {} ms", s.category, positionMs, s.endMs);
        return s.endMs;
    }
    return std::nullopt;
}

std::vector<SponsorBlock::Segment> SponsorBlock::knownSegments(const std::string& videoId, int64_t videoDurationMs) const {
    if (!enabled || videoId.empty()) return {};
    if (videoId == videoId_ && state_ == State::Ready) return segments_;
    if (const auto* hit = findCache(videoId + '\n' + categoriesKey(categories))) return normalize(*hit, videoDurationMs);
    if (stored)
        if (const auto json = stored(videoId, categoriesKey(categories))) return normalize(segmentsFromJson(*json), videoDurationMs);
    return {};
}

const SponsorBlock::Segment* SponsorBlock::lastSkipped() const {
    return lastSkipped_ >= 0 && lastSkipped_ < static_cast<int>(segments_.size()) ? &segments_[lastSkipped_] : nullptr;
}

const std::vector<SponsorBlock::Segment>* SponsorBlock::findCache(const std::string& key) const {
    for (const auto& e : cache_)
        if (e.key == key) return &e.raw;
    return nullptr;
}

void SponsorBlock::storeCache(std::string key, std::vector<Segment> raw) {
    std::erase_if(cache_, [&](const CacheEntry& e) { return e.key == key; });
    cache_.push_back({std::move(key), std::move(raw)});
    if (cache_.size() > kCacheSize) cache_.erase(cache_.begin());
}

// --- pure helpers / network ---------------------------------------------------------------------------------

std::vector<SponsorBlock::Segment> SponsorBlock::parseResponse(std::string_view json, const std::string& videoId) {
    const auto j = nlohmann::json::parse(json.begin(), json.end());   // throws on malformed input
    if (!j.is_array()) throw std::runtime_error("SponsorBlock: unexpected response shape");
    std::vector<Segment> out;
    for (const auto& e : j) {
        if (!e.is_object()) continue;
        if (const auto v = e.find("videoID"); v != e.end()) {   // hash-prefix shape: one entry per video
            if (!v->is_string() || v->get_ref<const std::string&>() != videoId) continue;
            if (const auto segs = e.find("segments"); segs != e.end() && segs->is_array())
                for (const auto& s : *segs) parseSegment(s, out);
            continue;
        }
        parseSegment(e, out);   // direct shape
    }
    return out;
}

std::vector<SponsorBlock::Segment> SponsorBlock::normalize(std::vector<Segment> segments, int64_t videoDurationMs) {
    std::vector<Segment> valid;
    valid.reserve(segments.size());
    for (auto& s : segments) {
        s.startMs = std::max<int64_t>(0, s.startMs);
        if (s.endMs <= s.startMs) continue;
        if (videoDurationMs > 0 && s.videoDurationMs > 0 &&
            std::llabs(s.videoDurationMs - videoDurationMs) > kDurationToleranceMs)
            continue;   // submitted for a different cut of the video: its timestamps can't be trusted
        valid.push_back(std::move(s));
    }
    std::sort(valid.begin(), valid.end(), [](const Segment& a, const Segment& b) {
        return a.startMs != b.startMs ? a.startMs < b.startMs : a.endMs > b.endMs;
    });
    std::vector<Segment> merged;
    for (auto& s : valid) {
        if (!merged.empty() && s.startMs <= merged.back().endMs + kMergeGapMs) {
            Segment& m = merged.back();
            m.endMs = std::max(m.endMs, s.endMs);
            if (m.videoDurationMs == 0) m.videoDurationMs = s.videoDurationMs;
        } else {
            merged.push_back(std::move(s));
        }
    }
    std::erase_if(merged, [](const Segment& s) { return s.endMs - s.startMs < kMinSegmentMs; });
    return merged;
}

std::string SponsorBlock::sha256Hex(std::string_view data) {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    unsigned char digest[CC_SHA256_DIGEST_LENGTH]{};
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), digest);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(sizeof(digest) * 2);
    for (unsigned char b : digest) {
        out += hex[b >> 4];
        out += hex[b & 0xF];
    }
    return out;
#elif !defined(_WIN32)
    gchar* hexDigest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, reinterpret_cast<const guchar*>(data.data()), data.size());
    if (!hexDigest) throw std::runtime_error("SHA-256 (GLib) failed");
    std::string out(hexDigest);   // lower-case hex, like the CNG branch
    g_free(hexDigest);
    return out;
#else
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("BCryptOpenAlgorithmProvider(SHA256) failed");
    unsigned char digest[32]{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    NTSTATUS st = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    if (st >= 0) {
        static char empty = 0;
        char* in = data.empty() ? &empty : const_cast<char*>(data.data());
        st = BCryptHashData(hash, reinterpret_cast<PUCHAR>(in), static_cast<ULONG>(data.size()), 0);
        if (st >= 0) st = BCryptFinishHash(hash, digest, static_cast<ULONG>(sizeof digest), 0);
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) throw std::runtime_error("SHA-256 (CNG) failed");
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned char b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 15]);
    }
    return out;
#endif
}

std::vector<SponsorBlock::Segment> SponsorBlock::fetchSegments(const std::string& videoId,
                                                               const std::vector<std::string>& categories,
                                                               bool hashPrefix) {
    if (videoId.empty() || categories.empty()) return {};
    const std::string query = "categories=" + http::urlEncode(nlohmann::json(categories).dump()) +
                              "&actionTypes=" + http::urlEncode(R"(["skip"])");
    const http::Headers headers{{"Accept", "application/json"}};

    if (hashPrefix) {
        // k-anonymity: only 4 hex chars of the hash leave the machine; ~0.002% of all videos share them.
        // No fallback to the direct lookup on errors: that would send the full video id (the Settings copy
        // promises it is never sent). A failed lookup is retried later by the caller instead.
        const auto r = http::get(std::string(kApi) + "/" + sha256Hex(videoId).substr(0, 4) + "?" + query, headers);
        if (r.statusCode == 404) return {};   // nothing in this bucket for these categories
        if (!r.isSuccessStatusCode()) throw std::runtime_error(std::format("SponsorBlock HTTP {}", r.statusCode));
        return keepCategories(parseResponse(r.body, videoId), categories);
    }
    const auto r = http::get(std::string(kApi) + "?videoID=" + http::urlEncode(videoId) + "&" + query, headers);
    if (r.statusCode == 404) return {};   // "Not Found" = the video has no segments
    if (!r.isSuccessStatusCode()) throw std::runtime_error(std::format("SponsorBlock HTTP {}", r.statusCode));
    return keepCategories(parseResponse(r.body, videoId), categories);
}

} // namespace st::app
