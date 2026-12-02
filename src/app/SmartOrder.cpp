#include "app/SmartOrder.h"

#include "audio/KeyNotation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace st::app::flow {

namespace {

constexpr float kUnknownCost = 0.35f;
constexpr float kKeyWeight = 0.55f, kBpmWeight = 0.45f;
constexpr double kCurveWeight = 0.9;
constexpr double kNoEnergyDev = 0.15;
constexpr float kFullStep = 0.17f;       // log2(1.125): 12 % apart = a full cost
constexpr float kOctavePenalty = 0.08f;  // half / double time: nearly the same tempo
constexpr int kSwapWindow = 12;
constexpr int kMaxPasses = 8;

const std::array<std::array<float, 24>, 24>& harmonicTable() {
    static const auto t = [] {
        std::array<std::array<float, 24>, 24> h{};
        for (int a = 0; a < 24; ++a)
            for (int b = 0; b < 24; ++b) h[static_cast<size_t>(a)][static_cast<size_t>(b)] = audio::key::harmonicCost(a, b);
        return h;
    }();
    return t;
}

struct Node {
    int idx = 0;
    uint64_t tie = 0;
    float lb = std::numeric_limits<float>::quiet_NaN();   // log2(bpm)
    int key = -1;
    float conf = 1;
    float e = -1;
};

float costLog(float la, float lb) {
    const float r = std::abs(la - lb);
    float d = r, pen = 0;
    if (std::abs(r - 1) < d) {
        d = std::abs(r - 1);
        pen = kOctavePenalty;
    }
    return std::min(1.f, std::min(1.f, d / kFullStep) + pen);
}

float trans(const Node& a, const Node& b) {
    float kc = kUnknownCost;
    if (a.key >= 0 && b.key >= 0) {
        const float w = std::clamp(std::min(a.conf, b.conf), 0.f, 1.f);
        kc = harmonicTable()[static_cast<size_t>(a.key)][static_cast<size_t>(b.key)] * w + kUnknownCost * (1 - w);
    }
    const float bc = std::isnan(a.lb) || std::isnan(b.lb) ? kUnknownCost : costLog(a.lb, b.lb);
    return kKeyWeight * kc + kBpmWeight * bc;
}

Node nodeOf(const Item& it, int idx) {
    Node n;
    n.idx = idx;
    n.tie = it.tie;
    if (it.bpm > 0) n.lb = std::log2(it.bpm);
    n.key = audio::key::valid(it.key) ? it.key : -1;
    n.conf = it.keyConfidence;
    n.e = energyOf(it);
    return n;
}

// a goes before b among equal costs.
bool before(const Node& a, const Node& b) { return a.tie != b.tie ? a.tie < b.tie : a.idx < b.idx; }

} // namespace

double curve(double p) {
    p = std::clamp(p, 0.0, 1.0);
    auto smooth = [](double t) { return t * t * (3 - 2 * t); };
    if (p <= 0.7) return 0.15 + 0.85 * smooth(p / 0.7);
    return 1.0 - 0.5 * smooth((p - 0.7) / 0.3);
}

float energyOf(const Item& it) {
    const float eb = it.bpm > 0 ? std::clamp((it.bpm - 70.f) / 110.f, 0.f, 1.f) : -1.f;
    if (it.energy >= 0 && eb >= 0) return 0.8f * std::clamp(it.energy, 0.f, 1.f) + 0.2f * eb;
    if (it.energy >= 0) return std::clamp(it.energy, 0.f, 1.f);
    return eb;
}

float bpmCost(float a, float b) {
    if (!(a > 0) || !(b > 0)) return kUnknownCost;
    return costLog(std::log2(a), std::log2(b));
}

float transitionCost(const Item& a, const Item& b) { return trans(nodeOf(a, 0), nodeOf(b, 0)); }

Result order(const std::vector<Item>& items, const Options& options) {
    Result out;
    const int total = static_cast<int>(items.size());
    out.order.reserve(items.size());
    std::vector<Node> nodes;
    std::vector<int> unknown;
    for (int i = 0; i < total; ++i) {
        if (items[static_cast<size_t>(i)].known()) nodes.push_back(nodeOf(items[static_cast<size_t>(i)], i));
        else unknown.push_back(i);
    }
    const int n = static_cast<int>(nodes.size());
    out.known = n;
    if (n == 0) {
        out.order = unknown;
        return out;
    }
    // The curve spans the list's own energies.
    std::vector<float> es;
    for (const auto& nd : nodes)
        if (nd.e >= 0) es.push_back(nd.e);
    std::sort(es.begin(), es.end());
    double lo = 0, spread = 0;
    if (!es.empty()) {
        lo = es[static_cast<size_t>(std::floor(0.1 * static_cast<double>(es.size() - 1)))];
        const double hi = es[static_cast<size_t>(std::ceil(0.9 * static_cast<double>(es.size() - 1)))];
        spread = std::max(0.0, hi - lo);
    }
    const double norm = std::max(0.3, spread);
    const double wE = options.curve ? kCurveWeight : 0.0;
    auto target = [&](int pos) { return lo + spread * curve(n > 1 ? static_cast<double>(pos) / (n - 1) : 0.0); };
    auto dev = [&](const Node& c, double tgt) { return c.e >= 0 ? std::abs(c.e - tgt) / norm : kNoEnergyDev; };
    std::optional<Node> anchor;
    if (options.anchor && options.anchor->known()) anchor = nodeOf(*options.anchor, -1);

    // Greedy, exact: the songs with an energy sorted by it (searched outwards from the target, pruned by the energy
    // term alone), the others always looked at.
    std::vector<int> byE, noE;   // indices into nodes
    for (int i = 0; i < n; ++i) (nodes[static_cast<size_t>(i)].e >= 0 ? byE : noE).push_back(i);
    std::sort(byE.begin(), byE.end(), [&](int a, int b) {
        const auto& x = nodes[static_cast<size_t>(a)];
        const auto& y = nodes[static_cast<size_t>(b)];
        return x.e != y.e ? x.e < y.e : before(x, y);
    });
    std::sort(noE.begin(), noE.end(), [&](int a, int b) { return before(nodes[static_cast<size_t>(a)], nodes[static_cast<size_t>(b)]); });
    std::vector<int> seq;
    seq.reserve(static_cast<size_t>(n));
    const Node* prev = anchor ? &*anchor : nullptr;
    for (int pos = 0; pos < n; ++pos) {
        const double tgt = target(pos);
        double bestCost = std::numeric_limits<double>::infinity();
        int best = -1;
        bool bestInE = false;
        size_t bestAt = 0;
        auto consider = [&](int ni, bool inE, size_t at) {
            const Node& c = nodes[static_cast<size_t>(ni)];
            const double cost = (prev ? trans(*prev, c) : 0.0) + wE * dev(c, tgt);
            if (best < 0 || cost < bestCost - 1e-12 ||
                (std::abs(cost - bestCost) <= 1e-12 && before(c, nodes[static_cast<size_t>(best)]))) {
                bestCost = cost;
                best = ni;
                bestInE = inE;
                bestAt = at;
            }
        };
        for (size_t k = 0; k < noE.size(); ++k) consider(noE[k], false, k);
        const auto mid = std::lower_bound(byE.begin(), byE.end(), tgt,
                                          [&](int a, double v) { return nodes[static_cast<size_t>(a)].e < v; }) - byE.begin();
        ptrdiff_t l = mid - 1, r = mid;
        while (l >= 0 || r < static_cast<ptrdiff_t>(byE.size())) {
            const double bl = l >= 0 ? wE * std::abs(nodes[static_cast<size_t>(byE[static_cast<size_t>(l)])].e - tgt) / norm
                                     : std::numeric_limits<double>::infinity();
            const double br = r < static_cast<ptrdiff_t>(byE.size())
                                  ? wE * std::abs(nodes[static_cast<size_t>(byE[static_cast<size_t>(r)])].e - tgt) / norm
                                  : std::numeric_limits<double>::infinity();
            if (std::min(bl, br) > bestCost) break;   // nothing further out can win (not even tie)
            if (bl <= br) {
                consider(byE[static_cast<size_t>(l)], true, static_cast<size_t>(l));
                --l;
            } else {
                consider(byE[static_cast<size_t>(r)], true, static_cast<size_t>(r));
                ++r;
            }
        }
        if (bestInE) byE.erase(byE.begin() + static_cast<ptrdiff_t>(bestAt));
        else noE.erase(noE.begin() + static_cast<ptrdiff_t>(bestAt));
        seq.push_back(best);
        prev = &nodes[static_cast<size_t>(best)];
    }

    // Swaps within a window while the total goes down.
    auto edge = [&](int k) -> double {   // the transition into place k
        if (k <= 0) return anchor ? trans(*anchor, nodes[static_cast<size_t>(seq[0])]) : 0.0;
        return trans(nodes[static_cast<size_t>(seq[static_cast<size_t>(k - 1)])], nodes[static_cast<size_t>(seq[static_cast<size_t>(k)])]);
    };
    auto place = [&](int k) { return wE * dev(nodes[static_cast<size_t>(seq[static_cast<size_t>(k)])], target(k)); };
    auto local = [&](int i, int j) {
        double s = place(i) + place(j);
        int edges[4] = {i, i + 1, j, j + 1};
        std::sort(std::begin(edges), std::end(edges));
        for (int e = 0; e < 4; ++e)
            if ((e == 0 || edges[e] != edges[e - 1]) && edges[e] < n) s += edge(edges[e]);
        return s;
    };
    // A run i..j played backwards (2-opt): the edges into i .. j + 1 and the places of i..j change.
    auto span = [&](int i, int j) {
        double s = 0;
        for (int k = i; k <= j; ++k) s += place(k) + edge(k);
        if (j + 1 < n) s += edge(j + 1);
        return s;
    };
    for (int pass = 0; pass < kMaxPasses; ++pass) {
        bool improved = false;
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < std::min(n, i + 1 + kSwapWindow); ++j) {
                const double before = local(i, j);
                std::swap(seq[static_cast<size_t>(i)], seq[static_cast<size_t>(j)]);
                if (local(i, j) < before - 1e-9) improved = true;
                else std::swap(seq[static_cast<size_t>(i)], seq[static_cast<size_t>(j)]);
            }
        for (int i = 0; i < n; ++i)
            for (int j = i + 2; j < std::min(n, i + 1 + kSwapWindow); ++j) {
                const double before = span(i, j);
                std::reverse(seq.begin() + i, seq.begin() + j + 1);
                if (span(i, j) < before - 1e-9) improved = true;
                else std::reverse(seq.begin() + i, seq.begin() + j + 1);
            }
        if (!improved) break;
    }

    double sum = 0;
    for (int k = 1; k < n; ++k) sum += edge(k);
    out.cost = n > 1 ? sum / (n - 1) : 0;
    for (int s : seq) out.order.push_back(nodes[static_cast<size_t>(s)].idx);
    out.order.insert(out.order.end(), unknown.begin(), unknown.end());
    return out;
}

std::vector<Move> movesFor(const std::vector<int>& order) {
    const int n = static_cast<int>(order.size());
    // The longest increasing run of old indexes (patience sorting, with the chain kept to rebuild it).
    std::vector<int> tails, tailAt, prev(static_cast<size_t>(n), -1);
    for (int k = 0; k < n; ++k) {
        const int v = order[static_cast<size_t>(k)];
        const auto it = std::lower_bound(tails.begin(), tails.end(), v);
        const auto len = static_cast<size_t>(it - tails.begin());
        if (len > 0) prev[static_cast<size_t>(k)] = tailAt[len - 1];
        if (it == tails.end()) {
            tails.push_back(v);
            tailAt.push_back(k);
        } else {
            *it = v;
            tailAt[len] = k;
        }
    }
    std::vector<bool> stays(static_cast<size_t>(n), false);
    for (int k = tailAt.empty() ? -1 : tailAt.back(); k >= 0; k = prev[static_cast<size_t>(k)]) stays[static_cast<size_t>(k)] = true;
    std::vector<Move> out;
    int anchor = -1;
    bool open = false;   // the last row seen moves: the next moving one joins its block
    for (int k = 0; k < n; ++k) {
        const int row = order[static_cast<size_t>(k)];
        if (stays[static_cast<size_t>(k)]) {
            anchor = row;
            open = false;
            continue;
        }
        if (!open) out.push_back({{}, anchor});
        out.back().rows.push_back(row);
        open = true;
    }
    return out;
}

} // namespace st::app::flow
