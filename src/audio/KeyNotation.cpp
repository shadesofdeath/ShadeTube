#include "audio/KeyNotation.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace st::audio::key {

namespace {
constexpr const char* kMajorNames[12] = {"C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
constexpr const char* kMinorNames[12] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "G#", "A", "Bb", "B"};

int majorTonicOf(int number) { return ((7 * (number - 8)) % 12 + 12) % 12; }   // 7 is its own inverse mod 12

std::string trimmed(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        // ♯ (E2 99 AF) / ♭ (E2 99 AD) / ♮ ignored
        if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x99) {
            const unsigned char d = static_cast<unsigned char>(s[i + 2]);
            if (d == 0xAF) out += '#';
            else if (d == 0xAD) out += 'b';
            i += 2;
            continue;
        }
        out += static_cast<char>(c);
    }
    size_t a = 0, b = out.size();
    while (a < b && std::isspace(static_cast<unsigned char>(out[a]))) ++a;
    while (b > a && (std::isspace(static_cast<unsigned char>(out[b - 1])) || out[b - 1] == '\0')) --b;
    return out.substr(a, b - a);
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

int relative(int k) {
    if (!valid(k)) return kNone;
    return isMinor(k) ? make(tonic(k) + 3, false) : make(tonic(k) + 9, true);
}

int camelotNumber(int k) {
    if (!valid(k)) return 0;
    const int major = isMinor(k) ? (tonic(k) + 3) % 12 : tonic(k);
    return (7 * major + 7) % 12 + 1;
}

std::string name(int k) {
    if (!valid(k)) return {};
    return isMinor(k) ? std::string(kMinorNames[tonic(k)]) + "m" : std::string(kMajorNames[tonic(k)]);
}

std::string camelot(int k) {
    if (!valid(k)) return {};
    return std::to_string(camelotNumber(k)) + (isMinor(k) ? "A" : "B");
}

std::string musical(int k) {
    if (!valid(k)) return {};
    return isMinor(k) ? std::string(kMinorNames[tonic(k)]) + " min" : std::string(kMajorNames[tonic(k)]) + " maj";
}

std::string openKey(int k) {
    if (!valid(k)) return {};
    const int n = (camelotNumber(k) - 8 + 12) % 12 + 1;
    return std::to_string(n) + (isMinor(k) ? "m" : "d");
}

int parse(std::string_view text) {
    const std::string t = trimmed(text);
    if (t.empty() || t.size() > 24) return kNone;
    const std::string l = lower(t);
    if (l == "o" || l == "off" || l == "none" || l == "-" || l == "x") return kNone;
    // Camelot "8A" / "08B", Open Key "1m" / "12d".
    if (std::isdigit(static_cast<unsigned char>(l[0]))) {
        size_t i = 0;
        int n = 0;
        while (i < l.size() && std::isdigit(static_cast<unsigned char>(l[i])) && i < 3) n = n * 10 + (l[i++] - '0');
        while (i < l.size() && l[i] == ' ') ++i;
        if (n < 1 || n > 12 || i + 1 != l.size()) return kNone;
        const char c = l[i];
        if (c == 'a' || c == 'b') {
            const int major = majorTonicOf(n);
            return c == 'b' ? make(major, false) : make(major + 9, true);
        }
        if (c == 'd' || c == 'm') {   // Open Key: 1d = C major = Camelot 8B
            const int camelotN = (n - 1 + 7) % 12 + 1;
            const int major = majorTonicOf(camelotN);
            return c == 'd' ? make(major, false) : make(major + 9, true);
        }
        return kNone;
    }
    // A note name.
    static constexpr int kPc[7] = {9, 11, 0, 2, 4, 5, 7};   // a b c d e f g
    const char first = t[0];
    const char fl = static_cast<char>(std::tolower(static_cast<unsigned char>(first)));
    if (fl < 'a' || fl > 'g') return kNone;
    int pc = kPc[fl - 'a'];
    size_t i = 1;
    // Accidentals: '#', 'b' (a flat after the letter), the words "sharp" / "flat".
    auto skipSeparators = [&] {
        while (i < t.size() && (t[i] == ' ' || t[i] == '-' || t[i] == '_' || t[i] == ':')) ++i;
    };
    for (int guard = 0; guard < 2 && i < t.size(); ++guard) {
        if (t[i] == '#') {
            ++pc;
            ++i;
        } else if (t[i] == 'b') {
            --pc;
            ++i;
        } else {
            const size_t save = i;
            skipSeparators();
            if (l.compare(i, 5, "sharp") == 0) {
                ++pc;
                i += 5;
            } else if (l.compare(i, 4, "flat") == 0) {
                --pc;
                i += 4;
            } else {
                i = save;
                break;
            }
        }
    }
    skipSeparators();
    const std::string rest = t.substr(i);
    const std::string lr = lower(rest);
    bool minor;
    if (rest.empty()) minor = std::islower(static_cast<unsigned char>(first)) != 0;   // "a" / "c#": minor by convention
    else if (rest == "M") minor = false;
    else if (lr == "m" || lr == "min" || lr == "minor" || lr == "moll" || lr == "mi" || lr == "mn") minor = true;
    else if (lr == "maj" || lr == "major" || lr == "dur" || lr == "ma") minor = false;
    else return kNone;
    return make(pc, minor);
}

int camelotSteps(int a, int b) {
    if (!valid(a) || !valid(b)) return 0;
    const int d = std::abs(camelotNumber(a) - camelotNumber(b)) % 12;
    return std::min(d, 12 - d);
}

bool compatible(int a, int b) {
    if (!valid(a) || !valid(b)) return false;
    const int steps = camelotSteps(a, b);
    if (steps == 0) return true;   // the same key or its relative
    return steps == 1 && isMinor(a) == isMinor(b);
}

float harmonicCost(int a, int b) {
    if (!valid(a) || !valid(b)) return 0.5f;
    if (a == b) return 0;
    const int steps = camelotSteps(a, b);
    const bool sameLetter = isMinor(a) == isMinor(b);
    if (steps == 0) return 0.15f;                         // relative major / minor
    if (steps == 1) return sameLetter ? 0.15f : 0.45f;    // a fifth; diagonal
    if (!sameLetter && tonic(a) == tonic(b)) return 0.5f; // parallel major / minor
    if (steps == 2 && sameLetter) return 0.45f;           // "energy boost"
    return std::min(1.f, 0.6f + 0.08f * static_cast<float>(steps - 2) + (sameLetter ? 0.f : 0.05f));
}

} // namespace st::audio::key
