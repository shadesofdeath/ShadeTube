// Developer test for the taste model ("Öğrenen öneriler", app/TasteModel), on synthetic histories (offline):
//   rules      classify() and labelOf(): complete / skip / partial, who picked the song
//   embed      songs and artists streamed in the same sessions end up close; a short history trains nothing; the same
//              seed trains the same vectors
//   profile    skips, the part of the day, liked songs, the long-term taste
//   rank       the session's mood leads, the part of the day helps, a skipped artist sinks, MMR spreads the artists,
//              every song once, a model without embeddings keeps the source's order
//   learn      online updates move the weights the way the feedback says and stay near the prior without it
//   json       round trip, tolerant reads (garbage, missing and non-finite weights)
//   replay     hit@10 beats the play-count baseline and chance on a history with structure
//   timing     60 000 plays train in time
//   taste_test
#include "app/TasteModel.h"

#include "../TestEnv.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace st::app::taste;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

constexpr int64_t kDay = 86'400;
constexpr int64_t kStart = 1'759'968'000;   // 2025-10-09 00:00 UTC

struct Lcg {
    uint64_t s;
    uint32_t next() {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(s >> 33);
    }
    int below(int n) { return static_cast<int>(next() % static_cast<uint32_t>(n)); }
};

// Three groups of five artists with ten songs each: "a" played in the morning, "b" in the evening, "c" mostly skipped
// when it comes up. Sessions keep to one group.
struct Synth {
    History h;
    std::map<std::string, uint32_t> byKey;
    uint32_t song(const std::string& group, int artist, int n) {
        const std::string a = group + std::to_string(artist);
        const std::string key = "song" + std::to_string(n) + "|" + a;
        if (const auto it = byKey.find(key); it != byKey.end()) return it->second;
        h.tracks.push_back({key, a, 200'000});
        return byKey[key] = static_cast<uint32_t>(h.tracks.size() - 1);
    }
    static std::string key(const std::string& group, int artist, int n) {
        return "song" + std::to_string(n) + "|" + group + std::to_string(artist);
    }
};

Synth makeHistory(int days, uint64_t seed = 1, int songsPerArtist = 10) {
    Synth s;
    Lcg rng{seed};
    for (int d = 0; d < days; ++d) {
        for (int part = 0; part < 2; ++part) {
            const std::string group = part == 0 ? "a" : "b";
            int64_t t = kStart + d * kDay + (part == 0 ? 8 : 20) * 3600;
            const int len = 8 + rng.below(8);
            // A session wanders among two or three artists of its group (as people do), which gives structure.
            const int base = rng.below(5);
            for (int i = 0; i < len; ++i) {
                const int artist = (base + rng.below(3)) % 5;
                const uint32_t tr = s.song(group, artist, rng.below(songsPerArtist));
                s.h.listens.push_back({tr, t, 190'000});
                t += 200;
                if (rng.below(6) == 0) {   // a "c" song comes up and is skipped
                    const uint32_t c = s.song("c", rng.below(5), rng.below(10));
                    s.h.listens.push_back({c, t, 6'000});
                    t += 7;
                }
            }
        }
    }
    return s;
}

float meanCos(const Embeddings& e, const std::vector<std::string>& xs, const std::vector<std::string>& ys) {
    float sum = 0.f;
    int n = 0;
    float a[kDim], b[kDim];
    for (const auto& x : xs)
        for (const auto& y : ys) {
            if (x == y) continue;
            if (!e.artistVector(x, a) || !e.artistVector(y, b)) continue;
            sum += cosine(a, b);
            ++n;
        }
    return n ? sum / static_cast<float>(n) : 0.f;
}

void testRules() {
    std::printf("rules\n");
    CHECK(classify(195'000, 195'000, 200'000) == Outcome::Complete);   // the last 10 s
    CHECK(classify(171'000, 120'000, 200'000) == Outcome::Complete);   // 85 %
    CHECK(classify(12'000, 12'000, 200'000) == Outcome::Skip);
    CHECK(classify(90'000, 90'000, 200'000) == Outcome::Partial);
    CHECK(!classify(300, 200, 200'000).has_value());                    // never audible
    CHECK(classify(20'000, 20'000, 40'000) == Outcome::Partial);       // a short song: half of it is a stream
    CHECK(classify(10'000, 10'000, 40'000) == Outcome::Skip);
    CHECK(classify(0, 200'000, 0) == Outcome::Complete);               // unknown length: long enough
    CHECK(classify(0, 10'000, 0) == Outcome::Skip);
    CHECK(labelOf(Outcome::Complete, true).y == 1.f && labelOf(Outcome::Complete, true).weight == 1.f);
    CHECK(labelOf(Outcome::Complete, false).weight == kUserPickWeight);
    CHECK(labelOf(Outcome::Skip, true).y == 0.f && labelOf(Outcome::Skip, true).weight == 1.f);
    CHECK(labelOf(Outcome::Block, false).weight == 3.f && labelOf(Outcome::Like, false).weight == 2.f);
    CHECK(labelOf(Outcome::Partial, true, 0.3f).weight > 0.f && labelOf(Outcome::Partial, true, 0.7f).weight == 0.f);
    CHECK(outcomeFromName("skip") == Outcome::Skip && !outcomeFromName("nope").has_value());
    CHECK(daypartOf(3) == 0 && daypartOf(9) == 1 && daypartOf(15) == 2 && daypartOf(21) == 3);
}

void testEmbeddings(const Synth& s, const Embeddings& e) {
    std::printf("embed\n");
    CHECK(!e.empty());
    CHECK(e.sessions >= 200);
    const std::vector<std::string> as{"a0", "a1", "a2", "a3", "a4"}, bs{"b0", "b1", "b2", "b3", "b4"};
    const float within = (meanCos(e, as, as) + meanCos(e, bs, bs)) / 2.f;
    const float across = meanCos(e, as, bs);
    std::printf("        artists: within %.3f, across %.3f\n", within, across);
    CHECK(within > across + 0.2f);
    // A song is closer to its own group's artists.
    float v[kDim], a[kDim], b[kDim];
    CHECK(e.vectorOf(Synth::key("a", 1, 3), "a1", v));
    CHECK(e.artistVector("a2", a) && e.artistVector("b2", b));
    CHECK(cosine(v, a) > cosine(v, b));
    // An unknown song of a known artist borrows the artist's vector; an unknown artist has none.
    CHECK(e.vectorOf("brand new|a1", "a1", v));
    CHECK(!e.vectorOf("brand new|zz", "zz", v));
    // A short history trains nothing; the same seed trains the same.
    History few;
    few.tracks = s.h.tracks;
    few.listens.assign(s.h.listens.begin(), s.h.listens.begin() + 50);
    CHECK(train(few).empty());
    TrainOptions opt;
    opt.epochs = 2;
    History part = s.h;
    part.listens.resize(3000);
    const Embeddings e1 = train(part, opt), e2 = train(part, opt);
    CHECK(e1.tracks == e2.tracks && e1.artists.size() == e2.artists.size());
}

void testProfile(const Synth& s, const Embeddings& e) {
    std::printf("profile\n");
    const int64_t now = s.h.listens.back().at + 3600;
    const Profile p = buildProfile(s.h, e, {Synth::key("b", 0, 0)}, now);
    CHECK(p.hasLongTerm);
    CHECK(p.artists.at("c1").skips > p.artists.at("c1").streams);
    CHECK(p.artists.at("a1").streams > 1.f && p.artists.at("a1").skips == 0.f);
    CHECK(p.artists.at("a1").daypart[1] > p.artists.at("a1").daypart[3]);   // morning
    CHECK(p.artists.at("b1").daypart[3] > p.artists.at("b1").daypart[1]);   // evening
    CHECK(p.liked.contains(Synth::key("b", 0, 0)));
    // Recent plays weigh more: an artist only heard long ago is behind.
    History old = s.h;
    const uint32_t gone = static_cast<uint32_t>(old.tracks.size());
    old.tracks.push_back({"x|old", "old", 200'000});
    for (int i = 0; i < 200; ++i) old.listens.insert(old.listens.begin(), Listen{gone, kStart - 400 * kDay + i * 300, 190'000});
    const Profile q = buildProfile(old, e, {}, now);
    CHECK(q.artists.at("old").streams < q.artists.at("a1").streams);
}

std::vector<Candidate> mixedCandidates() {
    std::vector<Candidate> c;
    for (const char* g : {"a", "b", "c"})
        for (int a = 0; a < 5; ++a)
            for (int n = 0; n < 2; ++n) c.push_back({Synth::key(g, a, n), std::string(g) + std::to_string(a), Source::Radio, -1, 0, 0});
    return c;
}

int countGroup(const std::vector<Scored>& r, const std::vector<Candidate>& c, char g, size_t top) {
    int n = 0;
    for (size_t i = 0; i < r.size() && i < top; ++i) n += c[r[i].index].artist[0] == g ? 1 : 0;
    return n;
}

void testRank(const Synth& s, const Embeddings& e) {
    std::printf("rank\n");
    const int64_t now = s.h.listens.back().at + 3600;
    const Profile p = buildProfile(s.h, e, {}, now);
    const Model m = Model::prior();
    const auto cands = mixedCandidates();
    Context morning;
    morning.now = now;
    morning.recent = {{Synth::key("a", 0, 1), "a0"}, {Synth::key("a", 1, 2), "a1"}, {Synth::key("a", 2, 4), "a2"}};
    morning.seed = 3;
    auto r = rank(cands, morning, p, e, m, {.keep = 10});
    CHECK(r.size() == 10);
    std::printf("        'a' session: %d of the top 10 are 'a', %d 'c'\n", countGroup(r, cands, 'a', 10), countGroup(r, cands, 'c', 10));
    CHECK(countGroup(r, cands, 'a', 10) >= 7);
    CHECK(countGroup(r, cands, 'c', 10) == 0);
    Context evening = morning;
    evening.recent = {{Synth::key("b", 0, 1), "b0"}, {Synth::key("b", 3, 2), "b3"}};
    r = rank(cands, evening, p, e, m, {.keep = 10});
    CHECK(countGroup(r, cands, 'b', 10) >= 7);
    // No session yet: the part of the day decides between "a" and "b".
    Context am;
    am.now = now;
    am.daypart = 1;
    am.seed = 5;
    Context pm = am;
    pm.daypart = 3;
    const auto ra = rank(cands, am, p, e, m, {.keep = 6}), rp = rank(cands, pm, p, e, m, {.keep = 6});
    std::printf("        no session: morning %d 'a', evening %d 'b'\n", countGroup(ra, cands, 'a', 6), countGroup(rp, cands, 'b', 6));
    CHECK(countGroup(ra, cands, 'a', 6) > countGroup(ra, cands, 'b', 6));
    CHECK(countGroup(rp, cands, 'b', 6) > countGroup(rp, cands, 'a', 6));
    // Every song once; the full ranking keeps every distinct song.
    auto dup = cands;
    dup.push_back(cands[0]);
    const auto all = rank(dup, morning, p, e, m);
    std::set<std::string> keys;
    for (const auto& x : all) keys.insert(dup[x.index].key);
    CHECK(all.size() == cands.size() && keys.size() == cands.size());
    // MMR: with diversity the top 5 spread over more artists than without.
    auto artistsIn = [&](const std::vector<Scored>& x) {
        std::set<std::string> a;
        for (size_t i = 0; i < 5 && i < x.size(); ++i) a.insert(cands[x[i].index].artist);
        return a.size();
    };
    const auto flat = rank(cands, morning, p, e, m, {.keep = 5, .diversity = 0.f});
    const auto spread = rank(cands, morning, p, e, m, {.keep = 5, .diversity = 0.6f});
    std::printf("        artists in the top 5: %zu without diversity, %zu with\n", artistsIn(flat), artistsIn(spread));
    CHECK(artistsIn(spread) >= artistsIn(flat));
    CHECK(artistsIn(spread) >= 4);
    // A reason is given for the picks.
    CHECK(r.front().reason != Reason::None);
    // Without embeddings (a new user) the source's own order leads.
    const Embeddings none;
    const Profile empty = buildProfile(History{}, none, {}, now);
    std::vector<Candidate> ordered;
    for (int i = 0; i < 20; ++i) ordered.push_back({"s" + std::to_string(i) + "|x" + std::to_string(i), "x" + std::to_string(i), Source::Radio, i, 20, 0});
    Context fresh;
    fresh.now = now;
    fresh.discovery = 0.5;
    const auto keepOrder = rank(ordered, fresh, empty, none, m);
    int inversions = 0;
    for (size_t i = 1; i < keepOrder.size(); ++i) inversions += keepOrder[i].index < keepOrder[i - 1].index ? 1 : 0;
    std::printf("        new user: %d inversions of the source order (noise only)\n", inversions);
    CHECK(keepOrder.front().index <= 2);
    CHECK(inversions <= 6);
}

void testLearning(const Synth& s, const Embeddings& e) {
    std::printf("learn\n");
    const int64_t now = s.h.listens.back().at + 3600;
    const Profile p = buildProfile(s.h, e, {}, now);
    Context ctx;
    ctx.now = now;
    ctx.recent = {{Synth::key("a", 0, 1), "a0"}};
    // A user who always skips the radio's similar-artist picks and finishes the familiar ones.
    Model m = Model::prior();
    const Candidate similar{"new|zz", "zz", Source::Similar, 0, 10, 0};
    const Candidate familiar{Synth::key("a", 1, 1), "a1", Source::Familiar, 5, 10, 0};
    const Vec xs = features(similar, ctx, p, e), xf = features(familiar, ctx, p, e);
    const float before = m.predict(xs);
    for (int i = 0; i < 200; ++i) {
        m.update(xs, 0.f, 1.f);
        m.update(xf, 1.f, 1.f);
    }
    std::printf("        p(similar) %.3f -> %.3f, p(familiar) %.3f, loss %.3f\n", before, m.predict(xs), m.predict(xf), m.loss);
    CHECK(m.predict(xs) < before - 0.1f);
    CHECK(m.predict(xf) > 0.7f);
    CHECK(m.w[SrcSimilar] < Model::priorWeights()[SrcSimilar]);
    CHECK(m.updates == 400);
    CHECK(std::all_of(m.w.begin(), m.w.end(), [](float w) { return std::isfinite(w) && std::fabs(w) <= 6.f; }));
    // Weight 0 teaches nothing; no feedback keeps the prior.
    Model q = Model::prior();
    q.update(xs, 0.f, 0.f);
    CHECK(q.updates == 0 && q.w == Model::priorWeights());
}

void testJson() {
    std::printf("json\n");
    Model m = Model::prior();
    m.w[SimNow] = 2.5f;
    m.b = -0.4f;
    m.updates = 12;
    m.pickedHeard = 7;
    m.pickedSkipped = 3;
    const Model r = Model::fromJson(nlohmann::json::parse(m.toJson().dump()));
    CHECK(r.w == m.w && r.b == m.b && r.updates == 12 && r.pickedHeard == 7 && r.pickedSkipped == 3);
    CHECK(Model::fromJson(nlohmann::json("garbage")).w == Model::priorWeights());
    nlohmann::json j = {{"w", {{"simNow", 99.0}, {"nope", 1.0}, {"liked", "x"}}}, {"b", nullptr}, {"updates", -3}};
    const Model t = Model::fromJson(j);
    CHECK(t.w[SimNow] == 6.f);                                // clamped
    CHECK(t.w[Liked] == Model::priorWeights()[Liked]);        // not a number: the prior
    CHECK(t.w[SimLong] == Model::priorWeights()[SimLong]);    // missing: the prior
    CHECK(t.updates == 0 && t.b == 0.f);
}

void testReplay() {
    std::printf("replay\n");
    const Synth s = makeHistory(160, 11);
    const ReplayResult r = replay(s.h, 10, 49, 0.8, 7, 1500);
    std::printf("        %zu cases: model hit@10 %.3f, baseline %.3f, chance %.3f\n", r.cases, r.modelHits, r.baselineHits, 10.0 / 50.0);
    CHECK(r.cases > 500);
    CHECK(r.modelHits > r.baselineHits + 0.05);
    CHECK(r.modelHits > 0.4);
}

void testTiming() {
    std::printf("timing\n");
    Synth s = makeHistory(3000, 5, 2000);   // ~80 000 plays of ~20 000 songs
    std::printf("        %zu plays, %zu songs\n", s.h.listens.size(), s.h.tracks.size());
    const auto t0 = std::chrono::steady_clock::now();
    const Embeddings e = train(s.h);
    const auto t1 = std::chrono::steady_clock::now();
    const Profile p = buildProfile(s.h, e, {}, s.h.listens.back().at);
    const auto t2 = std::chrono::steady_clock::now();
    std::vector<Candidate> cands;
    for (uint32_t i = 0; i < 300 && i < s.h.tracks.size(); ++i) cands.push_back({s.h.tracks[i].key, s.h.tracks[i].artist, Source::Radio, static_cast<int>(i), 300, 0});
    Context ctx;
    ctx.recent = {{s.h.tracks[0].key, s.h.tracks[0].artist}};
    const auto r = rank(cands, ctx, p, e, Model::prior(), {.keep = 30});
    const auto t3 = std::chrono::steady_clock::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count(); };
    std::printf("        train %lld ms, profile %lld ms, rank 300 -> 30 %lld ms (%zu pairs)\n", static_cast<long long>(ms(t0, t1)),
                static_cast<long long>(ms(t1, t2)), static_cast<long long>(ms(t2, t3)), e.pairs);
    CHECK(r.size() == 30);
    CHECK(ms(t0, t1) < 20'000);
    CHECK(ms(t2, t3) < 200);
}

} // namespace

int main() {
    st::testenv::utf8Console();
    testRules();
    const Synth s = makeHistory(120);
    const Embeddings e = train(s.h);
    testEmbeddings(s, e);
    testProfile(s, e);
    testRank(s, e);
    testLearning(s, e);
    testJson();
    testReplay();
    testTiming();
    std::printf(g_failures ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
