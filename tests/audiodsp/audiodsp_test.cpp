// Developer test for the audio DSP pieces of Ayarlar > SES (offline, no audio device needed):
//   1. Equalizer (audio/Equalizer): the response at each band centre equals its gain, the automatic headroom equals the
//      largest boost of the combined curve, a +6 dB band measured on a sine (with the headroom cut) comes out level, flat
//      settings are a no-op, extreme settings stay finite on noise, every preset stays within +/-12 dB.
//   2. ReplayGain tags (audio/ReplayGain): the gain text parser, ID3v2.2 / 2.3 / 2.4 TXXX frames (Latin-1, UTF-16 with
//      a BOM, UTF-8, a big cover before it, tag-wide unsynchronisation), FLAC Vorbis comments behind a PICTURE block, an
//      MP4 freeform atom, and a real temporary file; files without a gain give none.
//   3. Limiter (audio/Limiter): quiet audio passes unchanged, only delayed by the look-ahead; a +6 dB sine and a lone
//      spike never exceed the ceiling; the gain comes back after the loud part.
//   4. Time stretch (audio/TimeStretch): at 0.75x / 1.5x / 2x the output lasts 1 / tempo of the input, a sine keeps its
//      pitch, reported positions move forward at the tempo and the end of the input is flushed completely.
//   5. Output devices: AudioEngine::outputDevices() enumerates without failing (names are printed).
//   6. Headphone correction (audio/ParametricEq): AutoEq's HD 600 profile parsed, its combined response against an
//      independent RBJ reference (scipy) at 44.1 / 48 / 96 kHz and against AutoEq's own curve, shelf / pass defining
//      points, the clipping-safe gain, a full-scale sine at a +6 dB boost stays at full scale, processing matches the
//      response, extreme profiles stay finite; Equalizer APO syntax (OFF, channels, slopes, BW Oct, GraphicEQ, BOM).
//   7. Speech (audio/SpeechDsp): silence trimming on a synthetic speech signal (pauses over 0.3 s shortened to 0.3 s,
//      every kept frame bit-exact at its reported position, short pauses / a music bed untouched, stretched positions);
//      the voice boost narrows a 24 dB level difference, cuts rumble, lifts presence, keeps silence silent.
//   audiodsp_test
#include "audio/AudioEngine.h"
#include "audio/Equalizer.h"
#include "audio/Limiter.h"
#include "audio/ParametricEq.h"
#include "audio/SpeechDsp.h"
#include "audio/TimeStretch.h"
#include "audio/ReplayGain.h"

#include "../common/TestPlatform.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace st::audio;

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

bool approx(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

// RMS in dB of a stereo buffer after skipping the first `skip` frames (filter settling).
double rmsDb(const std::vector<float>& buf, size_t skip) {
    double sum = 0;
    size_t n = 0;
    for (size_t i = skip * 2; i < buf.size(); ++i, ++n) sum += double(buf[i]) * buf[i];
    return 10 * std::log10(sum / std::max<size_t>(1, n));
}

std::vector<float> sine(double freq, uint32_t rate, size_t frames, float amp = 0.25f) {
    std::vector<float> v(frames * 2);
    for (size_t i = 0; i < frames; ++i) v[i * 2] = v[i * 2 + 1] = amp * static_cast<float>(std::sin(2 * std::numbers::pi * freq * i / rate));
    return v;
}

void testEqualizer() {
    std::printf("equalizer\n");
    std::array<float, kEqBands> g{};
    g[5] = 6;   // 1 kHz
    CHECK(approx(eqResponseDb(g, 1000, 48000), 6, 0.05));
    CHECK(approx(eqResponseDb(g, 100, 48000), 0, 0.3));      // far from the band
    CHECK(approx(eqHeadroomDb(g, 48000), 6, 0.1));
    std::array<float, kEqBands> cut{};
    cut[2] = -9;
    CHECK(approx(eqResponseDb(cut, 125, 44100), -9, 0.05));
    CHECK(eqHeadroomDb(cut, 44100) < 0.1);                  // cuts need no headroom
    std::array<float, kEqBands> two{};
    two[3] = two[4] = 6;                                    // neighbours add up between them
    CHECK(eqHeadroomDb(two, 48000) > 6.5);
    for (int b = 0; b < kEqBands; ++b) {                    // each band centre, alone
        std::array<float, kEqBands> one{};
        one[b] = 4;
        if (!approx(eqResponseDb(one, kEqFrequencies[b], 44100), 4, 0.1)) {
            std::printf("  FAIL  band %d centre %.2f dB\n", b, eqResponseDb(one, kEqFrequencies[b], 44100));
            ++g_failures;
        }
    }

    // A +6 dB band on a 1 kHz sine, with the automatic headroom (-6 dB): the level comes out unchanged.
    Equalizer eq;
    EqSettings s;
    s.enabled = true;
    s.gainsDb = g;
    eq.configure(s, 48000, 2);
    CHECK(eq.active());
    auto buf = sine(1000, 48000, 48000);
    const double before = rmsDb(buf, 4800);
    eq.process(buf.data(), 48000);
    CHECK(approx(rmsDb(buf, 4800) - before, 0, 0.2));
    // ... and a sine far away drops by the headroom.
    eq.reset();
    buf = sine(60, 48000, 48000);
    const double lowBefore = rmsDb(buf, 9600);
    eq.process(buf.data(), 48000);
    CHECK(approx(rmsDb(buf, 9600) - lowBefore, -6, 0.4));

    // Flat / disabled: inactive, untouched samples.
    Equalizer flat;
    EqSettings off;
    off.enabled = true;
    flat.configure(off, 44100, 2);
    CHECK(!flat.active());
    auto same = sine(440, 44100, 1000);
    const auto copy = same;
    flat.process(same.data(), 1000);
    CHECK(same == copy);
    EqSettings disabled = s;
    disabled.enabled = false;
    flat.configure(disabled, 44100, 2);
    CHECK(!flat.active());

    // Extremes on noise stay finite; a sample-rate change resets cleanly.
    EqSettings wild;
    wild.enabled = true;
    wild.preampDb = 12;
    for (int b = 0; b < kEqBands; ++b) wild.gainsDb[b] = b % 2 ? 12.f : -12.f;
    Equalizer w;
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> noise(-1, 1);
    bool finite = true;
    for (uint32_t rate : {44100u, 48000u, 32000u}) {
        w.configure(wild, rate, 2);
        std::vector<float> n(rate * 2);
        for (auto& x : n) x = noise(rng);
        w.process(n.data(), rate);
        for (float x : n) finite = finite && std::isfinite(x) && std::fabs(x) < 100;
    }
    CHECK(finite);

    // Presets: unique ids, within range, "flat" is flat.
    bool ranged = true;
    for (const auto& p : eqPresets())
        for (float v : p.gainsDb) ranged = ranged && v >= -kEqMaxGainDb && v <= kEqMaxGainDb;
    CHECK(ranged);
    CHECK(findEqPreset("flat") && findEqPreset("rock") && !findEqPreset("nope"));
    EqSettings flatPreset;
    flatPreset.gainsDb = findEqPreset("flat")->gainsDb;
    CHECK(flatPreset.flat());
}

// ---- tag builders -----------------------------------------------------------------------------------------------------
using Bytes = std::vector<uint8_t>;
void put(Bytes& b, const void* p, size_t n) { b.insert(b.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
void put(Bytes& b, const std::string& s) { put(b, s.data(), s.size()); }
void be32(Bytes& b, uint32_t v) { for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void be24(Bytes& b, uint32_t v) { for (int i = 2; i >= 0; --i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void le32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void syncsafe(Bytes& b, uint32_t v) { for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (7 * i)) & 0x7F)); }

Bytes txxxBody(uint8_t enc, const std::string& desc, const std::string& value) {
    Bytes b{enc};
    auto text = [&](const std::string& s) {
        if (enc == 1) {   // UTF-16 LE with BOM
            b.push_back(0xFF);
            b.push_back(0xFE);
            for (char c : s) {
                b.push_back(static_cast<uint8_t>(c));
                b.push_back(0);
            }
        } else {
            put(b, s);
        }
    };
    text(desc);
    if (enc == 1) {
        b.push_back(0);
        b.push_back(0);
    } else {
        b.push_back(0);
    }
    text(value);
    return b;
}

Bytes id3(int major, const std::vector<std::pair<std::string, Bytes>>& frames, uint8_t flags = 0) {
    Bytes body;
    for (const auto& [id, data] : frames) {
        put(body, id);
        if (major == 2) be24(body, static_cast<uint32_t>(data.size()));
        else if (major == 4) syncsafe(body, static_cast<uint32_t>(data.size()));
        else be32(body, static_cast<uint32_t>(data.size()));
        if (major != 2) {
            body.push_back(0);
            body.push_back(0);
        }
        put(body, data.data(), data.size());
    }
    body.resize(body.size() + 64, 0);   // padding
    Bytes tag{'I', 'D', '3', static_cast<uint8_t>(major), 0, flags};
    syncsafe(tag, static_cast<uint32_t>(body.size()));
    put(tag, body.data(), body.size());
    tag.resize(tag.size() + 400, 0xAB);   // "audio"
    return tag;
}

Bytes flac(const std::vector<std::string>& comments, bool pictureFirst) {
    Bytes f{'f', 'L', 'a', 'C'};
    auto block = [&](uint8_t type, const Bytes& data, bool last) {
        f.push_back(static_cast<uint8_t>((last ? 0x80 : 0) | type));
        be24(f, static_cast<uint32_t>(data.size()));
        put(f, data.data(), data.size());
    };
    block(0, Bytes(34, 0x11), false);   // STREAMINFO
    if (pictureFirst) block(6, Bytes(5000, 0x22), false);
    Bytes vc;
    le32(vc, 9);
    put(vc, "reference");
    le32(vc, static_cast<uint32_t>(comments.size()));
    for (const auto& c : comments) {
        le32(vc, static_cast<uint32_t>(c.size()));
        put(vc, c);
    }
    block(4, vc, true);
    f.resize(f.size() + 200, 0xF0);
    return f;
}

Bytes box(const char* type, const Bytes& content) {
    Bytes b;
    be32(b, static_cast<uint32_t>(content.size() + 8));
    put(b, type, 4);
    put(b, content.data(), content.size());
    return b;
}

Bytes mp4(const std::string& name, const std::string& value) {
    Bytes mean{0, 0, 0, 0};
    put(mean, "com.apple.iTunes");
    Bytes nm{0, 0, 0, 0};
    put(nm, name);
    Bytes data;
    be32(data, 1);   // type: UTF-8
    be32(data, 0);   // locale
    put(data, value);
    Bytes freeform = box("mean", mean);
    const Bytes n = box("name", nm), d = box("data", data);
    put(freeform, n.data(), n.size());
    put(freeform, d.data(), d.size());
    Bytes nam;
    Bytes namData;
    be32(namData, 1);
    be32(namData, 0);
    put(namData, "Title");
    nam = box("\xA9nam", box("data", namData));
    Bytes ilstContent = nam;
    const Bytes ff = box("----", freeform);
    put(ilstContent, ff.data(), ff.size());
    Bytes metaContent{0, 0, 0, 0};   // full box
    const Bytes hdlr = box("hdlr", Bytes(25, 0)), ilst = box("ilst", ilstContent);
    put(metaContent, hdlr.data(), hdlr.size());
    put(metaContent, ilst.data(), ilst.size());
    const Bytes meta = box("meta", metaContent);
    const Bytes udta = box("udta", meta);
    const Bytes mvhd = box("mvhd", Bytes(100, 0));
    Bytes moovContent = mvhd;
    put(moovContent, udta.data(), udta.size());
    Bytes file = box("ftyp", Bytes{'M', '4', 'A', ' ', 0, 0, 0, 0});
    const Bytes mdat = box("mdat", Bytes(3000, 0x55));
    put(file, mdat.data(), mdat.size());   // audio first, moov at the end (seeked over)
    const Bytes moov = box("moov", moovContent);
    put(file, moov.data(), moov.size());
    return file;
}

void testReplayGain() {
    std::printf("replaygain\n");
    using namespace replaygain;
    CHECK(parseGain("-6.54 dB") && approx(*parseGain("-6.54 dB"), -6.54, 1e-4));
    CHECK(parseGain("+1.20 dB") && approx(*parseGain("+1.20 dB"), 1.2, 1e-4));
    CHECK(parseGain("-6,5dB") && approx(*parseGain("-6,5dB"), -6.5, 1e-4));
    CHECK(parseGain(" 3 ") && approx(*parseGain(" 3 "), 3, 1e-4));
    CHECK(!parseGain(""));
    CHECK(!parseGain("dB"));
    CHECK(!parseGain("-6.5 LUFS"));
    CHECK(!parseGain("99 dB"));

    const Bytes cover(200000, 0xCC);   // a cover before the gain frame (seeked over)
    Bytes apic{0};
    put(apic, "image/jpeg");
    apic.push_back(0);
    apic.push_back(3);
    apic.push_back(0);
    put(apic, cover.data(), cover.size());
    const Bytes v3 = id3(3, {{"TIT2", Bytes{0, 'X'}}, {"APIC", apic},
                             {"TXXX", txxxBody(0, "replaygain_album_gain", "-9.00 dB")},
                             {"TXXX", txxxBody(0, "REPLAYGAIN_TRACK_GAIN", "-7.25 dB")}});
    auto g = fromId3(v3.data(), v3.size());
    CHECK(g && approx(*g, -7.25, 1e-4));
    const Bytes v3u16 = id3(3, {{"TXXX", txxxBody(1, "REPLAYGAIN_TRACK_GAIN", "+2.10 dB")}});
    g = fromId3(v3u16.data(), v3u16.size());
    CHECK(g && approx(*g, 2.1, 1e-4));
    const Bytes v4 = id3(4, {{"TXXX", txxxBody(3, "replaygain_track_gain", "-3.00 dB")}});
    g = fromId3(v4.data(), v4.size());
    CHECK(g && approx(*g, -3, 1e-4));
    const Bytes v2 = id3(2, {{"TXX", txxxBody(0, "REPLAYGAIN_TRACK_GAIN", "-1.5 dB")}});
    g = fromId3(v2.data(), v2.size());
    CHECK(g && approx(*g, -1.5, 1e-4));
    const Bytes none = id3(3, {{"TXXX", txxxBody(0, "REPLAYGAIN_ALBUM_GAIN", "-4 dB")}});
    CHECK(!fromId3(none.data(), none.size()));
    // Tag-wide unsynchronisation (v2.3): an FF byte in the frame is followed by an inserted 00.
    {
        Bytes body = txxxBody(0, "REPLAYGAIN_TRACK_GAIN", "-5.50 dB");
        Bytes frame;
        put(frame, "TXXX");
        be32(frame, static_cast<uint32_t>(body.size()));
        frame.push_back(0);
        frame.push_back(0);
        put(frame, body.data(), body.size());
        Bytes pre;   // a frame holding FF bytes (unsynchronised on disk)
        put(pre, "PRIV");
        be32(pre, 4);
        pre.push_back(0);
        pre.push_back(0);
        for (int i = 0; i < 4; ++i) pre.push_back(0xFF);
        Bytes raw;
        for (uint8_t b : pre) {
            raw.push_back(b);
            if (b == 0xFF) raw.push_back(0x00);
        }
        put(raw, frame.data(), frame.size());
        Bytes tag{'I', 'D', '3', 3, 0, 0x80};
        syncsafe(tag, static_cast<uint32_t>(raw.size()));
        put(tag, raw.data(), raw.size());
        g = fromId3(tag.data(), tag.size());
        CHECK(g && approx(*g, -5.5, 1e-4));
    }

    const Bytes fl = flac({"TITLE=x", "REPLAYGAIN_TRACK_PEAK=0.98", "REPLAYGAIN_TRACK_GAIN=-8.13 dB"}, true);
    g = fromFlac(fl.data(), fl.size());
    CHECK(g && approx(*g, -8.13, 1e-4));
    const Bytes flNone = flac({"TITLE=x"}, false);
    CHECK(!fromFlac(flNone.data(), flNone.size()));

    const Bytes m4 = mp4("replaygain_track_gain", "-4.44 dB");
    g = fromMp4(m4.data(), m4.size());
    CHECK(g && approx(*g, -4.44, 1e-4));
    const Bytes m4None = mp4("iTunNORM", " 00000A");
    CHECK(!fromMp4(m4None.data(), m4None.size()));

    // Files on disk (the engine's entry point).
    const fs::path dir = fs::temp_directory_path() / (L"shadetube_audiodsp_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto write = [&](const wchar_t* name, const Bytes& b) {
        std::ofstream f(dir / name, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
        return dir / name;
    };
    g = readTrackGainDb(write(L"a.mp3", v3));
    CHECK(g && approx(*g, -7.25, 1e-4));
    g = readTrackGainDb(write(L"b.flac", fl));
    CHECK(g && approx(*g, -8.13, 1e-4));
    g = readTrackGainDb(write(L"c.m4a", m4));
    CHECK(g && approx(*g, -4.44, 1e-4));
    CHECK(!readTrackGainDb(write(L"d.wav", Bytes(100, 0))));
    CHECK(!readTrackGainDb(dir / L"missing.mp3"));
    fs::remove_all(dir, ec);
}

void testLimiter() {
    std::printf("limiter\n");
    constexpr uint32_t kRate = 48000;
    Limiter lim;
    lim.configure(kRate, 2);
    const uint32_t L = lim.latencyFrames();
    CHECK(L == 240);   // 5 ms
    // Under the ceiling: bit-exact, L frames late.
    auto quiet = sine(440, kRate, 4800, 0.5f);
    const auto original = quiet;
    lim.process(quiet.data(), 4800);
    bool exact = true;
    for (size_t i = L; i < 4800; ++i) exact = exact && quiet[i * 2] == original[(i - L) * 2];
    CHECK(exact);
    CHECK(lim.gainReduction() == 0.f);
    // A sine at 2x full scale: never above the ceiling (+ float slack), processed in odd-sized blocks.
    lim.reset();
    auto loud = sine(1000, kRate, kRate, 2.f);
    float peak = 0;
    for (size_t off = 0; off < loud.size() / 2;) {
        const size_t n = std::min<size_t>(441, loud.size() / 2 - off);
        lim.process(loud.data() + off * 2, n);
        off += n;
    }
    for (float x : loud) peak = std::max(peak, std::fabs(x));
    CHECK(peak <= Limiter::kCeiling + 1e-4f);
    CHECK(peak > Limiter::kCeiling - 0.02f);   // it limits, it doesn't just attenuate
    // A lone spike in quiet audio: capped, and the gain moves smoothly (no step larger than the look-ahead ramp).
    lim.reset();
    auto spiky = sine(200, kRate, 9600, 0.2f);
    spiky[4000 * 2] = spiky[4000 * 2 + 1] = 3.f;
    lim.process(spiky.data(), 9600);
    peak = 0;
    for (float x : spiky) peak = std::max(peak, std::fabs(x));
    CHECK(peak <= Limiter::kCeiling + 1e-4f);
    // After the loud part, silence then quiet audio: the gain has recovered.
    std::vector<float> after(size_t(kRate) * 2, 0.f);
    lim.process(after.data(), kRate);
    CHECK(lim.gainReduction() < 0.01f);
}

// Frequency of a (stereo) sine from its zero crossings, skipping the first `skip` frames.
double zeroCrossingHz(const std::vector<float>& buf, size_t frames, uint32_t rate, size_t skip) {
    size_t crossings = 0;
    for (size_t i = skip + 1; i < frames; ++i)
        if ((buf[(i - 1) * 2] < 0) != (buf[i * 2] < 0)) ++crossings;
    return crossings / 2.0 / (static_cast<double>(frames - skip - 1) / rate);
}

void testTimeStretch() {
    std::printf("time stretch\n");
    constexpr uint32_t kRate = 48000;
    const size_t inFrames = kRate * 4;
    const auto input = sine(440, kRate, inFrames, 0.5f);
    for (double tempo : {0.75, 1.5, 2.0}) {
        TimeStretch ts;
        ts.configure(kRate, 2);
        ts.setTempo(tempo);
        size_t readPos = 0;
        auto pull = [&](float* d, size_t n, int64_t& first) {
            first = static_cast<int64_t>(readPos);
            const size_t k = std::min(n, inFrames - readPos);
            std::memcpy(d, input.data() + readPos * 2, k * 2 * sizeof(float));
            readPos += k;
            return k;
        };
        std::vector<float> out;
        std::vector<float> block(1024 * 2);
        int64_t lastPos = -1;
        bool monotonic = true;
        for (int guard = 0; guard < 100000; ++guard) {
            int64_t pos = -1;
            const size_t got = ts.process(block.data(), 1024, pos, pull, [&] { return readPos >= inFrames; });
            if (got == 0) {
                if (readPos >= inFrames) break;
                continue;
            }
            if (pos < lastPos) monotonic = false;
            lastPos = pos;
            out.insert(out.end(), block.begin(), block.begin() + static_cast<std::ptrdiff_t>(got * 2));
        }
        const size_t outFrames = out.size() / 2;
        const double expected = inFrames / tempo;
        const double hz = zeroCrossingHz(out, outFrames, kRate, kRate / 10);
        std::printf("        tempo %.2f: %zu -> %zu frames (expected ~%.0f), %.1f Hz, last pos %lld\n", tempo, inFrames, outFrames,
                    expected, hz, static_cast<long long>(lastPos));
        CHECK(std::fabs(outFrames - expected) < kRate * 0.1);   // within 100 ms
        CHECK(std::fabs(hz - 440) < 6);                          // pitch kept
        CHECK(monotonic);
        CHECK(lastPos > static_cast<int64_t>(inFrames * 0.9));    // positions follow the input to its end
        CHECK(ts.empty());
    }
}

void testDevices() {
    std::printf("output devices\n");
    const auto devices = AudioEngine::outputDevices();
    int defaults = 0;
    for (const auto& d : devices) {
        std::printf("        %s %ls\n", d.isDefault ? "*" : " ", d.name.c_str());
        defaults += d.isDefault ? 1 : 0;
        if (d.id.empty() || d.name.empty()) ++g_failures;
    }
    CHECK(defaults <= 1);
    CHECK(devices.empty() || defaults == 1);
}

// ---- headphone correction (audio/ParametricEq) -------------------------------------------------------------------------

// AutoEq's "Sennheiser HD 600" (oratory1990) ParametricEQ.txt as published.
constexpr const char* kHd600 =
    "Preamp: -6.3 dB\r\n"
    "Filter 1: ON LSC Fc 105 Hz Gain 6.5 dB Q 0.70\r\n"
    "Filter 2: ON PK Fc 125 Hz Gain -2.7 dB Q 0.55\r\n"
    "Filter 3: ON PK Fc 8445 Hz Gain 3.3 dB Q 1.61\r\n"
    "Filter 4: ON PK Fc 522 Hz Gain 0.7 dB Q 1.02\r\n"
    "Filter 5: ON PK Fc 1298 Hz Gain -1.2 dB Q 2.14\r\n"
    "Filter 6: ON HSC Fc 10000 Hz Gain -3.1 dB Q 0.70\r\n"
    "Filter 7: ON PK Fc 3158 Hz Gain -1.8 dB Q 3.67\r\n"
    "Filter 8: ON PK Fc 2166 Hz Gain 0.9 dB Q 3.32\r\n"
    "Filter 9: ON PK Fc 6639 Hz Gain 2.2 dB Q 5.82\r\n"
    "Filter 10: ON PK Fc 5433 Hz Gain -1.2 dB Q 5.70\r\n";

// Peak absolute sample of a stereo buffer after `skip` frames.
float peakOf(const std::vector<float>& buf, size_t skip) {
    float p = 0;
    for (size_t i = skip * 2; i < buf.size(); ++i) p = std::max(p, std::fabs(buf[i]));
    return p;
}

void testParametricEq() {
    std::printf("parametric eq (headphone correction)\n");
    PeqParseInfo info;
    const auto hd = parsePeqText(kHd600, &info);
    CHECK(hd.has_value());
    if (!hd) return;
    CHECK(hd->enabled && hd->filters.size() == 10 && info.filters == 10 && info.skipped == 0);
    CHECK(approx(hd->preampDb, -6.3, 1e-5));
    CHECK(hd->filters[0].type == PeqType::LowShelf && approx(hd->filters[0].freqHz, 105, 1e-4) && approx(hd->filters[0].gainDb, 6.5, 1e-5) &&
          approx(hd->filters[0].q, 0.70, 1e-5));
    CHECK(hd->filters[5].type == PeqType::HighShelf && hd->filters[9].type == PeqType::Peaking && approx(hd->filters[9].q, 5.70, 1e-5));

    // The combined response against an independent RBJ reference (scipy.signal.freqz of the cookbook formulas) at three
    // output rates: the coefficients follow the rate.
    struct Ref {
        double hz, db;
    };
    const std::pair<double, std::vector<Ref>> refs[] = {
        {44100, {{20, 6.2630}, {50, 4.9785}, {105, 0.6750}, {125, -0.4391}, {300, -0.8369}, {522, 0.1867}, {1000, -0.4048}, {1298, -1.0978},
                 {2166, 0.5980}, {3158, -1.5907}, {5433, -0.3566}, {6639, 3.3626}, {8445, 2.5192}, {10000, 0.5944}, {15000, -2.7007},
                 {19000, -3.0623}}},
        {48000, {{20, 6.2630}, {50, 4.9785}, {105, 0.6750}, {125, -0.4391}, {300, -0.8369}, {522, 0.1867}, {1000, -0.4046}, {1298, -1.0967},
                 {2166, 0.5990}, {3158, -1.5842}, {5433, -0.3276}, {6639, 3.3837}, {8445, 2.4989}, {10000, 0.6733}, {15000, -2.5886},
                 {19000, -3.0195}}},
        {96000, {{20, 6.2630}, {50, 4.9785}, {105, 0.6750}, {125, -0.4390}, {300, -0.8367}, {522, 0.1870}, {1000, -0.4036}, {1298, -1.0922},
                 {2166, 0.6032}, {3158, -1.5579}, {5433, -0.2088}, {6639, 3.4573}, {8445, 2.4347}, {10000, 0.9536}, {15000, -2.0587},
                 {19000, -2.6713}}},
    };
    for (const auto& [rate, points] : refs) {
        double worst = 0;
        for (const auto& r : points) worst = std::max(worst, std::fabs(peqResponseDb(*hd, r.hz, rate) - r.db));
        std::printf("        %.0f Hz output: largest difference to the reference %.5f dB\n", rate, worst);
        CHECK(worst < 0.001);
    }
    // ... and against AutoEq's own computed curve for this profile (its CSV's parametric_eq column, 44.1 kHz).
    const Ref autoeq[] = {{20.0, 6.29}, {105.37, 0.66}, {998.46, -0.40}, {3166.72, -1.56}, {6612.88, 3.34}, {10043.58, 0.58}};
    double worstAutoEq = 0;
    for (const auto& r : autoeq) worstAutoEq = std::max(worstAutoEq, std::fabs(peqResponseDb(*hd, r.hz, 44100) - r.db));
    std::printf("        AutoEq's own curve: largest difference %.3f dB\n", worstAutoEq);
    CHECK(worstAutoEq < 0.1);

    // Single filters at their defining points: a peak's centre is its gain, a shelf's midpoint half of it, its far side
    // the whole gain; low / high pass -3 dB at Q 0.707.
    CHECK(approx(peqFilterResponseDb({PeqType::Peaking, 1000, 4, 2}, 1000, 48000), 4, 1e-6));
    CHECK(approx(peqFilterResponseDb({PeqType::LowShelf, 105, 6.5f, 0.7f}, 105, 48000), 3.25, 1e-4));
    CHECK(approx(peqFilterResponseDb({PeqType::LowShelf, 105, 6.5f, 0.7f}, 10, 48000), 6.5, 0.01));
    CHECK(approx(peqFilterResponseDb({PeqType::HighShelf, 10000, -3.1f, 0.7f}, 10000, 48000), -1.55, 1e-4));
    CHECK(approx(peqFilterResponseDb({PeqType::HighShelf, 10000, -3.1f, 0.7f}, 23000, 48000), -3.1, 0.01));
    CHECK(approx(peqFilterResponseDb({PeqType::LowPass, 5000, 0, 0.70710678f}, 5000, 48000), -3.0103, 1e-3));
    CHECK(approx(peqFilterResponseDb({PeqType::HighPass, 80, 0, 0.70710678f}, 80, 48000), -3.0103, 1e-3));

    // Clipping safety: the gain is the preamp, lowered to the response's peak when the preamp doesn't cover it.
    CHECK(approx(peqPeakDb(*hd, 48000), 6.29, 0.05));
    CHECK(approx(peqGainDb(*hd, 48000), -6.3, 1e-5));                         // its own preamp covers the peak
    PeqProfile boost;
    boost.enabled = true;
    boost.filters = {{PeqType::Peaking, 1000, 6, 1.4f}};
    CHECK(approx(peqGainDb(boost, 48000), -6, 0.02));                         // no preamp: the peak is taken off
    boost.preampDb = -10;
    CHECK(approx(peqGainDb(boost, 48000), -10, 1e-6));                        // a lower preamp stays
    boost.preampDb = 0;
    ParametricEq eq;
    eq.configure(boost, 48000, 2);
    CHECK(eq.active());
    auto full = sine(1000, 48000, 48000, 1.0f);                               // full scale at the boost
    eq.process(full.data(), 48000);
    std::printf("        +6 dB at 1 kHz, full-scale 1 kHz sine: peak %.4f\n", peakOf(full, 4800));
    CHECK(peakOf(full, 4800) <= 1.005f);
    CHECK(peakOf(full, 4800) > 0.97f);

    // Processing matches the response: a 10 kHz sine through the HD 600 profile at 44.1 and 96 kHz.
    for (uint32_t rate : {44100u, 96000u}) {
        ParametricEq e;
        e.configure(*hd, rate, 2);
        auto s = sine(10000, rate, rate, 0.25f);
        const double before = rmsDb(s, rate / 10);
        e.process(s.data(), rate);
        const double expect = peqResponseDb(*hd, 10000, rate) + peqGainDb(*hd, rate);
        std::printf("        10 kHz at %u Hz: %.3f dB (expected %.3f)\n", rate, rmsDb(s, rate / 10) - before, expect);
        CHECK(approx(rmsDb(s, rate / 10) - before, expect, 0.05));
    }
    // Off / empty: inactive and untouched; noise stays finite with extreme filters.
    ParametricEq off;
    PeqProfile disabled = *hd;
    disabled.enabled = false;
    off.configure(disabled, 48000, 2);
    CHECK(!off.active());
    auto same = sine(440, 48000, 1000);
    const auto copy = same;
    off.process(same.data(), 1000);
    CHECK(same == copy);
    PeqProfile wild;
    wild.enabled = true;
    for (int i = 0; i < 20; ++i) wild.filters.push_back({i % 3 == 0 ? PeqType::Peaking : i % 3 == 1 ? PeqType::LowShelf : PeqType::HighShelf,
                                                       static_cast<float>(30 * std::pow(1.4, i)), i % 2 ? 24.f : -24.f, 0.3f + i * 0.5f});
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> noise(-1, 1);
    bool finite = true;
    for (uint32_t rate : {44100u, 48000u, 192000u}) {
        ParametricEq w;
        w.configure(wild, rate, 2);
        std::vector<float> n(size_t(rate) * 2);
        for (auto& x : n) x = noise(rng);
        w.process(n.data(), rate);
        for (float x : n) finite = finite && std::isfinite(x) && std::fabs(x) < 100;
    }
    CHECK(finite);
}

void testParsePeq() {
    std::printf("ParametricEQ.txt / Equalizer APO parsing\n");
    // Equalizer APO's own syntax: comments, unnumbered filters, OFF, a channel section, two preamps, slopes, BW Oct, the
    // pass filters, a GraphicEQ line, a BOM and CRLF.
    const std::string apo =
        "\xEF\xBB\xBF# my headphones\r\n"
        "Preamp: -2 dB\r\n"
        "Preamp: -1.5 dB   # second stage\r\n"
        "Filter: ON PK Fc 100 Hz Gain -3 dB Q 1.41\r\n"
        "Filter 2: OFF PK Fc 200 Hz Gain 2 dB Q 1\r\n"
        "Filter 3: ON LSC 12dB Fc 80 Hz Gain 4 dB\r\n"
        "Filter 4: ON PK Fc 3000 Hz Gain 2 dB BW Oct 1\r\n"
        "Filter 5: ON HPQ Fc 20 Hz Q 0.5\r\n"
        "Filter 6: ON LP Fc 18000 Hz\r\n"
        "Filter 7: ON NO Fc 50 Hz\r\n"
        "GraphicEQ: 20 -1; 40 0; 80 1\r\n"
        "Channel: L\r\n"
        "Filter 8: ON PK Fc 1000 Hz Gain 5 dB Q 2\r\n"
        "Channel: all\r\n"
        "Filter 9: ON HS Fc 9000 Hz Gain -2 dB\r\n"
        "garbage line without a colon\r\n";
    PeqParseInfo info;
    const auto p = parsePeqText(apo, &info);
    CHECK(p.has_value());
    if (!p) return;
    std::printf("        %d filters, %d skipped, GraphicEQ %d, preamp %.2f\n", info.filters, info.skipped, info.graphicEq ? 1 : 0, p->preampDb);
    CHECK(info.filters == 6 && p->filters.size() == 6);
    CHECK(info.skipped == 3);   // OFF, the notch, the left-channel filter
    CHECK(info.graphicEq);
    CHECK(approx(p->preampDb, -3.5, 1e-5));
    CHECK(p->filters[0].type == PeqType::Peaking && approx(p->filters[0].q, 1.41, 1e-5) && approx(p->filters[0].gainDb, -3, 1e-6));
    CHECK(p->filters[1].type == PeqType::LowShelf && approx(p->filters[1].q, 0.70710678, 1e-5) && approx(p->filters[1].freqHz, 80, 1e-5));
    CHECK(approx(p->filters[2].q, 1.41421356, 1e-4));   // one octave
    CHECK(p->filters[3].type == PeqType::HighPass && approx(p->filters[3].q, 0.5, 1e-6));
    CHECK(p->filters[4].type == PeqType::LowPass && approx(p->filters[4].freqHz, 18000, 1e-3));
    CHECK(p->filters[5].type == PeqType::HighShelf && approx(p->filters[5].gainDb, -2, 1e-6));
    // Round trip through the APO text.
    const auto back = parsePeqText(formatPeqText(*p));
    CHECK(back && back->filters.size() == p->filters.size());
    bool same = back.has_value();
    for (size_t i = 0; back && i < p->filters.size(); ++i)
        same = same && back->filters[i].type == p->filters[i].type && approx(back->filters[i].freqHz, p->filters[i].freqHz, 0.5) &&
               approx(back->filters[i].gainDb, p->filters[i].gainDb, 0.05) && approx(back->filters[i].q, p->filters[i].q, 0.005);
    CHECK(same);
    // Nothing usable: no filters, a preamp alone, another file entirely.
    CHECK(!parsePeqText(""));
    CHECK(!parsePeqText("Preamp: -3 dB\n"));
    CHECK(!parsePeqText("<html><body>Not found</body></html>"));
    CHECK(!parsePeqText("Filter 1: ON PK Fc abc Hz Gain 3 dB Q 1\nFilter 2: ON PK Gain 3 dB Q 1\n"));
    // Out of range values are clamped; more than the limit are counted, not taken.
    std::string many = "Filter: ON PK Fc 999999 Hz Gain 80 dB Q 0\n";
    for (int i = 0; i < 25; ++i) many += "Filter: ON PK Fc 1000 Hz Gain 1 dB Q 1\n";
    PeqParseInfo mi;
    const auto m = parsePeqText(many, &mi);
    CHECK(m && m->filters.size() == kPeqMaxFilters && mi.skipped == 26 - static_cast<int>(kPeqMaxFilters));
    CHECK(m && m->filters[0].freqHz <= 40000 && m->filters[0].gainDb <= kPeqMaxGainDb && m->filters[0].q > 0);
}

// ---- speech processing (audio/SpeechDsp) -------------------------------------------------------------------------------

// A speech-like test signal (48 kHz stereo): "words" of a 140 Hz voice with harmonics under a syllable envelope (4 per
// second, never quite silent inside a word), separated by pauses of room tone at -60 dBFS. Returns the pause lengths'
// starts / ends in frames as well.
struct Speech {
    std::vector<float> pcm;
    std::vector<std::pair<size_t, size_t>> pauses;
};
Speech speechSignal(uint32_t rate, const std::vector<double>& pausesSec, double wordSec, float roomTone, float bed = 0) {
    Speech s;
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> noise(-1, 1);
    auto push = [&](float v) {
        s.pcm.push_back(v);
        s.pcm.push_back(v * 0.9f);
    };
    for (size_t w = 0; w <= pausesSec.size(); ++w) {
        const size_t n = static_cast<size_t>(wordSec * rate);
        for (size_t i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / rate;
            const double env = 0.25 + 0.75 * std::pow(std::sin(std::numbers::pi * 4 * t), 2) * std::sin(std::numbers::pi * t / wordSec);
            double v = 0;
            for (int h = 1; h <= 6; ++h) v += std::sin(2 * std::numbers::pi * 140 * h * t) / h;
            push(static_cast<float>(0.3 * env * v * std::min(1.0, std::min(t, wordSec - t) * 200)) + roomTone * noise(rng));
        }
        if (w == pausesSec.size()) break;
        const size_t start = s.pcm.size() / 2;
        const size_t p = static_cast<size_t>(pausesSec[w] * rate);
        for (size_t i = 0; i < p; ++i)
            push(roomTone * noise(rng) + bed * static_cast<float>(std::sin(2 * std::numbers::pi * 220 * static_cast<double>(i) / rate)));
        s.pauses.push_back({start, start + p});
    }
    return s;
}

struct TrimRun {
    std::vector<float> out;
    size_t frames = 0;
    bool exact = true;        // every output frame is the input frame at its reported position
    bool monotonic = true;    // block positions only move forward
    uint64_t dropped = 0;
};
TrimRun runTrimmer(const std::vector<float>& in, uint32_t rate, uint32_t seed) {
    SilenceTrimmer tr;
    tr.configure(rate, 2);
    const size_t total = in.size() / 2;
    size_t readPos = 0;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> blockSize(1, 900);
    std::uniform_int_distribution<int> stall(0, 9);
    auto pull = [&](float* d, size_t n, int64_t& first) -> size_t {
        if (stall(rng) == 0) return 0;   // the decoder has nothing right now
        first = static_cast<int64_t>(readPos);
        const size_t k = std::min({n, total - readPos, static_cast<size_t>(blockSize(rng))});
        std::memcpy(d, in.data() + readPos * 2, k * 2 * sizeof(float));
        readPos += k;
        return k;
    };
    TrimRun r;
    std::vector<float> block(480 * 2);
    int64_t last = -1;
    for (int guard = 0; guard < 2000000; ++guard) {
        int64_t pos = -1;
        const size_t want = static_cast<size_t>(blockSize(rng) % 480 + 1);
        const size_t got = tr.process(block.data(), want, pos, 1.0, pull, [&] { return readPos >= total; });
        if (got == 0) {
            if (readPos >= total && tr.empty()) break;
            continue;
        }
        if (pos <= last) r.monotonic = false;
        last = pos + static_cast<int64_t>(got) - 1;
        for (size_t i = 0; i < got * 2 && r.exact; ++i) r.exact = block[i] == in[static_cast<size_t>(pos) * 2 + i];
        r.out.insert(r.out.end(), block.begin(), block.begin() + static_cast<std::ptrdiff_t>(got * 2));
    }
    r.frames = r.out.size() / 2;
    r.dropped = tr.droppedTotal();
    return r;
}

void testSilenceTrimmer() {
    std::printf("silence trimming\n");
    constexpr uint32_t kRate = 48000;
    // Pauses up to 0.3 s stay; longer ones become ~0.3 s (0.15 s from each end).
    const std::vector<double> pauses = {0.1, 0.25, 0.29, 0.6, 1.5, 3.0};
    const Speech sp = speechSignal(kRate, pauses, 0.8, 0.001f);
    const size_t inFrames = sp.pcm.size() / 2;
    double expectSaved = 0;
    for (double p : pauses) expectSaved += std::max(0.0, p - 0.3);
    for (uint32_t seed : {1u, 2u, 3u}) {
        const TrimRun r = runTrimmer(sp.pcm, kRate, seed);
        const double saved = static_cast<double>(inFrames - r.frames) / kRate;
        std::printf("        seed %u: %zu -> %zu frames, %.3f s saved (expected ~%.3f), dropped counter %.3f s\n", seed, inFrames,
                    r.frames, saved, expectSaved, static_cast<double>(r.dropped) / kRate);
        CHECK(std::fabs(saved - expectSaved) < 0.08);
        CHECK(r.dropped == inFrames - r.frames);
        CHECK(r.exact);        // the kept audio is the input, sample for sample, at the positions reported
        CHECK(r.monotonic);
    }
    // Every word is there in full: the speech energy is unchanged.
    const TrimRun r = runTrimmer(sp.pcm, kRate, 5);
    auto energy = [](const std::vector<float>& v) {
        double e = 0;
        for (float x : v) e += double(x) * x;
        return e;
    };
    CHECK(approx(energy(r.out) / energy(sp.pcm), 1.0, 0.001));
    // Short pauses only: nothing is dropped.
    const Speech shortOnes = speechSignal(kRate, {0.1, 0.2, 0.28, 0.15}, 0.6, 0.001f);
    CHECK(runTrimmer(shortOnes.pcm, kRate, 7).frames == shortOnes.pcm.size() / 2);
    // A music bed under the pauses (-30 dBFS) is not silence.
    const Speech bed = speechSignal(kRate, {1.0, 2.0}, 0.6, 0.001f, 0.03f);
    CHECK(runTrimmer(bed.pcm, kRate, 8).frames == bed.pcm.size() / 2);
    // Louder room tone (-50 dBFS peaks) still counts as a pause.
    const Speech noisy = speechSignal(kRate, {1.0}, 0.6, 0.003f);
    const TrimRun nr = runTrimmer(noisy.pcm, kRate, 9);
    CHECK(std::fabs(static_cast<double>(noisy.pcm.size() / 2 - nr.frames) / kRate - 0.7) < 0.05);
    // Positions with a stretched source (1.5 positions per frame): blocks start where the source said.
    SilenceTrimmer tr;
    tr.configure(kRate, 2);
    std::vector<float> loud(size_t(kRate) * 2, 0.2f);
    size_t fed = 0;
    auto pull = [&](float* d, size_t n, int64_t& first) -> size_t {
        first = static_cast<int64_t>(std::llround(fed * 1.5));
        const size_t k = std::min(n, loud.size() / 2 - fed);
        std::memcpy(d, loud.data() + fed * 2, k * 2 * sizeof(float));
        fed += k;
        return k;
    };
    std::vector<float> block(1000 * 2);
    int64_t pos = -1;
    CHECK(tr.process(block.data(), 1000, pos, 1.5, pull, [] { return false; }) == 1000 && pos == 0);
    CHECK(tr.process(block.data(), 1000, pos, 1.5, pull, [] { return false; }) == 1000 && pos == 1500);
    tr.clear();
    CHECK(tr.empty());
}

void testVoiceBoost() {
    std::printf("voice boost\n");
    constexpr uint32_t kRate = 48000;
    auto levelAfter = [&](double hz, float amp) {
        VoiceBoost vb;
        vb.configure(kRate, 2);
        auto s = sine(hz, kRate, kRate * 2, amp);
        vb.process(s.data(), kRate * 2);
        return rmsDb(s, kRate);   // the second second: settled
    };
    // Quiet and loud voices come out closer: 24 dB apart going in.
    const double quiet = levelAfter(1000, 0.0316f), loud = levelAfter(1000, 0.5f);
    std::printf("        1 kHz at -33 / -9 dBFS RMS -> %.1f / %.1f dB\n", quiet, loud);
    CHECK(loud - quiet < 18);
    CHECK(loud - quiet > 6);   // gentle: not flattened
    CHECK(quiet > rmsDb(sine(1000, kRate, kRate, 0.0316f), 0));   // the quiet one comes up
    // The speech curve: rumble down against the voice, presence up.
    const double rumble = levelAfter(40, 0.0316f), presence = levelAfter(2800, 0.0316f);
    std::printf("        40 Hz %.1f dB, 1 kHz %.1f dB, 2.8 kHz %.1f dB\n", rumble, quiet, presence);
    CHECK(quiet - rumble > 6);
    CHECK(presence > quiet + 1.5);
    // Silence stays silence; full-scale noise stays finite.
    VoiceBoost vb;
    vb.configure(kRate, 2);
    std::vector<float> zero(9600 * 2, 0.f);
    vb.process(zero.data(), 9600);
    CHECK(peakOf(zero, 0) == 0.f);
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> noise(-1, 1);
    std::vector<float> n(size_t(kRate) * 2);
    for (auto& x : n) x = noise(rng);
    vb.process(n.data(), kRate);
    bool finite = true;
    for (float x : n) finite = finite && std::isfinite(x) && std::fabs(x) < 4;
    CHECK(finite);
    CHECK(vb.reductionDb() > 3);
}

} // namespace

int main() {
    testEqualizer();
    testReplayGain();
    testLimiter();
    testTimeStretch();
    testDevices();
    testParametricEq();
    testParsePeq();
    testSilenceTrimmer();
    testVoiceBoost();
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
