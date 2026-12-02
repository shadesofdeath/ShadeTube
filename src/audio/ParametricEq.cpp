#include "audio/ParametricEq.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <complex>
#include <format>
#include <numbers>

namespace st::audio {

namespace {

constexpr double kDefaultQ = 0.7071067811865476;

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n' || s.front() == '\xEF' ||
                          s.front() == '\xBB' || s.front() == '\xBF'))   // a UTF-8 BOM on the first line
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool istarts(std::string_view s, std::string_view prefix) { return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix); }

std::vector<std::string_view> tokens(std::string_view s) {
    std::vector<std::string_view> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t') ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}

// A number, optionally glued to its unit ("105Hz", "-6.3dB"). nullopt when it doesn't start with one.
std::optional<double> number(std::string_view t) {
    if (!t.empty() && t.front() == '+') t.remove_prefix(1);
    double v = 0;
    const auto r = std::from_chars(t.data(), t.data() + t.size(), v);
    if (r.ec != std::errc() || !std::isfinite(v)) return std::nullopt;
    return v;
}

double magnitudeDb(const Biquad& q, double freq, double rate) {
    const double w = 2 * std::numbers::pi * freq / rate;
    const std::complex<double> z1 = std::polar(1.0, -w), z2 = std::polar(1.0, -2 * w);
    const std::complex<double> h = (q.b0 + q.b1 * z1 + q.b2 * z2) / (1.0 + q.a1 * z1 + q.a2 * z2);
    return 20 * std::log10(std::max(std::abs(h), 1e-12));
}

} // namespace

Biquad peqCoefficients(const PeqFilter& f, double rate) {
    // Stay clear of Nyquist (a 16 kHz shelf at a 32 kHz output rate); RBJ's prewarping does the rest.
    const double freq = std::clamp(static_cast<double>(f.freqHz), 1.0, rate * 0.48);
    const double q = std::max(0.01, static_cast<double>(f.q));
    const double w0 = 2 * std::numbers::pi * freq / rate;
    const double cosw = std::cos(w0), sinw = std::sin(w0);
    const double alpha = sinw / (2 * q);
    const double a = std::pow(10.0, std::clamp(static_cast<double>(f.gainDb), -60.0, 60.0) / 40.0);
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    switch (f.type) {
    case PeqType::Peaking:
        b0 = 1 + alpha * a;
        b1 = -2 * cosw;
        b2 = 1 - alpha * a;
        a0 = 1 + alpha / a;
        a1 = -2 * cosw;
        a2 = 1 - alpha / a;
        break;
    case PeqType::LowShelf: {
        const double s = 2 * std::sqrt(a) * alpha;
        b0 = a * ((a + 1) - (a - 1) * cosw + s);
        b1 = 2 * a * ((a - 1) - (a + 1) * cosw);
        b2 = a * ((a + 1) - (a - 1) * cosw - s);
        a0 = (a + 1) + (a - 1) * cosw + s;
        a1 = -2 * ((a - 1) + (a + 1) * cosw);
        a2 = (a + 1) + (a - 1) * cosw - s;
        break;
    }
    case PeqType::HighShelf: {
        const double s = 2 * std::sqrt(a) * alpha;
        b0 = a * ((a + 1) + (a - 1) * cosw + s);
        b1 = -2 * a * ((a - 1) + (a + 1) * cosw);
        b2 = a * ((a + 1) + (a - 1) * cosw - s);
        a0 = (a + 1) - (a - 1) * cosw + s;
        a1 = 2 * ((a - 1) - (a + 1) * cosw);
        a2 = (a + 1) - (a - 1) * cosw - s;
        break;
    }
    case PeqType::LowPass:
        b0 = (1 - cosw) / 2;
        b1 = 1 - cosw;
        b2 = (1 - cosw) / 2;
        a0 = 1 + alpha;
        a1 = -2 * cosw;
        a2 = 1 - alpha;
        break;
    case PeqType::HighPass:
        b0 = (1 + cosw) / 2;
        b1 = -(1 + cosw);
        b2 = (1 + cosw) / 2;
        a0 = 1 + alpha;
        a1 = -2 * cosw;
        a2 = 1 - alpha;
        break;
    }
    return {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

double peqFilterResponseDb(const PeqFilter& f, double freqHz, double sampleRate) {
    return magnitudeDb(peqCoefficients(f, sampleRate), freqHz, sampleRate);
}

double peqResponseDb(const PeqProfile& p, double freqHz, double sampleRate) {
    double db = 0;
    for (const auto& f : p.filters) db += peqFilterResponseDb(f, freqHz, sampleRate);
    return db;
}

double peqPeakDb(const PeqProfile& p, double sampleRate) {
    if (p.filters.empty()) return 0;
    std::vector<Biquad> q;
    q.reserve(p.filters.size());
    for (const auto& f : p.filters) q.push_back(peqCoefficients(f, sampleRate));
    double peak = 0;
    // 1/48-octave grid: a narrow AutoEq peak (Q 6, a quarter octave wide) is caught within a few hundredths of a dB.
    const double top = std::min(20000.0, sampleRate * 0.49);
    for (double f = 20; f <= top; f *= 1.0145453349375237) {
        double db = 0;
        for (const auto& b : q) db += magnitudeDb(b, f, sampleRate);
        peak = std::max(peak, db);
    }
    return peak;
}

double peqGainDb(const PeqProfile& p, double sampleRate) {
    const double preamp = std::clamp(static_cast<double>(p.preampDb), -double(kPeqMaxGainDb), double(kPeqMaxGainDb));
    return std::min(preamp, -peqPeakDb(p, sampleRate));
}

const char* peqTypeCode(PeqType t) {
    switch (t) {
    case PeqType::Peaking: return "PK";
    case PeqType::LowShelf: return "LSC";
    case PeqType::HighShelf: return "HSC";
    case PeqType::LowPass: return "LPQ";
    case PeqType::HighPass: return "HPQ";
    }
    return "PK";
}

std::optional<PeqType> peqTypeFromCode(std::string_view c) {
    if (iequals(c, "PK") || iequals(c, "PEQ") || iequals(c, "Modal") || iequals(c, "Peaking")) return PeqType::Peaking;
    if (iequals(c, "LS") || iequals(c, "LSC") || iequals(c, "LowShelf")) return PeqType::LowShelf;
    if (iequals(c, "HS") || iequals(c, "HSC") || iequals(c, "HighShelf")) return PeqType::HighShelf;
    if (iequals(c, "LP") || iequals(c, "LPQ") || iequals(c, "LowPass")) return PeqType::LowPass;
    if (iequals(c, "HP") || iequals(c, "HPQ") || iequals(c, "HighPass")) return PeqType::HighPass;
    return std::nullopt;
}

std::optional<PeqProfile> parsePeqText(std::string_view text, PeqParseInfo* info) {
    PeqParseInfo local;
    PeqParseInfo& in = info ? *info : local;
    in = {};
    PeqProfile p;
    p.enabled = true;
    double preamp = 0;
    bool allChannels = true;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line.front() == '#') continue;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = trim(line.substr(0, colon));
        std::string_view rest = trim(line.substr(colon + 1));
        if (const size_t hash = rest.find('#'); hash != std::string_view::npos) rest = trim(rest.substr(0, hash));
        const auto tok = tokens(rest);
        if (iequals(key, "Preamp")) {
            if (!tok.empty())
                if (const auto v = number(tok[0])) preamp += *v;
            continue;
        }
        if (iequals(key, "Channel")) {
            // "all", or a list that names both stereo channels ("L R", "1 2"): the filters apply to everything we play.
            bool l = false, r = false, all = false;
            for (auto t : tok) {
                all = all || iequals(t, "all");
                l = l || iequals(t, "L") || t == "1";
                r = r || iequals(t, "R") || t == "2";
            }
            allChannels = all || (l && r);
            continue;
        }
        if (istarts(key, "GraphicEQ")) {
            in.graphicEq = true;
            continue;
        }
        if (!istarts(key, "Filter")) continue;
        if (tok.size() < 2 || !allChannels || !iequals(tok[0], "ON")) {
            ++in.skipped;
            continue;
        }
        const auto type = peqTypeFromCode(tok[1]);
        if (!type) {
            ++in.skipped;
            continue;
        }
        PeqFilter f;
        f.type = *type;
        std::optional<double> fc, gain, q, bw;
        for (size_t i = 2; i + 1 < tok.size(); ++i) {
            if (iequals(tok[i], "Fc")) fc = number(tok[++i]);
            else if (iequals(tok[i], "Gain")) gain = number(tok[++i]);
            else if (iequals(tok[i], "Q")) q = number(tok[++i]);
            else if (iequals(tok[i], "BW") && i + 2 < tok.size() && iequals(tok[i + 1], "Oct")) {
                bw = number(tok[i + 2]);
                i += 2;
            }
        }
        const bool needsGain = f.type != PeqType::LowPass && f.type != PeqType::HighPass;
        if (!fc || *fc <= 0 || (needsGain && !gain)) {
            ++in.skipped;
            continue;
        }
        if (p.filters.size() >= kPeqMaxFilters) {
            ++in.skipped;
            continue;
        }
        double qv = kDefaultQ;
        if (q && *q > 0) qv = *q;
        else if (bw && *bw > 0) qv = std::sqrt(std::exp2(*bw)) / (std::exp2(*bw) - 1);   // bandwidth in octaves -> Q
        f.freqHz = static_cast<float>(std::clamp(*fc, 10.0, 40000.0));
        f.gainDb = needsGain ? static_cast<float>(std::clamp(*gain, -double(kPeqMaxGainDb), double(kPeqMaxGainDb))) : 0.f;
        f.q = static_cast<float>(std::clamp(qv, 0.05, 30.0));
        p.filters.push_back(f);
        ++in.filters;
    }
    if (p.filters.empty()) return std::nullopt;
    p.preampDb = static_cast<float>(std::clamp(preamp, -double(kPeqMaxGainDb), double(kPeqMaxGainDb)));
    return p;
}

std::string formatPeqText(const PeqProfile& p) {
    std::string s = std::format("Preamp: {:.1f} dB\n", p.preampDb);
    int n = 0;
    for (const auto& f : p.filters) {
        if (f.type == PeqType::LowPass || f.type == PeqType::HighPass)
            s += std::format("Filter {}: ON {} Fc {:g} Hz Q {:.2f}\n", ++n, peqTypeCode(f.type), f.freqHz, f.q);
        else
            s += std::format("Filter {}: ON {} Fc {:g} Hz Gain {:.1f} dB Q {:.2f}\n", ++n, peqTypeCode(f.type), f.freqHz, f.gainDb, f.q);
    }
    return s;
}

void ParametricEq::configure(const PeqProfile& p, uint32_t sampleRate, uint32_t channels) {
    const bool formatChanged = sampleRate != rate_ || channels != channels_;
    rate_ = sampleRate;
    channels_ = channels;
    active_ = p.active() && sampleRate > 0 && channels > 0;
    if (!active_) {
        coeffs_.clear();
        types_.clear();
        state_.clear();
        gain_ = 1.f;
        return;
    }
    const size_t n = std::min(p.filters.size(), kPeqMaxFilters);
    std::vector<PeqType> types;
    types.reserve(n);
    for (size_t i = 0; i < n; ++i) types.push_back(p.filters[i].type);
    const bool fresh = formatChanged || types != types_ || state_.size() != n * channels_;
    types_ = std::move(types);
    coeffs_.resize(n);
    for (size_t i = 0; i < n; ++i) coeffs_[i] = peqCoefficients(p.filters[i], sampleRate);
    if (fresh) state_.assign(n * channels_, {});
    gain_ = static_cast<float>(std::pow(10.0, peqGainDb(p, sampleRate) / 20.0));
}

void ParametricEq::reset() {
    for (auto& s : state_) s = {};
}

void ParametricEq::process(float* p, size_t frames) {
    if (!active_ || frames == 0) return;
    const uint32_t ch = channels_;
    // The preamp first: the filters then never see more than the headroom they need.
    if (gain_ != 1.f)
        for (size_t i = 0; i < frames * ch; ++i) p[i] *= gain_;
    for (size_t b = 0; b < coeffs_.size(); ++b) {
        const Biquad k = coeffs_[b];
        for (uint32_t c = 0; c < ch; ++c) {
            State s = state_[b * ch + c];
            float* x = p + c;
            for (size_t i = 0; i < frames; ++i, x += ch) {
                const double in = *x;
                const double out = k.b0 * in + s.z1;
                s.z1 = k.b1 * in - k.a1 * out + s.z2;
                s.z2 = k.b2 * in - k.a2 * out;
                *x = static_cast<float>(out);
            }
            if (std::abs(s.z1) < 1e-20) s.z1 = 0;   // no denormals after long silence
            if (std::abs(s.z2) < 1e-20) s.z2 = 0;
            state_[b * ch + c] = s;
        }
    }
}

} // namespace st::audio
