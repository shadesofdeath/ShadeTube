#pragma once
// Öğrenen öneriler (docs/DEVELOPMENT.md "Taste model"): a small recommendation model that learns on this PC from how the
// user listens. The pure part lives here (tests/taste compiles it directly); the app side (app/Taste.cpp) records the
// feedback, keeps the model per account and reorders the candidates smart shuffle, endless playback and the radio
// builder bring.
//
// Three layers, none of them a service:
//   1. Candidates come from where they always came (Spotify / YouTube Music radios, ListenBrainz, the user's songs).
//   2. Embeddings (item2vec): every song and every artist of the history gets a kDim vector, trained with skip-gram and
//      negative sampling over the listening sessions (plays at most kSessionGapS apart): songs streamed close together
//      in a session end up close together. A play shorter than a stream is a skip: it is no context for its neighbours
//      but an explicit negative of the song before it. A song's vector leans on its artist's until it has been heard
//      kTrustPlays times; an unknown song of a known artist uses the artist's.
//   3. A ranker: logistic regression over kFeatures features of a candidate (how well it fits the session and the
//      long-term taste, the artist's affinity and skip rate, the part of the day, liked, popularity, where it came
//      from...). Its weights start from a hand-set prior (day one behaves like a sensible heuristic) and learn online:
//      every song that ends updates them with one SGD step (complete / like = 1, skip / block = 0), regularized towards
//      the prior. Songs the app picked by itself teach fully, songs the user chose teach a little (kUserPickWeight).
// Picking a batch adds exploration (an uncertainty bonus for artists heard little, scaled by the "Tanıdık ↔ Keşif" knob,
// plus a small seeded noise) and diversity (maximal marginal relevance against what is already picked).
//
// Keys: songs are folded "title|first artist" and artists folded names (app/SmartMix trackKey / foldName), so the same
// song from Spotify, YouTube Music, a download or a local file is one song.
//
// Pure, no app headers (std + nlohmann/json). Thread-agnostic: building is meant for a worker, the rest is cheap.
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace st::app::taste {

inline constexpr int kDim = 32;                     // embedding size
inline constexpr int64_t kSessionGapS = 30 * 60;    // a longer pause starts a new session
inline constexpr int64_t kStreamMs = 30'000;        // ListenStats' stream rule: at least 30 s...
inline constexpr int64_t kShortTrackMs = 60'000;    // ...or half of a song shorter than this
inline constexpr int kTrustPlays = 8;               // a song's own vector is fully trusted after this many plays
inline constexpr size_t kMaxTrainListens = 60'000;  // newest plays the embeddings are trained on
inline constexpr size_t kMinListens = 150;          // fewer plays: no embeddings yet (the prior works alone)
inline constexpr float kUserPickWeight = 0.3f;      // a song the user chose teaches this much
inline constexpr size_t kRecent = 5;                // the session's last songs that make "now"

// ---- Input ------------------------------------------------------------------------------------------------------------
// One play of the history (ListenStats), oldest first.
struct Listen {
    uint32_t track = 0;       // into History::tracks
    int64_t at = 0;           // unix seconds (start)
    int64_t listenedMs = 0;
};
struct History {
    struct Song {
        std::string key;      // folded "title|first artist"
        std::string artist;   // folded first artist ("" = unknown)
        int64_t durationMs = 0;
    };
    std::vector<Song> tracks;
    std::vector<Listen> listens;   // oldest first
};
// The stream rule (ListenStats::listen::counts): what is shorter was a skip.
bool isStream(int64_t listenedMs, int64_t durationMs);

// Part of the day on the local clock: 0 night (0-5), 1 morning (6-11), 2 afternoon (12-17), 3 evening (18-23).
int daypartOf(int localHour);
using LocalHour = std::function<int(int64_t unixUtc)>;   // 0..23 on the local clock; empty = UTC

// ---- Feedback ---------------------------------------------------------------------------------------------------------
enum class Outcome : uint8_t {
    Complete,   // heard to the end (or nearly)
    Skip,       // left before it counted as a stream
    Partial,    // left after it counted, well before the end
    Like,       // liked while / right after it played
    Block,      // the song or its artist blocked while it played
};
const char* outcomeName(Outcome o);
std::optional<Outcome> outcomeFromName(const std::string& s);
// How a song that stopped being current ended: the furthest position reached, the time really heard, its length
// (<= 0 = unknown). nullopt = no signal (never audible, or too little known to say).
std::optional<Outcome> classify(int64_t furthestMs, int64_t listenedMs, int64_t durationMs);
// The label and weight of an outcome (y = 1 liked it, 0 didn't). `picked` = the app chose the song (a recommendation,
// endless playback, a station), not the user. Partial teaches a weak 0 when it ended before the middle, else nothing.
struct Label {
    float y = 0.f;
    float weight = 0.f;   // 0 = learn nothing
};
Label labelOf(Outcome o, bool picked, float heardShare = 0.f);

// ---- Embeddings -------------------------------------------------------------------------------------------------------
struct TrainOptions {
    int window = 3;           // songs on each side that count as context
    int negatives = 5;        // random negatives per positive pair
    int epochs = 0;           // 0 = by size (more passes for a short history)
    float learningRate = 0.03f;
    uint64_t seed = 0x5eed;
};
struct Embeddings {
    std::unordered_map<std::string, uint32_t> trackIndex, artistIndex;
    std::vector<float> tracks, artists;     // kDim floats per entry (unit length)
    std::vector<uint32_t> trackPlays, artistPlays;
    std::vector<uint32_t> trackArtist;      // per track: index into artists (UINT32_MAX = none)
    size_t sessions = 0, pairs = 0;
    bool empty() const { return trackIndex.empty() && artistIndex.empty(); }
    // A song's vector: its own blended with its artist's by how often it was heard; an unknown song of a known artist
    // gets the artist's. False when neither is known.
    bool vectorOf(const std::string& trackKey, const std::string& artist, float* out) const;
    bool artistVector(const std::string& artist, float* out) const;
};
// Trains on the newest kMaxTrainListens plays. Empty below kMinListens. Deterministic for a seed.
Embeddings train(const History& h, const TrainOptions& opt = {});

float cosine(const float* a, const float* b);   // vectors of kDim

// ---- Profile ----------------------------------------------------------------------------------------------------------
// What the history says about artists and songs, at one moment.
struct Profile {
    struct Stat {
        float streams = 0.f;        // decayed (half-life kHalfLifeDays)
        float skips = 0.f;          // decayed
        int plays = 0;              // all plays (streams + skips), not decayed
        int64_t last = 0;           // last stream (unix seconds), 0 = never
        std::array<float, 4> daypart{};   // decayed streams per part of the day
    };
    static constexpr double kHalfLifeDays = 120.0;
    std::unordered_map<std::string, Stat> artists, tracks;
    std::array<float, kDim> longTerm{};   // decayed mean of the streamed songs' vectors (unit length)
    bool hasLongTerm = false;
    float maxArtistStreams = 0.f;
    std::array<float, 4> daypartAll{};       // every decayed stream per part of the day
    std::unordered_set<std::string> liked;   // song keys
    int64_t builtAt = 0;
};
Profile buildProfile(const History& h, const Embeddings& e, const std::vector<std::string>& likedKeys, int64_t now,
                     const LocalHour& hour = {});

// ---- Features & ranking -----------------------------------------------------------------------------------------------
enum Feature : int {
    SimNow,          // cosine to the session's last songs
    SimLong,         // cosine to the long-term taste
    SimPrev,         // cosine to the song right before (a smooth handover)
    ArtistAffinity,  // log streams of the artist, relative to the user's top artist
    ArtistSkip,      // the artist's skip rate (smoothed)
    TrackHeard,      // the song itself was streamed before
    TrackFresh,      // streamed within the last 3 days (a repeat soon after)
    TrackSkip,       // the song's own skip rate (smoothed)
    Daypart,         // share of the artist's listening in this part of the day vs. the user's overall
    Liked,           // a liked song
    Popularity,      // ListenBrainz listen count, log-scaled (0 = unknown)
    SourceRank,      // place in its source's own order (1 = first, 0 = last / unknown)
    Unknown,         // no vector (an artist never heard)
    SameArtistPrev,  // the same artist as the song right before
    SrcRadio,        // from a song radio / automix / Spotify's picks
    SrcSimilar,      // from ListenBrainz similar artists / LB Radio
    SrcFamiliar,     // the user's own songs (liked, history, local files)
    kFeatures,
};
const char* featureName(Feature f);
using Vec = std::array<float, kFeatures>;

enum class Source : uint8_t { Radio, Similar, Familiar, Other };

struct Candidate {
    std::string key;            // folded "title|first artist"
    std::string artist;         // folded first artist
    Source source = Source::Other;
    int rank = -1;              // place in the source's order (0 = first), -1 = unknown
    int sourceSize = 0;
    int64_t listenCount = 0;    // popularity (0 = unknown)
};

struct Context {
    std::vector<std::pair<std::string, std::string>> recent;   // (song key, artist) of the session, newest last
    int64_t now = 0;
    int daypart = -1;           // -1 = unknown
    double discovery = 0.5;     // the "Tanıdık ↔ Keşif" knob: 0 familiar .. 1 discovery
    uint64_t seed = 0;
};

Vec features(const Candidate& c, const Context& ctx, const Profile& p, const Embeddings& e);

// The ranker: p(liked) = sigmoid(w . x + b).
struct Model {
    Vec w{};
    float b = 0.f;
    uint64_t updates = 0;        // SGD steps taken
    double loss = 0.0;           // running log loss (exponential mean)
    // Outcomes of the songs the app picked (the settings row's "önerilerin %X'i sonuna kadar dinlendi").
    uint64_t pickedHeard = 0, pickedSkipped = 0;

    static Model prior();         // the hand-set starting weights
    static const Vec& priorWeights();
    float predict(const Vec& x) const;
    // One SGD step towards y with `weight`, L2-regularized towards the prior.
    void update(const Vec& x, float y, float weight, float learningRate = 0.05f, float l2 = 0.01f);
    nlohmann::json toJson() const;
    static Model fromJson(const nlohmann::json& j);   // tolerant: unknown / missing features keep the prior
};

// Why a song was picked: its largest positive contribution (w_i * x_i) among the explainable features, or Explore when
// the exploration bonus outweighed them.
enum class Reason : uint8_t { None, Mood, Taste, Artist, Daypart, Liked, Similar, Explore };
const char* reasonName(Reason r);

struct Scored {
    size_t index = 0;            // into the candidates
    float probability = 0.f;     // the model's p(liked)
    float score = 0.f;           // with exploration
    Reason reason = Reason::None;
};
struct RankOptions {
    size_t keep = 0;             // 0 = all
    float diversity = 0.3f;      // MMR's lambda: the penalty for similarity to what is already picked
};
// The candidates' best order (each once). Deterministic for ctx.seed.
std::vector<Scored> rank(const std::vector<Candidate>& cands, const Context& ctx, const Profile& p, const Embeddings& e,
                         const Model& m, const RankOptions& opt = {});

// ---- Evaluation -------------------------------------------------------------------------------------------------------
// Offline replay: trains on the older part of the history, then for each later stream that follows another in its
// session ranks the real next song among `distractors` random known songs. hit@k of the model and of a baseline that
// knows only how much each artist is played.
struct ReplayResult {
    size_t cases = 0;
    double modelHits = 0.0, baselineHits = 0.0;   // shares (0..1)
};
ReplayResult replay(const History& h, size_t k = 10, size_t distractors = 49, double trainShare = 0.8,
                    uint64_t seed = 7, size_t maxCases = 2000);

} // namespace st::app::taste
