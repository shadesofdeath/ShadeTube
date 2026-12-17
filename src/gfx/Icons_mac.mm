// macOS CoreGraphics SVG icon rasterizer & vector renderer.
// Supports all icons in assets/icons/* (thin outline & solid), animations/equalizer/*, and logo/*.svg without librsvg/cairo.
#include "gfx/Icons.h"

#include "core/Log.h"
#include "core/Resources.h"
#include "core/Utf.h"
#include "gfx/IconGrid.h"

#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace st::gfx {

namespace {

constexpr int kMaxCachedColoredPx = 256;
constexpr double kPi = 3.14159265358979323846;

struct Entry {
    CGImageRef image = nullptr;
    int w = 0, h = 0;
    size_t bytes = 0;
};

struct SvgStyle {
    bool hasFill = true;
    Color fill{0, 0, 0, 1};
    float fillOpacity = 1.f;
    bool evenOdd = false;

    bool hasStroke = false;
    Color stroke{0, 0, 0, 1};
    float strokeWidth = 1.f;
    float strokeOpacity = 1.f;
    CGLineCap lineCap = kCGLineCapButt;
    CGLineJoin lineJoin = kCGLineJoinMiter;
    float opacity = 1.f;
    CGAffineTransform transform = CGAffineTransformIdentity;
};

struct SvgShape {
    CGMutablePathRef path = nullptr;
    SvgStyle style;
};

struct SvgDoc {
    float vbX = 0, vbY = 0, vbW = 24, vbH = 24;
    std::vector<SvgShape> shapes;
    ~SvgDoc() {
        for (auto& s : shapes) {
            if (s.path) CGPathRelease(s.path);
        }
    }
    SvgDoc() = default;
    SvgDoc(const SvgDoc&) = delete;
    SvgDoc& operator=(const SvgDoc&) = delete;
    SvgDoc(SvgDoc&& o) noexcept : vbX(o.vbX), vbY(o.vbY), vbW(o.vbW), vbH(o.vbH), shapes(std::move(o.shapes)) {
        o.shapes.clear();
    }
    SvgDoc& operator=(SvgDoc&& o) noexcept {
        if (this != &o) {
            for (auto& s : shapes) {
                if (s.path) CGPathRelease(s.path);
            }
            vbX = o.vbX;
            vbY = o.vbY;
            vbW = o.vbW;
            vbH = o.vbH;
            shapes = std::move(o.shapes);
            o.shapes.clear();
        }
        return *this;
    }
};

std::unordered_map<std::string, Entry> g_cache;
std::unordered_map<std::string, SvgDoc> g_docs;
size_t g_bytes = 0;

void hookRelease() {
    static const int hook = Device::get().addReleaseHook([] { Icons::clear(); });
    (void)hook;
}

CGColorSpaceRef srgbSpace() {
    static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

std::string_view loadFile(std::string_view name, int grid) {
    return res::load(toWide(std::format("icons/{}/{}.svg", grid, name)));
}

std::string_view loadSource(std::string_view name, int px) {
    if (name.find('/') != std::string_view::npos) return res::load(toWide(std::string(name) + ".svg"));
    for (int grid : icongrid::order(px))
        if (auto data = loadFile(name, grid); !data.empty()) return data;
    std::string buf;
    if (const auto current = icongrid::legacy(name, buf); !current.empty())
        for (int grid : icongrid::order(px))
            if (auto data = loadFile(current, grid); !data.empty()) return data;
    return {};
}

// ---- SVG Parsing helpers ------------------------------------------------------------------------------------------

bool parseColor(std::string_view s, Color& out, bool& isNone) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    isNone = false;
    if (s == "none") {
        isNone = true;
        return true;
    }
    if (s == "currentColor" || s == "black") {
        out = {0, 0, 0, 1};
        return true;
    }
    if (s == "white") {
        out = {1, 1, 1, 1};
        return true;
    }
    if (!s.empty() && s[0] == '#') {
        s.remove_prefix(1);
        auto hexVal = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return 0;
        };
        if (s.size() == 3) {
            int r = hexVal(s[0]), g = hexVal(s[1]), b = hexVal(s[2]);
            out = {(r * 17) / 255.f, (g * 17) / 255.f, (b * 17) / 255.f, 1.f};
            return true;
        }
        if (s.size() == 6 || s.size() == 8) {
            int r = (hexVal(s[0]) << 4) | hexVal(s[1]);
            int g = (hexVal(s[2]) << 4) | hexVal(s[3]);
            int b = (hexVal(s[4]) << 4) | hexVal(s[5]);
            int a = s.size() == 8 ? ((hexVal(s[6]) << 4) | hexVal(s[7])) : 255;
            out = {r / 255.f, g / 255.f, b / 255.f, a / 255.f};
            return true;
        }
    }
    return false;
}

std::vector<double> parseNumbers(std::string_view s) {
    std::vector<double> nums;
    const char* p = s.data();
    const char* end = p + s.size();
    while (p < end) {
        while (p < end && (std::isspace(static_cast<unsigned char>(*p)) || *p == ',')) ++p;
        if (p >= end) break;
        char* next = nullptr;
        double v = std::strtod(p, &next);
        if (next == p) break;
        nums.push_back(v);
        p = next;
    }
    return nums;
}

CGAffineTransform parseTransform(std::string_view s, CGAffineTransform base) {
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (std::isspace(static_cast<unsigned char>(s[i])) || s[i] == ',')) ++i;
        if (i >= s.size()) break;
        const size_t opStart = i;
        while (i < s.size() && s[i] != '(') ++i;
        if (i >= s.size()) break;
        std::string_view op = s.substr(opStart, i - opStart);
        while (!op.empty() && std::isspace(static_cast<unsigned char>(op.back()))) op.remove_suffix(1);
        ++i; // '('
        const size_t argsStart = i;
        while (i < s.size() && s[i] != ')') ++i;
        std::string_view args = s.substr(argsStart, i - argsStart);
        if (i < s.size()) ++i;

        const auto nums = parseNumbers(args);
        if (op == "translate" && !nums.empty()) {
            const double tx = nums[0];
            const double ty = nums.size() > 1 ? nums[1] : 0.0;
            base = CGAffineTransformTranslate(base, tx, ty);
        } else if (op == "scale" && !nums.empty()) {
            const double sx = nums[0];
            const double sy = nums.size() > 1 ? nums[1] : sx;
            base = CGAffineTransformScale(base, sx, sy);
        } else if (op == "rotate" && !nums.empty()) {
            const double rad = nums[0] * (kPi / 180.0);
            if (nums.size() >= 3) {
                base = CGAffineTransformTranslate(base, nums[1], nums[2]);
                base = CGAffineTransformRotate(base, rad);
                base = CGAffineTransformTranslate(base, -nums[1], -nums[2]);
            } else {
                base = CGAffineTransformRotate(base, rad);
            }
        } else if (op == "matrix" && nums.size() >= 6) {
            base = CGAffineTransformConcat(
                CGAffineTransformMake(nums[0], nums[1], nums[2], nums[3], nums[4], nums[5]), base);
        }
    }
    return base;
}

// SVG elliptical arc (x1, y1) -> (x2, y2) converted to cubic Beziers (W3C SVG 1.1 F.6.5/F.6.6).
void addSvgArc(CGMutablePathRef path, double x1, double y1, double rx, double ry, double phiDeg, bool largeArc,
               bool sweep, double x2, double y2) {
    if (rx == 0.0 || ry == 0.0) {
        CGPathAddLineToPoint(path, nullptr, x2, y2);
        return;
    }
    rx = std::abs(rx);
    ry = std::abs(ry);
    const double dx = (x1 - x2) * 0.5;
    const double dy = (y1 - y2) * 0.5;
    if (std::abs(dx) < 1e-9 && std::abs(dy) < 1e-9) return;

    const double phi = phiDeg * (kPi / 180.0);
    const double cosPhi = std::cos(phi);
    const double sinPhi = std::sin(phi);

    const double x1p = cosPhi * dx + sinPhi * dy;
    const double y1p = -sinPhi * dx + cosPhi * dy;

    double rx2 = rx * rx;
    double ry2 = ry * ry;
    const double x1p2 = x1p * x1p;
    const double y1p2 = y1p * y1p;

    const double lambda = x1p2 / rx2 + y1p2 / ry2;
    if (lambda > 1.0) {
        const double s = std::sqrt(lambda);
        rx *= s;
        ry *= s;
        rx2 = rx * rx;
        ry2 = ry * ry;
    }

    const double num = std::max(0.0, rx2 * ry2 - rx2 * y1p2 - ry2 * x1p2);
    const double den = rx2 * y1p2 + ry2 * x1p2;
    const double factor = (den > 0.0 ? std::sqrt(num / den) : 0.0) * (largeArc == sweep ? -1.0 : 1.0);
    const double cxp = factor * ((rx * y1p) / ry);
    const double cyp = factor * (-(ry * x1p) / rx);

    const double cx = cosPhi * cxp - sinPhi * cyp + (x1 + x2) * 0.5;
    const double cy = sinPhi * cxp + cosPhi * cyp + (y1 + y2) * 0.5;

    auto vecAngle = [](double ux, double uy, double vx, double vy) {
        const double dot = ux * vx + uy * vy;
        const double len = std::hypot(ux, uy) * std::hypot(vx, vy);
        double a = std::acos(std::clamp(dot / std::max(1e-12, len), -1.0, 1.0));
        if (ux * vy - uy * vx < 0.0) a = -a;
        return a;
    };

    const double ux = (x1p - cxp) / rx;
    const double uy = (y1p - cyp) / ry;
    const double vx = (-x1p - cxp) / rx;
    const double vy = (-y1p - cyp) / ry;

    const double theta1 = vecAngle(1.0, 0.0, ux, uy);
    double dTheta = vecAngle(ux, uy, vx, vy);
    if (!sweep && dTheta > 0.0) dTheta -= 2.0 * kPi;
    else if (sweep && dTheta < 0.0) dTheta += 2.0 * kPi;

    const int segs = std::max(1, static_cast<int>(std::ceil(std::abs(dTheta) / (kPi * 0.5))));
    const double delta = dTheta / segs;
    const double t = (8.0 / 3.0) * std::sin(delta * 0.25) * std::sin(delta * 0.25) / std::sin(delta * 0.5);

    double curTheta = theta1;
    for (int i = 0; i < segs; ++i) {
        const double nextTheta = curTheta + delta;
        const double cos1 = std::cos(curTheta), sin1 = std::sin(curTheta);
        const double cos2 = std::cos(nextTheta), sin2 = std::sin(nextTheta);

        const double e1x = cos1 - t * sin1;
        const double e1y = sin1 + t * cos1;
        const double e2x = cos2 + t * sin2;
        const double e2y = sin2 - t * cos2;

        auto mapPt = [&](double px, double py) {
            const double sx = rx * px;
            const double sy = ry * py;
            return CGPointMake(cosPhi * sx - sinPhi * sy + cx, sinPhi * sx + cosPhi * sy + cy);
        };

        const CGPoint cp1 = mapPt(e1x, e1y);
        const CGPoint cp2 = mapPt(e2x, e2y);
        const CGPoint pt = (i + 1 == segs) ? CGPointMake(x2, y2) : mapPt(cos2, sin2);
        CGPathAddCurveToPoint(path, nullptr, cp1.x, cp1.y, cp2.x, cp2.y, pt.x, pt.y);
        curTheta = nextTheta;
    }
}

CGMutablePathRef parseSvgPathData(std::string_view d) {
    CGMutablePathRef path = CGPathCreateMutable();
    const char* p = d.data();
    const char* end = p + d.size();

    auto skipSep = [&] {
        while (p < end && (std::isspace(static_cast<unsigned char>(*p)) || *p == ',')) ++p;
    };
    auto readNum = [&](double& v) -> bool {
        skipSep();
        if (p >= end) return false;
        char* next = nullptr;
        v = std::strtod(p, &next);
        if (next == p) return false;
        p = next;
        return true;
    };
    auto readFlag = [&](bool& b) -> bool {
        skipSep();
        if (p >= end || (*p != '0' && *p != '1')) return false;
        b = (*p == '1');
        ++p;
        return true;
    };
    auto hasMoreNums = [&] {
        skipSep();
        if (p >= end) return false;
        return std::isdigit(static_cast<unsigned char>(*p)) || *p == '-' || *p == '+' || *p == '.';
    };

    char cmd = 0;
    double cx = 0, cy = 0;
    double sx = 0, sy = 0;
    double prevCpX = 0, prevCpY = 0;
    char prevCmd = 0;

    while (p < end) {
        skipSep();
        if (p >= end) break;
        if (std::isalpha(static_cast<unsigned char>(*p))) {
            cmd = *p++;
        } else if (cmd == 0) {
            break;
        }

        const bool rel = (cmd >= 'a' && cmd <= 'z');
        const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));

        if (up == 'Z') {
            CGPathCloseSubpath(path);
            cx = sx;
            cy = sy;
            prevCmd = up;
            cmd = 0;
            continue;
        }

        bool first = true;
        while (first || hasMoreNums()) {
            first = false;
            const char effectiveUp = (up == 'M' && !first) ? 'L' : up;
            switch (up) {
                case 'M': {
                    double x = 0, y = 0;
                    if (!readNum(x) || !readNum(y)) break;
                    if (rel) { x += cx; y += cy; }
                    if (prevCmd != 'M' || (cmd == 'm' && CGPathIsEmpty(path)) || (prevCmd == 'M')) {
                        // First pair of M/m is moveTo; subsequent pairs are implicit lineTo
                    }
                    // Track inside M loop
                    CGPathMoveToPoint(path, nullptr, x, y);
                    cx = sx = x;
                    cy = sy = y;
                    cmd = rel ? 'l' : 'L'; // subsequent coordinate pairs are lineTo!
                    prevCmd = 'M';
                    break;
                }
                case 'L': {
                    double x = 0, y = 0;
                    if (!readNum(x) || !readNum(y)) break;
                    if (rel) { x += cx; y += cy; }
                    CGPathAddLineToPoint(path, nullptr, x, y);
                    cx = x;
                    cy = y;
                    prevCmd = 'L';
                    break;
                }
                case 'H': {
                    double x = 0;
                    if (!readNum(x)) break;
                    if (rel) x += cx;
                    CGPathAddLineToPoint(path, nullptr, x, cy);
                    cx = x;
                    prevCmd = 'H';
                    break;
                }
                case 'V': {
                    double y = 0;
                    if (!readNum(y)) break;
                    if (rel) y += cy;
                    CGPathAddLineToPoint(path, nullptr, cx, y);
                    cy = y;
                    prevCmd = 'V';
                    break;
                }
                case 'C': {
                    double x1 = 0, y1 = 0, x2 = 0, y2 = 0, x = 0, y = 0;
                    if (!readNum(x1) || !readNum(y1) || !readNum(x2) || !readNum(y2) || !readNum(x) || !readNum(y)) break;
                    if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
                    CGPathAddCurveToPoint(path, nullptr, x1, y1, x2, y2, x, y);
                    prevCpX = x2;
                    prevCpY = y2;
                    cx = x;
                    cy = y;
                    prevCmd = 'C';
                    break;
                }
                case 'S': {
                    double x2 = 0, y2 = 0, x = 0, y = 0;
                    if (!readNum(x2) || !readNum(y2) || !readNum(x) || !readNum(y)) break;
                    if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
                    const double x1 = (prevCmd == 'C' || prevCmd == 'S') ? (2 * cx - prevCpX) : cx;
                    const double y1 = (prevCmd == 'C' || prevCmd == 'S') ? (2 * cy - prevCpY) : cy;
                    CGPathAddCurveToPoint(path, nullptr, x1, y1, x2, y2, x, y);
                    prevCpX = x2;
                    prevCpY = y2;
                    cx = x;
                    cy = y;
                    prevCmd = 'S';
                    break;
                }
                case 'Q': {
                    double x1 = 0, y1 = 0, x = 0, y = 0;
                    if (!readNum(x1) || !readNum(y1) || !readNum(x) || !readNum(y)) break;
                    if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
                    CGPathAddQuadCurveToPoint(path, nullptr, x1, y1, x, y);
                    prevCpX = x1;
                    prevCpY = y1;
                    cx = x;
                    cy = y;
                    prevCmd = 'Q';
                    break;
                }
                case 'T': {
                    double x = 0, y = 0;
                    if (!readNum(x) || !readNum(y)) break;
                    if (rel) { x += cx; y += cy; }
                    const double x1 = (prevCmd == 'Q' || prevCmd == 'T') ? (2 * cx - prevCpX) : cx;
                    const double y1 = (prevCmd == 'Q' || prevCmd == 'T') ? (2 * cy - prevCpY) : cy;
                    CGPathAddQuadCurveToPoint(path, nullptr, x1, y1, x, y);
                    prevCpX = x1;
                    prevCpY = y1;
                    cx = x;
                    cy = y;
                    prevCmd = 'T';
                    break;
                }
                case 'A': {
                    double rx = 0, ry = 0, rot = 0, x = 0, y = 0;
                    bool largeArc = false, sweep = false;
                    if (!readNum(rx) || !readNum(ry) || !readNum(rot) || !readFlag(largeArc) || !readFlag(sweep) ||
                        !readNum(x) || !readNum(y))
                        break;
                    if (rel) { x += cx; y += cy; }
                    addSvgArc(path, cx, cy, rx, ry, rot, largeArc, sweep, x, y);
                    cx = x;
                    cy = y;
                    prevCmd = 'A';
                    break;
                }
                default:
                    p = end;
                    break;
            }
            (void)effectiveUp;
            if (up == 'M') break; // 'cmd' changed to 'L'/'l', outer loop continues if more nums follow!
        }
    }
    return path;
}

using AttrMap = std::unordered_map<std::string_view, std::string_view>;

AttrMap parseAttrs(std::string_view s) {
    AttrMap attrs;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size()) break;
        const size_t kStart = i;
        while (i < s.size() && s[i] != '=' && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        std::string_view key = s.substr(kStart, i - kStart);
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i < s.size() && s[i] == '=') {
            ++i;
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            if (i < s.size() && (s[i] == '"' || s[i] == '\'')) {
                const char q = s[i++];
                const size_t vStart = i;
                while (i < s.size() && s[i] != q) ++i;
                attrs[key] = s.substr(vStart, i - vStart);
                if (i < s.size()) ++i;
            }
        }
    }
    return attrs;
}

double attrDouble(const AttrMap& a, std::string_view k, double def = 0.0) {
    auto it = a.find(k);
    if (it == a.end() || it->second.empty()) return def;
    return std::strtod(std::string(it->second).c_str(), nullptr);
}

void applyStyleAttrs(const AttrMap& a, SvgStyle& st) {
    if (auto it = a.find("fill"); it != a.end()) {
        Color c{};
        bool none = false;
        if (parseColor(it->second, c, none)) {
            st.hasFill = !none;
            if (!none) st.fill = c;
        }
    }
    if (auto it = a.find("fill-opacity"); it != a.end()) {
        st.fillOpacity = static_cast<float>(std::clamp(std::strtod(std::string(it->second).c_str(), nullptr), 0.0, 1.0));
    }
    if (auto it = a.find("fill-rule"); it != a.end()) {
        st.evenOdd = (it->second == "evenodd");
    }
    if (auto it = a.find("stroke"); it != a.end()) {
        Color c{};
        bool none = false;
        if (parseColor(it->second, c, none)) {
            st.hasStroke = !none;
            if (!none) st.stroke = c;
        }
    }
    if (auto it = a.find("stroke-width"); it != a.end()) {
        st.strokeWidth = static_cast<float>(std::max(0.0, std::strtod(std::string(it->second).c_str(), nullptr)));
    }
    if (auto it = a.find("stroke-opacity"); it != a.end()) {
        st.strokeOpacity = static_cast<float>(std::clamp(std::strtod(std::string(it->second).c_str(), nullptr), 0.0, 1.0));
    }
    if (auto it = a.find("stroke-linecap"); it != a.end()) {
        if (it->second == "round") st.lineCap = kCGLineCapRound;
        else if (it->second == "square") st.lineCap = kCGLineCapSquare;
        else st.lineCap = kCGLineCapButt;
    }
    if (auto it = a.find("stroke-linejoin"); it != a.end()) {
        if (it->second == "round") st.lineJoin = kCGLineJoinRound;
        else if (it->second == "bevel") st.lineJoin = kCGLineJoinBevel;
        else st.lineJoin = kCGLineJoinMiter;
    }
    if (auto it = a.find("opacity"); it != a.end()) {
        st.opacity *= static_cast<float>(std::clamp(std::strtod(std::string(it->second).c_str(), nullptr), 0.0, 1.0));
    }
    if (auto it = a.find("transform"); it != a.end()) {
        st.transform = parseTransform(it->second, st.transform);
    }
}

SvgDoc parseSvg(std::string_view xml) {
    SvgDoc doc;
    std::vector<SvgStyle> stack;
    stack.emplace_back();

    size_t i = 0;
    while (i < xml.size()) {
        const size_t lt = xml.find('<', i);
        if (lt == std::string_view::npos) break;
        if (lt + 1 >= xml.size()) break;
        if (xml[lt + 1] == '?' || xml[lt + 1] == '!') {
            const size_t gt = xml.find('>', lt + 2);
            i = (gt == std::string_view::npos) ? xml.size() : gt + 1;
            continue;
        }
        const size_t gt = xml.find('>', lt + 1);
        if (gt == std::string_view::npos) break;
        std::string_view tag = xml.substr(lt + 1, gt - lt - 1);
        i = gt + 1;

        if (!tag.empty() && tag.front() == '/') {
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        bool selfClose = false;
        if (!tag.empty() && tag.back() == '/') {
            selfClose = true;
            tag.remove_suffix(1);
        }

        size_t nameEnd = 0;
        while (nameEnd < tag.size() && !std::isspace(static_cast<unsigned char>(tag[nameEnd]))) ++nameEnd;
        const std::string_view name = tag.substr(0, nameEnd);
        const AttrMap attrs = parseAttrs(tag.substr(nameEnd));

        SvgStyle cur = stack.back();
        applyStyleAttrs(attrs, cur);

        if (name == "svg") {
            if (auto it = attrs.find("viewBox"); it != attrs.end()) {
                const auto vb = parseNumbers(it->second);
                if (vb.size() >= 4 && vb[2] > 0 && vb[3] > 0) {
                    doc.vbX = static_cast<float>(vb[0]);
                    doc.vbY = static_cast<float>(vb[1]);
                    doc.vbW = static_cast<float>(vb[2]);
                    doc.vbH = static_cast<float>(vb[3]);
                }
            } else {
                const double w = attrDouble(attrs, "width", 24.0);
                const double h = attrDouble(attrs, "height", 24.0);
                if (w > 0 && h > 0) {
                    doc.vbW = static_cast<float>(w);
                    doc.vbH = static_cast<float>(h);
                }
            }
        } else {
            CGMutablePathRef path = nullptr;
            if (name == "path") {
                if (auto it = attrs.find("d"); it != attrs.end()) {
                    path = parseSvgPathData(it->second);
                }
            } else if (name == "circle") {
                const double cx = attrDouble(attrs, "cx");
                const double cy = attrDouble(attrs, "cy");
                const double r = attrDouble(attrs, "r");
                if (r > 0) {
                    path = CGPathCreateMutable();
                    CGPathAddEllipseInRect(path, nullptr, CGRectMake(cx - r, cy - r, r * 2, r * 2));
                }
            } else if (name == "ellipse") {
                const double cx = attrDouble(attrs, "cx");
                const double cy = attrDouble(attrs, "cy");
                const double rx = attrDouble(attrs, "rx");
                const double ry = attrDouble(attrs, "ry");
                if (rx > 0 && ry > 0) {
                    path = CGPathCreateMutable();
                    CGPathAddEllipseInRect(path, nullptr, CGRectMake(cx - rx, cy - ry, rx * 2, ry * 2));
                }
            } else if (name == "rect") {
                const double x = attrDouble(attrs, "x");
                const double y = attrDouble(attrs, "y");
                const double w = attrDouble(attrs, "width");
                const double h = attrDouble(attrs, "height");
                double rx = attrDouble(attrs, "rx", 0.0);
                double ry = attrDouble(attrs, "ry", 0.0);
                if (rx > 0 && ry == 0) ry = rx;
                if (ry > 0 && rx == 0) rx = ry;
                if (w > 0 && h > 0) {
                    path = CGPathCreateMutable();
                    if (rx > 0 || ry > 0) {
                        CGPathAddRoundedRect(path, nullptr, CGRectMake(x, y, w, h), std::min(rx, w * 0.5),
                                             std::min(ry, h * 0.5));
                    } else {
                        CGPathAddRect(path, nullptr, CGRectMake(x, y, w, h));
                    }
                }
            } else if (name == "line") {
                const double x1 = attrDouble(attrs, "x1");
                const double y1 = attrDouble(attrs, "y1");
                const double x2 = attrDouble(attrs, "x2");
                const double y2 = attrDouble(attrs, "y2");
                path = CGPathCreateMutable();
                CGPathMoveToPoint(path, nullptr, x1, y1);
                CGPathAddLineToPoint(path, nullptr, x2, y2);
            } else if (name == "polyline" || name == "polygon") {
                if (auto it = attrs.find("points"); it != attrs.end()) {
                    const auto pts = parseNumbers(it->second);
                    if (pts.size() >= 2) {
                        path = CGPathCreateMutable();
                        CGPathMoveToPoint(path, nullptr, pts[0], pts[1]);
                        for (size_t k = 2; k + 1 < pts.size(); k += 2) {
                            CGPathAddLineToPoint(path, nullptr, pts[k], pts[k + 1]);
                        }
                        if (name == "polygon") CGPathCloseSubpath(path);
                    }
                }
            }
            if (path) doc.shapes.push_back({path, cur});
        }

        if (!selfClose) stack.push_back(cur);
    }
    return doc;
}

bool sameRgb(const Color& a, const Color& b) {
    return std::abs(a.r - b.r) < 0.02f && std::abs(a.g - b.g) < 0.02f && std::abs(a.b - b.b) < 0.02f;
}

void renderDoc(CGContextRef ctx, const SvgDoc& doc, float strokeFloor, bool monochromeMask, const Color* recolorKey,
               const Color* recolorDst) {
    for (const auto& shape : doc.shapes) {
        if (!shape.path) continue;
        const SvgStyle& st = shape.style;
        CGContextSaveGState(ctx);
        if (!CGAffineTransformIsIdentity(st.transform)) {
            CGContextConcatCTM(ctx, st.transform);
        }

        if (st.hasFill) {
            Color c = st.fill;
            float a = st.fill.a * st.fillOpacity * st.opacity;
            if (recolorKey && recolorDst && sameRgb(st.fill, *recolorKey)) {
                c = *recolorDst;
                a = recolorDst->a * st.fillOpacity * st.opacity;
            }
            if (monochromeMask) {
                CGContextSetAlpha(ctx, 1.f);
                CGContextSetGrayFillColor(ctx, 1.f, std::clamp(a, 0.f, 1.f));
            } else {
                CGContextSetRGBFillColor(ctx, c.r, c.g, c.b, std::clamp(a, 0.f, 1.f));
            }
            CGContextAddPath(ctx, shape.path);
            if (st.evenOdd) CGContextEOFillPath(ctx);
            else CGContextFillPath(ctx);
        }

        if (st.hasStroke && st.strokeWidth > 0.f) {
            Color c = st.stroke;
            float a = st.stroke.a * st.strokeOpacity * st.opacity;
            if (recolorKey && recolorDst && sameRgb(st.stroke, *recolorKey)) {
                c = *recolorDst;
                a = recolorDst->a * st.strokeOpacity * st.opacity;
            }
            const float sw = std::max(st.strokeWidth, strokeFloor);
            CGContextSetLineWidth(ctx, sw);
            CGContextSetLineCap(ctx, st.lineCap);
            CGContextSetLineJoin(ctx, st.lineJoin);
            if (monochromeMask) {
                CGContextSetAlpha(ctx, 1.f);
                CGContextSetGrayStrokeColor(ctx, 1.f, std::clamp(a, 0.f, 1.f));
            } else {
                CGContextSetRGBStrokeColor(ctx, c.r, c.g, c.b, std::clamp(a, 0.f, 1.f));
            }
            CGContextAddPath(ctx, shape.path);
            CGContextStrokePath(ctx);
        }
        CGContextRestoreGState(ctx);
    }
}

CGImageRef rasterize(std::string_view name, int px, bool mask, int* outW, int* outH) {
    const auto data = loadSource(name, px);
    if (data.empty()) {
        ST_LOG_WARN("icons", "missing icon '{}'", std::string(name));
        return nullptr;
    }
    SvgDoc doc = parseSvg(data);
    const float aspect = doc.vbH > 0 ? (doc.vbW / doc.vbH) : 1.f;
    const int w = std::max(1, static_cast<int>(std::lround(px * aspect)));
    const int h = std::max(1, px);
    const float strokeFloor =
        (name.find('/') == std::string_view::npos && doc.vbH > static_cast<float>(px))
            ? (doc.vbH / static_cast<float>(px))
            : 0.f;

    CGContextRef bmp = nullptr;
    if (mask) {
        bmp = CGBitmapContextCreate(nullptr, static_cast<size_t>(w), static_cast<size_t>(h), 8, static_cast<size_t>(w),
                                    nullptr, static_cast<CGBitmapInfo>(kCGImageAlphaOnly));
    } else {
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        bmp = CGBitmapContextCreate(nullptr, static_cast<size_t>(w), static_cast<size_t>(h), 8,
                                    static_cast<size_t>(w) * 4, srgbSpace(), info);
    }
    if (!bmp) return nullptr;

    // Flip bmp context so SVG's Y-down coordinates render upright in CGImage
    CGContextTranslateCTM(bmp, 0, h);
    CGContextScaleCTM(bmp, static_cast<double>(w) / doc.vbW, -static_cast<double>(h) / doc.vbH);
    CGContextTranslateCTM(bmp, -doc.vbX, -doc.vbY);
    renderDoc(bmp, doc, strokeFloor, mask, nullptr, nullptr);

    CGImageRef img = CGBitmapContextCreateImage(bmp);
    CGContextRelease(bmp);
    if (outW) *outW = w;
    if (outH) *outH = h;
    return img;
}

const Entry* lookup(std::string_view name, int px, bool mask) {
    std::string key(name);
    key += mask ? '@' : '#';
    key += std::to_string(px);
    if (auto it = g_cache.find(key); it != g_cache.end()) return &it->second;
    hookRelease();
    int w = 0, h = 0;
    CGImageRef img = rasterize(name, px, mask, &w, &h);
    if (!img) return nullptr;
    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * (mask ? 1u : 4u);
    g_bytes += bytes;
    return &(g_cache[key] = Entry{img, w, h, bytes});
}

const SvgDoc* loadDoc(std::string_view name) {
    const std::string key(name);
    if (auto it = g_docs.find(key); it != g_docs.end()) return &it->second;
    hookRelease();
    const auto data = loadSource(name, 24);
    if (data.empty()) {
        ST_LOG_WARN("icons", "missing icon '{}'", std::string(name));
        return nullptr;
    }
    auto [it, ok] = g_docs.emplace(key, parseSvg(data));
    return &it->second;
}

// Draws an upright CGImage or clips a mask in a Y-down (flipped) Canvas CGContext at (x, y, w, h).
void drawUprightMask(CGContextRef ctx, CGImageRef mask, float x, float y, float w, float h, const Color& c) {
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, x, y + h);
    CGContextScaleCTM(ctx, 1.0, -1.0);
    CGContextClipToMask(ctx, CGRectMake(0, 0, w, h), mask);
    CGContextSetRGBFillColor(ctx, std::clamp(c.r, 0.f, 1.f), std::clamp(c.g, 0.f, 1.f), std::clamp(c.b, 0.f, 1.f),
                             std::clamp(c.a, 0.f, 1.f));
    CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
    CGContextRestoreGState(ctx);
}

void drawUprightImage(CGContextRef ctx, CGImageRef img, float x, float y, float w, float h, float opacity) {
    CGContextSaveGState(ctx);
    CGContextSetAlpha(ctx, std::clamp(opacity, 0.f, 1.f));
    CGContextTranslateCTM(ctx, x, y + h);
    CGContextScaleCTM(ctx, 1.0, -1.0);
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
    CGContextRestoreGState(ctx);
}

} // namespace

void Icons::draw(CGContextRef ctx, std::string_view name, const Rect& r, const Color& color, float scale) {
    if (!ctx || color.a <= 0.001f) return;
    const int px = static_cast<int>(std::round(std::min(r.w, r.h) * scale));
    if (px <= 0) return;
    const Entry* e = lookup(name, px, true);
    if (!e || !e->image) return;
    const float w = static_cast<float>(e->w) / scale;
    const float h = static_cast<float>(e->h) / scale;
    const Rect box = r.center(w, h);
    const float x = std::round(box.x * scale) / scale;
    const float y = std::round(box.y * scale) / scale;
    drawUprightMask(ctx, e->image, x, y, w, h, color);
}

void Icons::drawColored(CGContextRef ctx, std::string_view name, const Rect& r, float scale, float opacity) {
    if (!ctx || opacity <= 0.001f) return;
    const int px = static_cast<int>(std::round(r.h * scale));
    if (px <= 0) return;
    if (px > kMaxCachedColoredPx && opacity >= 0.999f) {
        if (const SvgDoc* doc = loadDoc(name)) {
            const float aspect = doc->vbH > 0 ? (doc->vbW / doc->vbH) : 1.f;
            const float w = r.h * aspect;
            const float x = std::round(r.x * scale) / scale;
            const float y = std::round((r.cy() - r.h * 0.5f) * scale) / scale;
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, x, y);
            CGContextScaleCTM(ctx, w / doc->vbW, r.h / doc->vbH);
            CGContextTranslateCTM(ctx, -doc->vbX, -doc->vbY);
            renderDoc(ctx, *doc, 0.f, false, nullptr, nullptr);
            CGContextRestoreGState(ctx);
            return;
        }
    }
    const Entry* e = lookup(name, px, false);
    if (!e || !e->image) return;
    const float w = static_cast<float>(e->w) / scale;
    const float h = static_cast<float>(e->h) / scale;
    const float x = std::round(r.x * scale) / scale;
    const float y = std::round((r.cy() - h * 0.5f) * scale) / scale;
    drawUprightImage(ctx, e->image, x, y, w, h, opacity);
}

void Icons::drawRecolored(CGContextRef ctx, std::string_view name, const Rect& r, float scale, const Color& key,
                          const Color& color) {
    if (!ctx || r.w <= 0 || r.h <= 0) return;
    const SvgDoc* doc = loadDoc(name);
    if (!doc) return;
    const float x = std::round(r.x * scale) / scale;
    const float y = std::round(r.y * scale) / scale;
    CGContextSaveGState(ctx);
    CGContextTranslateCTM(ctx, x, y);
    CGContextScaleCTM(ctx, r.w / doc->vbW, r.h / doc->vbH);
    CGContextTranslateCTM(ctx, -doc->vbX, -doc->vbY);
    renderDoc(ctx, *doc, 0.f, false, &key, &color);
    CGContextRestoreGState(ctx);
}

void Icons::clear() {
    for (auto& [k, e] : g_cache) {
        if (e.image) CGImageRelease(e.image);
    }
    g_cache.clear();
    g_docs.clear();
    g_bytes = 0;
}

size_t Icons::memoryBytes() { return g_bytes; }
size_t Icons::count() { return g_cache.size() + g_docs.size(); }

} // namespace st::gfx
