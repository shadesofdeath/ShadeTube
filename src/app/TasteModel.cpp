// Öğrenen öneriler: the pure model (see TasteModel.h).
#include "app/TasteModel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace st::app::taste {

namespace {

constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
constexpr float kMaxWeight = 6.f;

// splitmix64: a small, fast, seedable generator (the same sequence on every platform, unlike std:: distributions).
struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ull) {}
    uint64_t next() {
        uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }   // [0, 1)
    size_t below(size_t n) { return n ? static_cast<size_t>(next() % n) : 0; }
};

uint64_t fnv(const std::string& s, uint64_t basis = 1469598103934665603ull) {
    uint64_t h = basis;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

float sigmoid(float z) {
    if (z > 30.f) return 1.f;
    if (z < -30.f) return 0.f;
    return 1.f / (1.f + std::exp(-z));
}

float dot(const float* a, const float* b) {
    float s = 0.f;
    for (int i = 0; i < kDim; ++i) s += a[i] * b[i];
    return s;
}

void normalize(float* v) {
    const float n = std::sqrt(dot(v, v));
    if (n > 1e-12f)
        for (int i = 0; i < kDim; ++i) v[i] /= n;
}

double decay(int64_t now, int64_t at) {
    const double days = std::max<double>(0.0, static_cast<double>(now - at) / 86400.0);
    return std::pow(0.5, days / Profile::kHalfLifeDays);
}

int hourUtc(int64_t t) {
    const int64_t s = ((t % 86400) + 86400) % 86400;
    return static_cast<int>(s / 3600);
}

} // namespace

// ---- Input ------------------------------------------------------------------------------------------------------------

bool isStream(int64_t listenedMs, int64_t durationMs) {
    if (durationMs > 0 && durationMs < kShortTrackMs) return listenedMs >= durationMs / 2;
    return listenedMs >= kStreamMs;
}

int daypartOf(int localHour) {
    if (localHour < 6) return 0;
    if (localHour < 12) return 1;
    if (localHour < 18) return 2;
    return 3;
}

// ---- Feedback ---------------------------------------------------------------------------------------------------------

const char* outcomeName(Outcome o) {
    switch (o) {
    case Outcome::Complete: return "complete";
    case Outcome::Skip: return "skip";
    case Outcome::Partial: return "partial";
    case Outcome::Like: return "like";
    case Outcome::Block: return "block";
    }
    return "complete";
}

std::optional<Outcome> outcomeFromName(const std::string& s) {
    for (Outcome o : {Outcome::Complete, Outcome::Skip, Outcome::Partial, Outcome::Like, Outcome::Block})
        if (s == outcomeName(o)) return o;
    return std::nullopt;
}

std::optional<Outcome> classify(int64_t furthestMs, int64_t listenedMs, int64_t durationMs) {
    if (listenedMs < 1'000 && furthestMs < 1'000) return std::nullopt;   // never really audible (an error, a jump)
    if (durationMs > 0) {
        // Reached the end: the last 10 s, or 85 % of the song (outros, fade-outs, SponsorBlock cutting the tail).
        if (furthestMs >= durationMs - 10'000 || furthestMs * 100 >= durationMs * 85) return Outcome::Complete;
        if (!isStream(listenedMs, durationMs)) return Outcome::Skip;
        return Outcome::Partial;
    }
    if (!isStream(listenedMs, 0)) return Outcome::Skip;
    return listenedMs >= 150'000 ? Outcome::Complete : Outcome::Partial;
}

Label labelOf(Outcome o, bool picked, float heardShare) {
    const float who = picked ? 1.f : kUserPickWeight;
    switch (o) {
    case Outcome::Complete: return {1.f, who};
    case Outcome::Like: return {1.f, 2.f};
    case Outcome::Skip: return {0.f, who};
    case Outcome::Block: return {0.f, 3.f};
    case Outcome::Partial: return heardShare < 0.5f ? Label{0.f, 0.3f * who} : Label{0.f, 0.f};
    }
    return {};
}

// ---- Embeddings -------------------------------------------------------------------------------------------------------

float cosine(const float* a, const float* b) {
    const float na = std::sqrt(dot(a, a)), nb = std::sqrt(dot(b, b));
    if (na < 1e-12f || nb < 1e-12f) return 0.f;
    return dot(a, b) / (na * nb);
}

bool Embeddings::artistVector(const std::string& artist, float* out) const {
    if (artist.empty()) return false;
    const auto it = artistIndex.find(artist);
    if (it == artistIndex.end() || artistPlays[it->second] == 0) return false;
    std::copy_n(&artists[static_cast<size_t>(it->second) * kDim], kDim, out);
    return true;
}

bool Embeddings::vectorOf(const std::string& trackKey, const std::string& artist, float* out) const {
    const auto t = trackKey.empty() ? trackIndex.end() : trackIndex.find(trackKey);
    const bool own = t != trackIndex.end() && trackPlays[t->second] > 0;
    float a[kDim];
    bool hasArtist = artistVector(artist, a);
    if (!hasArtist && own && trackArtist[t->second] != kNone && artistPlays[trackArtist[t->second]] > 0) {
        std::copy_n(&artists[static_cast<size_t>(trackArtist[t->second]) * kDim], kDim, a);
        hasArtist = true;
    }
    if (own) {
        const float* v = &tracks[static_cast<size_t>(t->second) * kDim];
        const float alpha = hasArtist ? std::min(1.f, static_cast<float>(trackPlays[t->second]) / kTrustPlays) : 1.f;
        for (int i = 0; i < kDim; ++i) out[i] = alpha * v[i] + (1.f - alpha) * (hasArtist ? a[i] : 0.f);
        normalize(out);
        return true;
    }
    if (hasArtist) {
        std::copy_n(a, kDim, out);
        return true;
    }
    return false;
}

Embeddings train(const History& h, const TrainOptions& opt) {
    Embeddings e;
    const size_t total = h.listens.size();
    const size_t from = total > kMaxTrainListens ? total - kMaxTrainListens : 0;
    if (total - from < kMinListens) return e;

    // One vocabulary for songs and artists (one space: a song can be compared with an artist).
    std::vector<uint32_t> songToken(h.tracks.size(), kNone), artistToken(h.tracks.size(), kNone);
    std::vector<uint32_t> tokenPlays;
    std::vector<bool> tokenIsArtist;
    std::unordered_map<std::string, uint32_t> artistTok;
    auto addToken = [&](bool artist) {
        tokenPlays.push_back(0);
        tokenIsArtist.push_back(artist);
        return static_cast<uint32_t>(tokenPlays.size() - 1);
    };
    for (size_t i = from; i < total; ++i) {
        const uint32_t t = h.listens[i].track;
        if (t >= h.tracks.size()) continue;
        const auto& song = h.tracks[t];
        if (song.key.empty()) continue;
        if (songToken[t] == kNone) {
            // Two history entries can share a key (merged sources): one token.
            const auto it = e.trackIndex.find(song.key);
            if (it != e.trackIndex.end()) {
                songToken[t] = it->second;
            } else {
                songToken[t] = addToken(false);
                e.trackIndex.emplace(song.key, songToken[t]);
            }
            if (!song.artist.empty()) {
                const auto at = artistTok.find(song.artist);
                artistToken[t] = at != artistTok.end() ? at->second : artistTok.emplace(song.artist, addToken(true)).first->second;
            }
        }
    }

    // Sessions: the streams in order (song + artist token), and the skips as negatives of the stream before them.
    struct Item {
        uint32_t song, artist;
    };
    std::vector<std::vector<Item>> sessions;
    std::vector<std::pair<uint32_t, uint32_t>> skipNegatives;   // (stream before, skipped song)
    int64_t lastEnd = std::numeric_limits<int64_t>::min() / 2;
    for (size_t i = from; i < total; ++i) {
        const Listen& l = h.listens[i];
        if (l.track >= h.tracks.size() || songToken[l.track] == kNone) continue;
        if (sessions.empty() || l.at - lastEnd > kSessionGapS) sessions.emplace_back();
        lastEnd = std::max(lastEnd, l.at + l.listenedMs / 1000);
        auto& s = sessions.back();
        if (isStream(l.listenedMs, h.tracks[l.track].durationMs)) {
            s.push_back({songToken[l.track], artistToken[l.track]});
            ++tokenPlays[songToken[l.track]];
            if (artistToken[l.track] != kNone) ++tokenPlays[artistToken[l.track]];
        } else if (!s.empty() && s.back().song != songToken[l.track]) {
            skipNegatives.emplace_back(s.back().song, songToken[l.track]);
        }
    }
    std::erase_if(sessions, [](const auto& s) { return s.size() < 2; });
    e.sessions = sessions.size();

    const size_t vocab = tokenPlays.size();
    // Negative sampling: tokens by plays^0.75 (word2vec's table).
    std::vector<uint32_t> table;
    {
        double norm = 0.0;
        for (uint32_t p : tokenPlays) norm += std::pow(static_cast<double>(p), 0.75);
        const size_t size = std::clamp<size_t>(vocab * 50, 1'000, 2'000'000);
        if (norm > 0.0) {
            table.reserve(size);
            for (uint32_t t = 0; t < vocab; ++t) {
                const size_t n = static_cast<size_t>(std::round(std::pow(static_cast<double>(tokenPlays[t]), 0.75) / norm * size));
                table.insert(table.end(), n, t);
            }
        }
    }

    Rng rng(opt.seed);
    std::vector<float> in(vocab * kDim), out(vocab * kDim, 0.f);
    for (auto& v : in) v = static_cast<float>((rng.unit() - 0.5) / kDim);

    size_t pairsPerEpoch = 0;
    for (const auto& s : sessions) pairsPerEpoch += s.size() * static_cast<size_t>(2 * opt.window);
    const int epochs = opt.epochs > 0 ? opt.epochs
                                      : static_cast<int>(std::clamp<size_t>(600'000 / std::max<size_t>(pairsPerEpoch, 1), 3, 15));
    const size_t steps = std::max<size_t>(1, pairsPerEpoch * static_cast<size_t>(epochs));
    size_t step = 0;
    float grad[kDim];

    // One skip-gram step: `center` towards `context` (label 1) and away from `negatives` random tokens.
    auto learn = [&](uint32_t center, uint32_t context, float lr, bool sampleNegatives, float label = 1.f) {
        float* v = &in[static_cast<size_t>(center) * kDim];
        std::fill_n(grad, kDim, 0.f);
        auto pair = [&](uint32_t target, float y) {
            float* u = &out[static_cast<size_t>(target) * kDim];
            const float g = lr * (y - sigmoid(dot(v, u)));
            for (int i = 0; i < kDim; ++i) {
                grad[i] += g * u[i];
                u[i] += g * v[i];
            }
        };
        pair(context, label);
        if (sampleNegatives && !table.empty())
            for (int n = 0; n < opt.negatives; ++n) {
                const uint32_t neg = table[rng.below(table.size())];
                if (neg != context && neg != center) pair(neg, 0.f);
            }
        for (int i = 0; i < kDim; ++i) v[i] += grad[i];
        ++e.pairs;
    };

    for (int epoch = 0; epoch < epochs; ++epoch) {
        for (const auto& s : sessions) {
            for (size_t i = 0; i < s.size(); ++i) {
                const float lr = opt.learningRate * std::max(0.1f, 1.f - static_cast<float>(step) / static_cast<float>(steps));
                const size_t lo = i >= static_cast<size_t>(opt.window) ? i - static_cast<size_t>(opt.window) : 0;
                const size_t hi = std::min(s.size() - 1, i + static_cast<size_t>(opt.window));
                // The song and its own artist belong together.
                if (s[i].artist != kNone) {
                    learn(s[i].song, s[i].artist, lr, true);
                    learn(s[i].artist, s[i].song, lr, true);
                }
                for (size_t j = lo; j <= hi; ++j) {
                    if (j == i) continue;
                    ++step;
                    if (s[j].song != s[i].song) learn(s[i].song, s[j].song, lr, true);
                    if (s[i].artist != kNone && s[j].artist != kNone && s[j].artist != s[i].artist)
                        learn(s[i].artist, s[j].artist, lr, true);
                    if (s[j].artist != kNone && s[j].artist != s[i].artist) learn(s[i].song, s[j].artist, lr, false);
                }
            }
        }
        // A skip right after a song: that pair does not go together.
        const float lr = opt.learningRate * 0.5f;
        for (const auto& [before, skipped] : skipNegatives) learn(before, skipped, lr, false, 0.f);
    }

    // Split the shared space back into songs and artists (unit vectors).
    e.tracks.assign(e.trackIndex.size() * kDim, 0.f);
    e.trackPlays.assign(e.trackIndex.size(), 0);
    e.trackArtist.assign(e.trackIndex.size(), kNone);
    std::vector<uint32_t> tokenToTrack(vocab, kNone), tokenToArtist(vocab, kNone);
    {
        uint32_t n = 0;
        for (auto& [key, tok] : e.trackIndex) {
            tokenToTrack[tok] = n;
            tok = n++;
        }
    }
    for (const auto& [name, tok] : artistTok) {
        const uint32_t n = static_cast<uint32_t>(e.artistIndex.size());
        e.artistIndex.emplace(name, n);
        tokenToArtist[tok] = n;
    }
    e.artists.assign(e.artistIndex.size() * kDim, 0.f);
    e.artistPlays.assign(e.artistIndex.size(), 0);
    for (uint32_t tok = 0; tok < vocab; ++tok) {
        const bool artist = tokenIsArtist[tok];
        const uint32_t n = artist ? tokenToArtist[tok] : tokenToTrack[tok];
        float* dst = artist ? &e.artists[static_cast<size_t>(n) * kDim] : &e.tracks[static_cast<size_t>(n) * kDim];
        std::copy_n(&in[static_cast<size_t>(tok) * kDim], kDim, dst);
        normalize(dst);
        (artist ? e.artistPlays[n] : e.trackPlays[n]) = tokenPlays[tok];
    }
    for (size_t t = 0; t < h.tracks.size(); ++t)
        if (songToken[t] != kNone && artistToken[t] != kNone)
            e.trackArtist[tokenToTrack[songToken[t]]] = tokenToArtist[artistToken[t]];
    return e;
}

// ---- Profile ----------------------------------------------------------------------------------------------------------

Profile buildProfile(const History& h, const Embeddings& e, const std::vector<std::string>& likedKeys, int64_t now,
                     const LocalHour& hour) {
    Profile p;
    p.builtAt = now;
    p.liked.insert(likedKeys.begin(), likedKeys.end());
    p.liked.erase(std::string{});
    std::array<double, kDim> sum{};
    double weight = 0.0;
    float v[kDim];
    // A song's vector once per distinct history entry, not per play.
    std::vector<int8_t> hasVec(h.tracks.size(), -1);
    std::vector<float> vecs;
    std::vector<uint32_t> vecAt(h.tracks.size(), kNone);
    for (const Listen& l : h.listens) {
        if (l.track >= h.tracks.size()) continue;
        const auto& song = h.tracks[l.track];
        if (song.key.empty()) continue;
        const double d = decay(now, l.at);
        auto& ts = p.tracks[song.key];
        Profile::Stat* as = song.artist.empty() ? nullptr : &p.artists[song.artist];
        ++ts.plays;
        if (as) ++as->plays;
        if (!isStream(l.listenedMs, song.durationMs)) {
            ts.skips += static_cast<float>(d);
            if (as) as->skips += static_cast<float>(d);
            continue;
        }
        const int part = daypartOf(hour ? hour(l.at) : hourUtc(l.at));
        ts.streams += static_cast<float>(d);
        ts.last = std::max(ts.last, l.at);
        ts.daypart[static_cast<size_t>(part)] += static_cast<float>(d);
        if (as) {
            as->streams += static_cast<float>(d);
            as->last = std::max(as->last, l.at);
            as->daypart[static_cast<size_t>(part)] += static_cast<float>(d);
        }
        p.daypartAll[static_cast<size_t>(part)] += static_cast<float>(d);
        if (hasVec[l.track] < 0) {
            hasVec[l.track] = e.vectorOf(song.key, song.artist, v) ? 1 : 0;
            if (hasVec[l.track]) {
                vecAt[l.track] = static_cast<uint32_t>(vecs.size() / kDim);
                vecs.insert(vecs.end(), v, v + kDim);
            }
        }
        if (hasVec[l.track] == 1) {
            const float* sv = &vecs[static_cast<size_t>(vecAt[l.track]) * kDim];
            for (int i = 0; i < kDim; ++i) sum[static_cast<size_t>(i)] += d * sv[i];
            weight += d;
        }
    }
    for (const auto& [name, s] : p.artists) p.maxArtistStreams = std::max(p.maxArtistStreams, s.streams);
    if (weight > 0.0) {
        for (int i = 0; i < kDim; ++i) p.longTerm[static_cast<size_t>(i)] = static_cast<float>(sum[static_cast<size_t>(i)] / weight);
        normalize(p.longTerm.data());
        p.hasLongTerm = true;
    }
    return p;
}

// ---- Features ---------------------------------------------------------------------------------------------------------

const char* featureName(Feature f) {
    switch (f) {
    case SimNow: return "simNow";
    case SimLong: return "simLong";
    case SimPrev: return "simPrev";
    case ArtistAffinity: return "artistAffinity";
    case ArtistSkip: return "artistSkip";
    case TrackHeard: return "trackHeard";
    case TrackFresh: return "trackFresh";
    case TrackSkip: return "trackSkip";
    case Daypart: return "daypart";
    case Liked: return "liked";
    case Popularity: return "popularity";
    case SourceRank: return "sourceRank";
    case Unknown: return "unknown";
    case SameArtistPrev: return "sameArtistPrev";
    case SrcRadio: return "srcRadio";
    case SrcSimilar: return "srcSimilar";
    case SrcFamiliar: return "srcFamiliar";
    case kFeatures: break;
    }
    return "";
}

namespace {

// What every candidate of one ranking is compared with, worked out once.
struct Prepared {
    std::array<float, kDim> now{}, prev{};
    bool hasNow = false, hasPrev = false;
    std::string prevArtist;
};

Prepared prepare(const Context& ctx, const Embeddings& e) {
    Prepared pr;
    const size_t n = ctx.recent.size();
    const size_t from = n > kRecent ? n - kRecent : 0;
    std::array<double, kDim> sum{};
    double w = 0.0;
    float v[kDim];
    for (size_t i = from; i < n; ++i) {
        if (!e.vectorOf(ctx.recent[i].first, ctx.recent[i].second, v)) continue;
        const double weight = static_cast<double>(i - from + 1);   // the newest counts most
        for (int k = 0; k < kDim; ++k) sum[static_cast<size_t>(k)] += weight * v[k];
        w += weight;
        if (i == n - 1) {
            std::copy_n(v, kDim, pr.prev.data());
            pr.hasPrev = true;
        }
    }
    if (w > 0.0) {
        for (int k = 0; k < kDim; ++k) pr.now[static_cast<size_t>(k)] = static_cast<float>(sum[static_cast<size_t>(k)] / w);
        normalize(pr.now.data());
        pr.hasNow = true;
    }
    if (n > 0) pr.prevArtist = ctx.recent.back().second;
    return pr;
}

Vec featuresWith(const Candidate& c, const Context& ctx, const Profile& p, const Embeddings& e, const Prepared& pr,
                 const float* vec, bool hasVec) {
    Vec x{};
    if (hasVec) {
        if (pr.hasNow) x[SimNow] = cosine(vec, pr.now.data());
        if (p.hasLongTerm) x[SimLong] = cosine(vec, p.longTerm.data());
        if (pr.hasPrev) x[SimPrev] = cosine(vec, pr.prev.data());
    } else {
        x[Unknown] = 1.f;
    }
    const auto a = c.artist.empty() ? p.artists.end() : p.artists.find(c.artist);
    if (a != p.artists.end()) {
        const auto& s = a->second;
        if (p.maxArtistStreams > 0.f)
            x[ArtistAffinity] = std::clamp(std::log1p(s.streams) / std::log1p(p.maxArtistStreams), 0.f, 1.f);
        x[ArtistSkip] = (s.skips + 0.5f) / (s.streams + s.skips + 2.f);
        if (ctx.daypart >= 0 && ctx.daypart < 4) {
            const float mine = std::accumulate(s.daypart.begin(), s.daypart.end(), 0.f);
            const float all = std::accumulate(p.daypartAll.begin(), p.daypartAll.end(), 0.f);
            if (mine > 0.f && all > 0.f) {
                // Shrunk towards the user's own mix while the artist has few streams.
                const float share = s.daypart[static_cast<size_t>(ctx.daypart)] / mine;
                const float base = p.daypartAll[static_cast<size_t>(ctx.daypart)] / all;
                const float trust = mine / (mine + 3.f);
                x[Daypart] = std::clamp(trust * (share - base) * 2.f, -1.f, 1.f);
            }
        }
    } else {
        x[ArtistSkip] = 0.25f;   // the smoothed rate of an artist never heard
    }
    if (const auto t = c.key.empty() ? p.tracks.end() : p.tracks.find(c.key); t != p.tracks.end()) {
        const auto& s = t->second;
        x[TrackHeard] = std::min(1.f, s.streams / 3.f);
        if (s.last > 0 && ctx.now > 0) {
            const float days = static_cast<float>(ctx.now - s.last) / 86400.f;
            if (days < 3.f) x[TrackFresh] = 1.f - std::max(0.f, days) / 3.f;
        }
        x[TrackSkip] = (s.skips + 0.25f) / (s.streams + s.skips + 1.f);
    }
    x[Liked] = p.liked.contains(c.key) ? 1.f : 0.f;
    if (c.listenCount > 0) x[Popularity] = std::min(1.f, static_cast<float>(std::log10(1.0 + static_cast<double>(c.listenCount)) / 7.0));
    if (c.rank >= 0 && c.sourceSize > 0)
        x[SourceRank] = c.sourceSize == 1 ? 1.f : 1.f - static_cast<float>(std::min(c.rank, c.sourceSize - 1)) / static_cast<float>(c.sourceSize - 1);
    x[SameArtistPrev] = !c.artist.empty() && c.artist == pr.prevArtist ? 1.f : 0.f;
    x[SrcRadio] = c.source == Source::Radio ? 1.f : 0.f;
    x[SrcSimilar] = c.source == Source::Similar ? 1.f : 0.f;
    x[SrcFamiliar] = c.source == Source::Familiar ? 1.f : 0.f;
    return x;
}

} // namespace

Vec features(const Candidate& c, const Context& ctx, const Profile& p, const Embeddings& e) {
    const Prepared pr = prepare(ctx, e);
    float v[kDim];
    const bool has = e.vectorOf(c.key, c.artist, v);
    return featuresWith(c, ctx, p, e, pr, v, has);
}

// ---- Model ------------------------------------------------------------------------------------------------------------

const Vec& Model::priorWeights() {
    static const Vec w = [] {
        Vec v{};
        v[SimNow] = 1.6f;
        v[SimLong] = 0.8f;
        v[SimPrev] = 0.6f;
        v[ArtistAffinity] = 1.0f;
        v[ArtistSkip] = -2.0f;
        v[TrackHeard] = 0.3f;
        v[TrackFresh] = -0.8f;
        v[TrackSkip] = -1.5f;
        v[Daypart] = 0.8f;
        v[Liked] = 0.8f;
        v[Popularity] = 0.2f;
        v[SourceRank] = 0.8f;
        v[Unknown] = -0.2f;
        v[SameArtistPrev] = -0.6f;
        v[SrcRadio] = 0.2f;
        v[SrcSimilar] = 0.0f;
        v[SrcFamiliar] = 0.1f;
        return v;
    }();
    return w;
}

Model Model::prior() {
    Model m;
    m.w = priorWeights();
    m.b = 0.f;
    return m;
}

float Model::predict(const Vec& x) const {
    float z = b;
    for (int i = 0; i < kFeatures; ++i) z += w[static_cast<size_t>(i)] * x[static_cast<size_t>(i)];
    return sigmoid(z);
}

void Model::update(const Vec& x, float y, float weight, float learningRate, float l2) {
    if (weight <= 0.f) return;
    const float p = predict(x);
    const float g = (y - p) * weight;
    const Vec& pw = priorWeights();
    for (size_t i = 0; i < static_cast<size_t>(kFeatures); ++i)
        w[i] = std::clamp(w[i] + learningRate * (g * x[i] - l2 * (w[i] - pw[i])), -kMaxWeight, kMaxWeight);
    b = std::clamp(b + learningRate * (g - l2 * b), -kMaxWeight, kMaxWeight);
    const double pc = std::clamp(static_cast<double>(p), 1e-6, 1.0 - 1e-6);
    const double l = -(y * std::log(pc) + (1.0 - y) * std::log(1.0 - pc));
    loss = updates == 0 ? l : 0.98 * loss + 0.02 * l;
    ++updates;
}

nlohmann::json Model::toJson() const {
    nlohmann::json weights = nlohmann::json::object();
    for (int i = 0; i < kFeatures; ++i) weights[featureName(static_cast<Feature>(i))] = w[static_cast<size_t>(i)];
    return {{"v", 1}, {"w", weights}, {"b", b}, {"updates", updates}, {"loss", loss},
            {"pickedHeard", pickedHeard}, {"pickedSkipped", pickedSkipped}};
}

Model Model::fromJson(const nlohmann::json& j) {
    Model m = prior();
    if (!j.is_object()) return m;
    auto num = [](const nlohmann::json& v, double fallback) { return v.is_number() ? v.get<double>() : fallback; };
    if (const auto it = j.find("w"); it != j.end() && it->is_object())
        for (int i = 0; i < kFeatures; ++i)
            if (const auto f = it->find(featureName(static_cast<Feature>(i))); f != it->end() && f->is_number()) {
                const double v = f->get<double>();
                if (std::isfinite(v)) m.w[static_cast<size_t>(i)] = std::clamp(static_cast<float>(v), -kMaxWeight, kMaxWeight);
            }
    if (const auto it = j.find("b"); it != j.end()) {
        const double v = num(*it, 0.0);
        if (std::isfinite(v)) m.b = std::clamp(static_cast<float>(v), -kMaxWeight, kMaxWeight);
    }
    auto count = [&](const char* key) -> uint64_t {
        const auto it = j.find(key);
        return it != j.end() && it->is_number_unsigned() ? it->get<uint64_t>() : 0;
    };
    m.updates = count("updates");
    m.pickedHeard = count("pickedHeard");
    m.pickedSkipped = count("pickedSkipped");
    if (const auto it = j.find("loss"); it != j.end()) {
        const double v = num(*it, 0.0);
        m.loss = std::isfinite(v) && v >= 0.0 ? v : 0.0;
    }
    return m;
}

// ---- Ranking ----------------------------------------------------------------------------------------------------------

const char* reasonName(Reason r) {
    switch (r) {
    case Reason::None: return "none";
    case Reason::Mood: return "mood";
    case Reason::Taste: return "taste";
    case Reason::Artist: return "artist";
    case Reason::Daypart: return "daypart";
    case Reason::Liked: return "liked";
    case Reason::Similar: return "similar";
    case Reason::Explore: return "explore";
    }
    return "none";
}

std::vector<Scored> rank(const std::vector<Candidate>& cands, const Context& ctx, const Profile& p, const Embeddings& e,
                         const Model& m, const RankOptions& opt) {
    const Prepared pr = prepare(ctx, e);
    const float discovery = static_cast<float>(std::clamp(ctx.discovery, 0.0, 1.0));
    const float beta = 0.04f + 0.22f * discovery;   // exploration: up to ~0.26 for an artist never heard
    struct Row {
        Scored s;
        std::array<float, kDim> vec{};
        bool hasVec = false;
    };
    std::vector<Row> rows;
    rows.reserve(cands.size());
    std::unordered_set<std::string> seen;
    for (size_t i = 0; i < cands.size(); ++i) {
        const Candidate& c = cands[i];
        if (!c.key.empty() && !seen.insert(c.key).second) continue;   // each song once (the first)
        Row r;
        r.hasVec = e.vectorOf(c.key, c.artist, r.vec.data());
        const Vec x = featuresWith(c, ctx, p, e, pr, r.vec.data(), r.hasVec);
        const float prob = m.predict(x);
        int plays = 0;
        if (const auto a = c.artist.empty() ? p.artists.end() : p.artists.find(c.artist); a != p.artists.end()) plays = a->second.plays;
        const float explore = beta / std::sqrt(1.f + static_cast<float>(plays));
        // The knob also leans towards / away from what the user knows.
        const float familiar = (0.5f - discovery) * 0.2f * (x[TrackHeard] + x[ArtistAffinity]);
        const float noise = static_cast<float>(static_cast<double>(fnv(c.key, ctx.seed ^ 0xcbf29ce484222325ull) >> 11) *
                                                   (1.0 / 9007199254740992.0) - 0.5) * 0.04f;
        r.s.index = i;
        r.s.probability = prob;
        r.s.score = prob + explore + familiar + noise;
        // Why: the largest explainable push.
        struct Why {
            Feature f;
            Reason r;
        };
        static constexpr Why kWhy[] = {{SimNow, Reason::Mood},     {SimPrev, Reason::Mood},       {SimLong, Reason::Taste},
                                       {ArtistAffinity, Reason::Artist}, {Daypart, Reason::Daypart}, {Liked, Reason::Liked},
                                       {SrcSimilar, Reason::Similar}};
        float best = 0.f;
        for (const auto& w : kWhy) {
            const float contribution = m.w[static_cast<size_t>(w.f)] * x[static_cast<size_t>(w.f)];
            if (contribution > best) {
                best = contribution;
                r.s.reason = w.r;
            }
        }
        if (explore > 0.08f && best < 0.3f) r.s.reason = Reason::Explore;
        rows.push_back(std::move(r));
    }

    // Maximal marginal relevance: each step takes the best score minus its similarity to what is already picked.
    const size_t keep = opt.keep == 0 ? rows.size() : std::min(opt.keep, rows.size());
    std::vector<Scored> outRows;
    outRows.reserve(keep);
    std::vector<float> maxSim(rows.size(), 0.f);
    std::vector<bool> taken(rows.size(), false);
    for (size_t step = 0; step < keep; ++step) {
        size_t best = rows.size();
        float bestValue = -std::numeric_limits<float>::infinity();
        for (size_t i = 0; i < rows.size(); ++i) {
            if (taken[i]) continue;
            const float value = rows[i].s.score - opt.diversity * maxSim[i];
            if (value > bestValue || (value == bestValue && best < rows.size() && rows[i].s.index < rows[best].s.index)) {
                bestValue = value;
                best = i;
            }
        }
        if (best == rows.size()) break;
        taken[best] = true;
        outRows.push_back(rows[best].s);
        const std::string& artist = cands[rows[best].s.index].artist;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (taken[i]) continue;
            float sim = 0.f;
            if (!artist.empty() && cands[rows[i].s.index].artist == artist) sim = 1.f;
            else if (rows[i].hasVec && rows[best].hasVec) sim = std::max(0.f, cosine(rows[i].vec.data(), rows[best].vec.data()));
            maxSim[i] = std::max(maxSim[i], sim);
        }
    }
    return outRows;
}

// ---- Evaluation -------------------------------------------------------------------------------------------------------

ReplayResult replay(const History& h, size_t k, size_t distractors, double trainShare, uint64_t seed, size_t maxCases) {
    ReplayResult r;
    const size_t split = static_cast<size_t>(static_cast<double>(h.listens.size()) * std::clamp(trainShare, 0.1, 0.95));
    if (split < kMinListens || split >= h.listens.size()) return r;
    History train;
    train.tracks = h.tracks;
    train.listens.assign(h.listens.begin(), h.listens.begin() + static_cast<std::ptrdiff_t>(split));
    TrainOptions opt;
    opt.seed = seed;
    const Embeddings e = taste::train(train, opt);
    const int64_t at = train.listens.back().at;
    const Profile p = buildProfile(train, e, {}, at);
    const Model m = Model::prior();

    // The songs known by the split (distractors come from them).
    std::vector<uint32_t> known;
    {
        std::vector<bool> in(h.tracks.size(), false);
        for (const Listen& l : train.listens)
            if (l.track < h.tracks.size() && !in[l.track] && !h.tracks[l.track].key.empty()) {
                in[l.track] = true;
                known.push_back(l.track);
            }
    }
    if (known.size() < distractors + 1) return r;
    Rng rng(seed * 31 + 1);
    size_t modelHits = 0, baseHits = 0;
    std::vector<std::pair<std::string, std::string>> session;
    int64_t lastEnd = std::numeric_limits<int64_t>::min() / 2;
    for (size_t i = split; i < h.listens.size() && r.cases < maxCases; ++i) {
        const Listen& l = h.listens[i];
        if (l.track >= h.tracks.size()) continue;
        const auto& song = h.tracks[l.track];
        if (l.at - lastEnd > kSessionGapS) session.clear();
        lastEnd = std::max(lastEnd, l.at + l.listenedMs / 1000);
        if (!isStream(l.listenedMs, song.durationMs) || song.key.empty()) continue;
        if (!session.empty() && session.back().first != song.key) {
            std::vector<Candidate> cands;
            cands.push_back({song.key, song.artist, Source::Other, -1, 0, 0});
            std::unordered_set<std::string> used{song.key};
            for (size_t tries = 0; cands.size() < distractors + 1 && tries < distractors * 20; ++tries) {
                const auto& d = h.tracks[known[rng.below(known.size())]];
                if (used.insert(d.key).second) cands.push_back({d.key, d.artist, Source::Other, -1, 0, 0});
            }
            // Shuffle so that ties don't favour the true song.
            for (size_t a = cands.size(); a > 1; --a) std::swap(cands[a - 1], cands[rng.below(a)]);
            Context ctx;
            ctx.recent = session;
            ctx.now = l.at;
            ctx.seed = rng.next();
            ctx.daypart = daypartOf(hourUtc(l.at));
            const auto ranked = rank(cands, ctx, p, e, m, {.keep = k});
            for (const auto& s : ranked)
                if (cands[s.index].key == song.key) {
                    ++modelHits;
                    break;
                }
            // Baseline: the artist's play count only.
            std::vector<std::pair<float, size_t>> base;
            for (size_t c = 0; c < cands.size(); ++c) {
                const auto a = p.artists.find(cands[c].artist);
                base.emplace_back(a == p.artists.end() ? 0.f : a->second.streams, c);
            }
            std::stable_sort(base.begin(), base.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            for (size_t c = 0; c < k && c < base.size(); ++c)
                if (cands[base[c].second].key == song.key) {
                    ++baseHits;
                    break;
                }
            ++r.cases;
        }
        session.emplace_back(song.key, song.artist);
    }
    if (r.cases > 0) {
        r.modelHits = static_cast<double>(modelHits) / static_cast<double>(r.cases);
        r.baselineHits = static_cast<double>(baseHits) / static_cast<double>(r.cases);
    }
    return r;
}

} // namespace st::app::taste
