#include "gfx/Text.h"

// Text on Linux: Pango + HarfBuzz shaping with the bundled variable fonts registered in fontconfig, laid out to match
// DirectWrite's layouts on Windows:
//   - uniform line spacing: line i's top at i * size * lineHeight, its baseline 80 % of a line below (DirectWrite's
//     DWRITE_LINE_SPACING_METHOD_UNIFORM with baseline = 0.8 * lineHeight). Pango only breaks the lines; every line
//     is placed here, so drawing (Canvas_cairo), metrics and hit tests agree.
//   - weight and optical size through the variable axes (wght, opsz = clamp(size, 12, 96)), sizes in DIPs.
//   - DirectWrite's wrapping and trimming (TextLayout::applyWidth): words wrapped (a longer one overflows), the lines
//     that fit the box shown, a line too wide or cut off cut short with "…" and measured that way.
//   - tracking as letter spacing, Turkish casing and shaping (tr-TR).
// Glyphs are drawn unhinted at fractional positions (layout independent of the scale factor), grayscale antialiased.

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Resources.h"
#include "core/Utf.h"

#include <fontconfig/fontconfig.h>
#include <gio/gio.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <unistd.h>

namespace st::gfx {

namespace fs = std::filesystem;

namespace {

std::wstring g_bundled = L"Bricolage Grotesque";   // the UI font without a choice (or its fallback)
std::wstring g_display = L"Bricolage Grotesque";   // the UI font in use
std::wstring g_uiChoice;                           // Fonts::setUiFamily ("" = bundled)
std::wstring g_mono = L"JetBrains Mono";
uint64_t g_fontGeneration = 0;
std::vector<std::wstring> g_installed;
bool g_installedListed = false;
std::string g_fontDir;   // where the bundled fonts were written for fontconfig
PangoContext* g_context = nullptr;

constexpr float kPango = static_cast<float>(PANGO_SCALE);
int units(float dip) { return static_cast<int>(std::lround(dip * kPango)); }
float dips(int u) { return static_cast<float>(u) / kPango; }

PangoContext* context() {
    if (g_context) return g_context;
    g_context = pango_font_map_create_context(pango_cairo_font_map_get_default());
    cairo_font_options_t* o = cairo_font_options_create();
    cairo_font_options_set_hint_metrics(o, CAIRO_HINT_METRICS_OFF);   // advances independent of the scale factor
    cairo_font_options_set_hint_style(o, CAIRO_HINT_STYLE_SLIGHT);
    cairo_font_options_set_antialias(o, CAIRO_ANTIALIAS_GRAY);
    pango_cairo_context_set_font_options(g_context, o);
    cairo_font_options_destroy(o);
    pango_cairo_context_set_resolution(g_context, 96);
    pango_context_set_round_glyph_positions(g_context, FALSE);
    pango_context_set_language(g_context, pango_language_from_string("tr-tr"));
    return g_context;
}

// fontconfig: is `family` an installed family (the bundled ones included once registered)?
bool familyExists(const std::string& family) {
    FcPattern* pat = FcPatternCreate();
    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
    FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, nullptr);
    FcFontSet* set = FcFontList(nullptr, pat, os);
    const bool found = set && set->nfont > 0;
    if (set) FcFontSetDestroy(set);
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    return found;
}

// Fonts that carry UI text: Latin letters (a symbol font has none of them).
FcPattern* latinPattern() {
    FcPattern* pat = FcPatternCreate();
    FcCharSet* cs = FcCharSetCreate();
    for (FcChar32 c : {FcChar32('a'), FcChar32('Z'), FcChar32('e')}) FcCharSetAddChar(cs, c);
    FcPatternAddCharSet(pat, FC_CHARSET, cs);
    FcCharSetDestroy(cs);
    return pat;
}

bool latinFamily(const std::string& family) {
    FcPattern* pat = latinPattern();
    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(family.c_str()));
    FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, nullptr);
    FcFontSet* set = FcFontList(nullptr, pat, os);
    const bool found = set && set->nfont > 0;
    if (set) FcFontSetDestroy(set);
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    return found;
}

// A family name fontconfig resolves `name` to ("Sans" -> "DejaVu Sans").
std::string resolveFamily(const std::string& name) {
    FcPattern* pat = FcNameParse(reinterpret_cast<const FcChar8*>(name.c_str()));
    if (!pat) return name;
    FcConfigSubstitute(nullptr, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result;
    FcPattern* match = FcFontMatch(nullptr, pat, &result);
    std::string out = name;
    FcChar8* fam = nullptr;
    if (match && FcPatternGetString(match, FC_FAMILY, 0, &fam) == FcResultMatch && fam)
        out = reinterpret_cast<const char*>(fam);
    if (match) FcPatternDestroy(match);
    FcPatternDestroy(pat);
    return out;
}

// The bytes of an embedded font as a file fontconfig can index (written once into the cache, rewritten when the
// embedded one differs).
std::string fontFile(std::string_view data, const char* name) {
    std::error_code ec;
    const fs::path dir = paths::cacheDir() / "fonts";
    fs::create_directories(dir, ec);
    const fs::path path = dir / name;
    bool same = false;
    if (fs::file_size(path, ec) == data.size() && !ec) {
        std::ifstream in(path, std::ios::binary);
        std::string have((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        same = have.size() == data.size() && std::memcmp(have.data(), data.data(), data.size()) == 0;
    }
    if (!same) {   // another instance may be reading it: write beside it, then rename over it
        const fs::path tmp = dir / (std::string(name) + "." + std::to_string(getpid()) + ".tmp");
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            if (!out) return {};
        }
        fs::rename(tmp, path, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return {};
        }
    }
    g_fontDir = dir.string();
    return path.string();
}

std::string variations(float weight, float opsz) {
    char buf[64];
    if (opsz > 0) std::snprintf(buf, sizeof buf, "wght=%g,opsz=%g", weight, opsz);
    else std::snprintf(buf, sizeof buf, "wght=%g", weight);
    return buf;
}

PangoFontDescription* describe(const std::wstring& family, float size, float weight, float opsz) {
    PangoFontDescription* d = pango_font_description_new();
    pango_font_description_set_family(d, toUtf8(family).c_str());
    pango_font_description_set_absolute_size(d, std::max(1.0, static_cast<double>(size) * PANGO_SCALE));
    pango_font_description_set_weight(d, static_cast<PangoWeight>(std::clamp(static_cast<int>(std::lround(weight)), 100, 1000)));
    pango_font_description_set_variations(d, variations(weight, opsz).c_str());
    return d;
}

bool isNewline(wchar_t c) { return c == L'\n' || c == L'\r' || c == 0x2028 || c == 0x2029 || c == 0x85; }
bool isSpace(uint32_t c) { return c == ' ' || c == '\t' || c == 0xA0 || c == 0x3000 || (c >= 0x2000 && c <= 0x200B); }

constexpr const char* kEllipsis = "\xE2\x80\xA6";   // U+2026

// The byte where the run [from, to) of `utf8` ends without its trailing whitespace; *count = the spaces dropped.
int stripSpaces(const char* utf8, int from, int to, int* count = nullptr) {
    int n = 0;
    while (to > from) {
        const char* prev = g_utf8_prev_char(utf8 + to);
        if (!isSpace(g_utf8_get_char(prev))) break;
        to = static_cast<int>(prev - utf8);
        ++n;
    }
    if (count) *count = n;
    return to;
}

// A Pango line's advance from its left edge to byte `index` (DIPs).
float xAt(PangoLayoutLine* line, int index) {
    PangoRectangle own;
    pango_layout_line_get_extents(line, nullptr, &own);
    int x = 0;
    pango_layout_line_index_to_x(line, index, FALSE, &x);
    return dips(x - own.x);
}

ComPtr<TextLayout> build(std::wstring_view text, PangoFontDescription* desc, const TextLayout::Params& p,
                         float tracking) {
    PangoLayout* l = pango_layout_new(context());
    pango_layout_set_font_description(l, desc);
    PangoAttrList* attrs = pango_attr_list_new();
    // Every line exactly one line tall (lines are placed by TextLayout::lines; this keeps Pango's extents the same).
    pango_attr_list_insert(attrs, pango_attr_line_height_new_absolute(units(p.lineHeight)));
    if (tracking != 0) pango_attr_list_insert(attrs, pango_attr_letter_spacing_new(units(tracking)));
    pango_layout_set_attributes(l, attrs);
    pango_attr_list_unref(attrs);
    return adopt(new TextLayout(l, text, p));
}

} // namespace

// ---- TextLayout ---------------------------------------------------------------------------------------------------

TextLayout::TextLayout(PangoLayout* layout, std::wstring_view text, const Params& params)
    : layout_(layout), text_(text), p_(params) {
    if (PangoAttrList* a = pango_layout_get_attributes(layout_)) base_ = pango_attr_list_ref(a);
    // UTF-8 for Pango, and the byte offset of every code point (what is not a valid scalar value becomes U+FFFD).
    source_.reserve(text.size() + 8);
    sourceOffsets_.reserve(text.size() + 1);
    for (wchar_t wc : text) {
        sourceOffsets_.push_back(static_cast<int>(source_.size()));
        uint32_t c = static_cast<uint32_t>(wc);
        if (c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
        char buf[6];
        source_.append(buf, static_cast<size_t>(g_unichar_to_utf8(c, buf)));
    }
    sourceOffsets_.push_back(static_cast<int>(source_.size()));
    setDisplay(source_, sourceOffsets_, false);
    p_.maxWidth = std::max(1.f, p_.maxWidth);
    applyWidth();
}

TextLayout::~TextLayout() {
    g_object_unref(layout_);
    if (base_) pango_attr_list_unref(static_cast<PangoAttrList*>(base_));
}

void TextLayout::SetMaxWidth(float w) {
    w = std::max(1.f, w);
    if (w == p_.maxWidth) return;
    p_.maxWidth = w;
    applyWidth();
}

void TextLayout::setDisplay(const std::string& utf8, const std::vector<int>& offsets, bool modified) {
    pango_layout_set_text(layout_, utf8.data(), static_cast<int>(utf8.size()));
    offsets_ = offsets;
    chars_.clear();
    chars_.reserve(utf8.size() + 1);
    for (const char* s = utf8.data(); s < utf8.data() + utf8.size(); s = g_utf8_next_char(s))
        chars_.push_back(static_cast<int>(s - utf8.data()));
    chars_.push_back(static_cast<int>(utf8.size()));
    modified_ = modified;
    applyAttributes();
}

void TextLayout::applyAttributes() {
    auto* base = static_cast<PangoAttrList*>(base_);
    if (emphasis_.empty()) {
        pango_layout_set_attributes(layout_, base);
        return;
    }
    PangoAttrList* list = base ? pango_attr_list_copy(base) : pango_attr_list_new();
    const PangoFontDescription* desc = pango_layout_get_font_description(layout_);
    const float size = desc ? static_cast<float>(pango_font_description_get_size(desc)) / kPango : 14.f;
    auto c16 = [](float v) { return static_cast<guint16>(std::clamp(v, 0.f, 1.f) * 65535.f + 0.5f); };
    for (const Emphasis& e : emphasis_) {
        const guint start = static_cast<guint>(byteIndex(e.pos)), end = static_cast<guint>(byteIndex(e.pos + e.len));
        if (end <= start) continue;
        auto add = [&](PangoAttribute* a) {
            a->start_index = start;
            a->end_index = end;
            pango_attr_list_insert(list, a);
        };
        // The weight axis and the optical size of this size (a font description's variations replace the layout's).
        PangoFontDescription* d = pango_font_description_new();
        pango_font_description_set_variations(d, variations(e.weight, std::clamp(size, 12.f, 96.f)).c_str());
        add(pango_attr_font_desc_new(d));
        pango_font_description_free(d);
        add(pango_attr_weight_new(static_cast<PangoWeight>(std::clamp(static_cast<int>(e.weight / 100 + 0.5f) * 100, 100, 900))));
        add(pango_attr_foreground_new(c16(e.color.r), c16(e.color.g), c16(e.color.b)));
        add(pango_attr_foreground_alpha_new(std::max<guint16>(1, c16(e.color.a))));
    }
    pango_layout_set_attributes(layout_, list);
    pango_attr_list_unref(list);
}

void TextLayout::emphasize(uint32_t pos, uint32_t len, float weight, const Color& color) {
    emphasis_.push_back({pos, len, weight, color});
    spaceW_ = ellipsisW_ = -1;
    if (modified_) setDisplay(source_, sourceOffsets_, false);
    else applyAttributes();
    applyWidth();   // a heavier run is wider: trimmed again
}

float TextLayout::advance(const char* utf8) const {
    PangoLayout* l = pango_layout_new(pango_layout_get_context(layout_));
    pango_layout_set_font_description(l, pango_layout_get_font_description(layout_));
    pango_layout_set_attributes(l, static_cast<PangoAttrList*>(base_));
    pango_layout_set_text(l, utf8, -1);
    PangoRectangle logical;
    pango_layout_get_extents(l, nullptr, &logical);
    g_object_unref(l);
    return dips(logical.width);
}

// DirectWrite's layout: lines broken at word boundaries (a word longer than the line overflows it), each paragraph
// one line when not wrapping. With trimming (TextOptions::ellipsis) only the lines that fit the box's height show
// (maxLines / maxHeight; one line when not wrapping); a shown line wider than the box is cut short with "…", and so is
// the last one shown when its paragraph goes on below (not when the lines below are paragraphs of their own); "…"
// replaces whole clusters, the whitespace before it dropped. Pango lays the text out once as given; when trimming
// changes it, what shows is laid out again as the display text, its lines pinned with newlines.
void TextLayout::applyWidth() {
    const float w = p_.maxWidth;
    if (modified_) setDisplay(source_, sourceOffsets_, false);
    trimmed_.clear();
    pango_layout_set_ellipsize(layout_, PANGO_ELLIPSIZE_NONE);
    pango_layout_set_height(layout_, -1);
    pango_layout_set_wrap(layout_, PANGO_WRAP_WORD);
    pango_layout_set_width(layout_, p_.wrap ? units(w) : -1);
    invalidate();
    if (!p_.trims) return;

    int limit = std::numeric_limits<int>::max();
    if (p_.maxLines > 0) limit = p_.maxLines;
    else if (p_.maxHeight > 0 && p_.maxHeight < 99999.f)
        limit = std::max(1, static_cast<int>(std::floor((p_.maxHeight + 0.01f) / std::max(0.01f, p_.lineHeight))));

    std::vector<PangoLayoutLine*> lines;
    for (GSList* it = pango_layout_get_lines_readonly(layout_); it; it = it->next)
        lines.push_back(static_cast<PangoLayoutLine*>(it->data));
    const int count = static_cast<int>(lines.size());
    const int shown = std::min(count, limit);
    const char* src = source_.c_str();
    auto contentEnd = [&](int i) { return lines[i]->start_index + lines[i]->length; };
    auto overflows = [&](int i) {
        const int end = stripSpaces(src, lines[i]->start_index, contentEnd(i));
        return xAt(lines[i], end) > w + 0.5f;
    };
    bool change = count > shown;
    for (int i = 0; i < shown && !change; ++i) change = overflows(i);
    if (!change) return;

    if (ellipsisW_ < 0) ellipsisW_ = advance(kEllipsis);
    int nAttrs = 0;
    const PangoLogAttr* attrs = pango_layout_get_log_attrs_readonly(layout_, &nAttrs);
    // The end (a cluster boundary, whitespace before it dropped) of the longest run of line i that fits with "…".
    auto fit = [&](int i) {
        PangoLayoutLine* line = lines[i];
        const int start = line->start_index;
        int index = 0, trailing = 0;
        pango_layout_line_x_to_index(line, units(std::max(0.f, w - ellipsisW_)), &index, &trailing);
        // (the cluster there; `trailing` = its code points when past its middle; this text is the source here)
        uint32_t pos = std::min(position(index) + static_cast<uint32_t>(trailing), position(contentEnd(i)));
        const uint32_t first = position(start);
        for (; pos > first; --pos) {
            if (static_cast<int>(pos) < nAttrs && !attrs[pos].is_cursor_position) continue;
            const int end = stripSpaces(src, start, sourceOffsets_[pos]);
            if (xAt(line, end) + ellipsisW_ <= w + 0.5f) return end;
        }
        return start;
    };

    std::string out;
    out.reserve(source_.size() + 8);
    std::vector<int> offsets(sourceOffsets_.size());
    size_t p = 0;   // the next text position to map
    const size_t len = sourceOffsets_.size() - 1;
    auto dropTo = [&](int byte) {   // positions before `byte` not shown: they map to here
        while (p < len && sourceOffsets_[p] < byte) offsets[p++] = static_cast<int>(out.size());
    };
    auto copy = [&](int a, int b) {   // source bytes [a, b) shown
        dropTo(a);
        const int shift = static_cast<int>(out.size()) - a;
        while (p < len && sourceOffsets_[p] < b) {
            offsets[p] = sourceOffsets_[p] + shift;
            ++p;
        }
        out.append(source_, static_cast<size_t>(a), static_cast<size_t>(b - a));
    };
    for (int i = 0; i < shown; ++i) {
        const int start = lines[i]->start_index, end = contentEnd(i);
        const int next = i + 1 < count ? lines[i + 1]->start_index : static_cast<int>(source_.size());
        const bool hard = next > end;   // a paragraph delimiter follows (Pango leaves it out of the line)
        const bool last = i + 1 == shown;
        const bool cut = (last && count > shown && !hard) || overflows(i);
        if (cut) {
            copy(start, fit(i));
            dropTo(end);
            out += kEllipsis;
        } else {
            copy(start, end);
        }
        trimmed_.push_back(cut);
        if (last) break;
        if (hard) copy(end, next);
        else out += '\n';   // where Pango wrapped it: pinned
    }
    dropTo(std::numeric_limits<int>::max());
    offsets[len] = static_cast<int>(out.size());
    setDisplay(out, offsets, true);
    pango_layout_set_width(layout_, -1);   // every line is pinned
    invalidate();
}

int TextLayout::byteIndex(uint32_t pos) const {
    return offsets_[std::min<size_t>(pos, offsets_.size() - 1)];
}

uint32_t TextLayout::position(int byteIndex) const {
    const auto it = std::lower_bound(offsets_.begin(), offsets_.end(), byteIndex);
    return static_cast<uint32_t>(std::min<size_t>(it - offsets_.begin(), offsets_.size() - 1));
}

int TextLayout::charIndex(int byteIndex) const {
    const auto it = std::lower_bound(chars_.begin(), chars_.end(), byteIndex);
    return static_cast<int>(std::min<size_t>(it - chars_.begin(), chars_.size() - 1));
}

int TextLayout::charByte(int charIndex) const {
    return chars_[static_cast<size_t>(std::clamp<int>(charIndex, 0, static_cast<int>(chars_.size()) - 1))];
}

const std::vector<TextLayout::Line>& TextLayout::lines() const {
    if (linesValid_) return lines_;
    linesValid_ = true;
    lines_.clear();
    const char* utf8 = pango_layout_get_text(layout_);
    PangoLayoutIter* it = pango_layout_get_iter(layout_);
    do {
        PangoLayoutLine* line = pango_layout_iter_get_line_readonly(it);
        PangoRectangle inLayout, own;
        pango_layout_iter_get_line_extents(it, nullptr, &inLayout);
        pango_layout_line_get_extents(line, nullptr, &own);
        Line l{};
        l.line = line;
        l.width = dips(own.width);
        l.pangoX = dips(inLayout.x - own.x);
        l.start = position(line->start_index);
        const int end = line->start_index + line->length;
        int spaces = 0;
        const int content = stripSpaces(utf8, line->start_index, end, &spaces);
        l.visible = content < end ? std::clamp(xAt(line, content), 0.f, l.width) : l.width;
        // The space where Pango wrapped a line has no advance there; DirectWrite counts it (widthIncludingTrailing-
        // Whitespace).
        if (spaces > 0) {
            const int lastSpace = static_cast<int>(g_utf8_prev_char(utf8 + end) - utf8);
            if (l.width - xAt(line, lastSpace) < 0.01f) {
                if (spaceW_ < 0) spaceW_ = advance(" ");
                l.width += spaceW_;
            }
        }
        l.trimmed = lines_.size() < trimmed_.size() && trimmed_[lines_.size()];
        lines_.push_back(l);
    } while (pango_layout_iter_next_line(it));
    pango_layout_iter_free(it);

    const uint32_t len = length();
    const int align = p_.align;
    for (size_t i = 0; i < lines_.size(); ++i) {
        Line& l = lines_[i];
        l.end = i + 1 < lines_.size() ? lines_[i + 1].start : len;
        if (l.end < l.start) l.end = l.start;
        uint32_t e = l.end;
        while (e > l.start && isNewline(text_[e - 1])) --e;
        if (e > l.start && text_[e - 1] == L'\n' && e - 1 > l.start && text_[e - 2] == L'\r') --e;
        l.newline = l.end - e;
        uint32_t s = e;
        while (s > l.start && isSpace(static_cast<uint32_t>(text_[s - 1]))) --s;
        l.trailingSpace = e - s;
        // Aligned by the width without trailing whitespace (as DirectWrite aligns).
        PangoRectangle own;
        pango_layout_line_get_extents(static_cast<PangoLayoutLine*>(l.line), nullptr, &own);
        const float box = p_.maxWidth;
        const float offset = align == 1 ? (box - l.visible) * 0.5f : align == 2 ? box - l.visible : 0.f;
        l.x = offset - dips(own.x);
    }
    return lines_;
}

// ---- measuring ----------------------------------------------------------------------------------------------------

namespace {

const TextLayout::Line* lineAt(TextLayout* layout, uint32_t pos, size_t* index) {
    const auto& lines = layout->lines();
    if (lines.empty()) return nullptr;
    size_t i = 0;
    while (i + 1 < lines.size() && pos >= lines[i + 1].start) ++i;
    if (index) *index = i;
    return &lines[i];
}

// The text position after the grapheme cluster at `pos`.
uint32_t nextCluster(TextLayout* layout, uint32_t pos) {
    const uint32_t len = layout->length();
    if (pos >= len) return len;
    int n = 0;
    const PangoLogAttr* attrs = pango_layout_get_log_attrs_readonly(layout->pango(), &n);
    // Log attributes are per code point of the display text (plus one for its end).
    int c = layout->charIndex(layout->byteIndex(pos)) + 1;
    while (c < n - 1 && !attrs[c].is_cursor_position) ++c;
    return std::max(pos + 1, layout->position(layout->charByte(c)));
}

} // namespace

TextMetrics textMetrics(TextLayout* layout) {
    TextMetrics m{};
    if (!layout) return m;
    const auto& lines = layout->lines();
    float left = 1e30f, width = 0, withSpace = 0;
    for (const auto& l : lines) {
        PangoRectangle own;
        pango_layout_line_get_extents(static_cast<PangoLayoutLine*>(l.line), nullptr, &own);
        width = std::max(width, l.visible);
        withSpace = std::max(withSpace, l.width);
        left = std::min(left, l.x + dips(own.x));
    }
    m.left = lines.empty() ? 0 : left;
    m.top = 0;
    m.width = width;
    m.widthIncludingTrailingWhitespace = withSpace;
    m.lineCount = static_cast<uint32_t>(std::max<size_t>(1, lines.size()));
    m.height = layout->lineHeight() * static_cast<float>(m.lineCount);
    m.layoutWidth = layout->GetMaxWidth();
    m.layoutHeight = layout->GetMaxHeight();
    return m;
}

std::vector<LineMetrics> lineMetrics(TextLayout* layout) {
    std::vector<LineMetrics> out;
    if (!layout) return out;
    const auto& lines = layout->lines();
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        LineMetrics m;
        m.length = l.end - l.start;
        m.newlineLength = l.newline;
        m.trailingWhitespaceLength = l.trailingSpace + l.newline;
        m.height = layout->lineHeight();
        m.baseline = layout->baseline();
        m.isTrimmed = l.trimmed;
        out.push_back(m);
    }
    return out;
}

HitTestMetrics hitTestPosition(TextLayout* layout, uint32_t pos, bool trailing, float* x, float* y) {
    HitTestMetrics m{};
    float px = 0, py = 0;
    size_t i = 0;
    if (const auto* l = layout ? lineAt(layout, std::min(pos, layout->length()), &i) : nullptr) {
        pos = std::min(pos, layout->length());
        auto* line = static_cast<PangoLayoutLine*>(l->line);
        const uint32_t next = nextCluster(layout, pos);
        int lead = 0, trail = 0;
        pango_layout_line_index_to_x(line, layout->byteIndex(pos), FALSE, &lead);
        pango_layout_line_index_to_x(line, layout->byteIndex(pos), TRUE, &trail);
        if (pos >= layout->length() || pos >= l->end - l->newline) trail = lead;   // at a line's end: no character
        const float top = layout->lineHeight() * static_cast<float>(i);
        px = l->x + dips(trailing ? trail : lead);
        py = top;
        m.textPosition = pos;
        m.length = next - pos;
        m.left = l->x + dips(std::min(lead, trail));
        m.width = dips(std::abs(trail - lead));
        m.top = top;
        m.height = layout->lineHeight();
        m.isText = pos < l->end - l->newline;
    }
    if (x) *x = px;
    if (y) *y = py;
    return m;
}

HitTestMetrics hitTestPoint(TextLayout* layout, float x, float y, bool* trailing, bool* inside) {
    HitTestMetrics m{};
    bool tr = false, in = false;
    if (layout && !layout->lines().empty()) {
        const auto& lines = layout->lines();
        const float lh = std::max(0.001f, layout->lineHeight());
        const int n = static_cast<int>(lines.size());
        const int i = std::clamp(static_cast<int>(std::floor(y / lh)), 0, n - 1);
        const auto& l = lines[static_cast<size_t>(i)];
        auto* line = static_cast<PangoLayoutLine*>(l.line);
        int index = 0, trail = 0;
        const bool onLine = pango_layout_line_x_to_index(line, units(x - l.x), &index, &trail);
        uint32_t pos = layout->position(index);
        // Past a line that ends in a newline: Pango answers the last character's trailing edge, as DirectWrite does.
        tr = trail > 0;
        in = onLine && y >= 0 && y < lh * static_cast<float>(n);
        float cx = 0;
        m = hitTestPosition(layout, pos, false, &cx, nullptr);
        m.top = lh * static_cast<float>(i);
        m.isText = m.isText && in;
    }
    if (trailing) *trailing = tr;
    if (inside) *inside = in;
    return m;
}

std::vector<HitTestMetrics> hitTestRange(TextLayout* layout, uint32_t pos, uint32_t len, float originX, float originY) {
    std::vector<HitTestMetrics> boxes;
    if (!layout) return boxes;
    const uint32_t end = std::min(layout->length(), pos + len);
    pos = std::min(pos, layout->length());
    const auto& lines = layout->lines();
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& l = lines[i];
        const uint32_t a = std::max(pos, l.start), b = std::min(end, l.end);
        if (a > b || (a == b && !(len == 0 && a == pos))) continue;
        if (a == b && i + 1 < lines.size() && a == lines[i + 1].start && a != l.start) continue;
        auto* line = static_cast<PangoLayoutLine*>(l.line);
        const float top = originY + layout->lineHeight() * static_cast<float>(i);
        int* ranges = nullptr;
        int n = 0;
        if (a < b) pango_layout_line_get_x_ranges(line, layout->byteIndex(a), layout->byteIndex(b), &ranges, &n);
        if (n == 0) {   // an empty range, or only a newline: a zero-width box at its place
            int x = 0;
            pango_layout_line_index_to_x(line, layout->byteIndex(a), FALSE, &x);
            HitTestMetrics m{};
            m.textPosition = a;
            m.length = b - a;
            m.left = originX + l.x + dips(x);
            m.top = top;
            m.height = layout->lineHeight();
            m.isText = false;
            boxes.push_back(m);
        }
        for (int k = 0; k < n; ++k) {
            HitTestMetrics m{};
            m.textPosition = a;
            m.length = b - a;
            m.left = originX + l.x + (dips(ranges[2 * k]) - l.pangoX);
            m.width = dips(ranges[2 * k + 1] - ranges[2 * k]);
            m.top = top;
            m.height = layout->lineHeight();
            m.isText = true;
            boxes.push_back(m);
        }
        g_free(ranges);
    }
    return boxes;
}

void emphasizeRange(TextLayout* layout, uint32_t pos, uint32_t len, float weight, const Color& color) {
    if (layout && len > 0) layout->emphasize(pos, len, weight, color);
}

// ---- fonts --------------------------------------------------------------------------------------------------------

void Fonts::init() {
    FcInit();
    for (const auto& [res, file] : {std::pair{L"fonts/BricolageGrotesque.ttf", "BricolageGrotesque.ttf"},
                                    std::pair{L"fonts/JetBrainsMono.ttf", "JetBrainsMono.ttf"}}) {
        const auto data = res::load(res);
        if (data.empty()) {
            ST_LOG_WARN("fonts", "embedded font missing: {}", toUtf8(res));
            continue;
        }
        const std::string path = fontFile(data, file);
        if (path.empty() || !FcConfigAppFontAddFile(nullptr, reinterpret_cast<const FcChar8*>(path.c_str())))
            ST_LOG_WARN("fonts", "could not register {}", file);
    }
    // A font map made before (GTK may have one already) reads the configuration again.
    PangoFontMap* map = pango_cairo_font_map_get_default();
    if (PANGO_IS_FC_FONT_MAP(map)) pango_fc_font_map_config_changed(PANGO_FC_FONT_MAP(map));
    if (g_context) pango_context_changed(g_context);

    if (!familyExists(toUtf8(g_bundled))) {
        ST_LOG_WARN("fonts", "Bricolage Grotesque unavailable, falling back to the desktop font");
        g_bundled = segoeFamily();
    }
    g_display = g_bundled;
    if (!familyExists(toUtf8(g_mono))) {
        ST_LOG_WARN("fonts", "JetBrains Mono unavailable, falling back to Monospace");
        g_mono = toWide(resolveFamily("monospace"));
    }
}

const wchar_t* Fonts::displayFamily() { return g_display.c_str(); }
const wchar_t* Fonts::monoFamily() { return g_mono.c_str(); }

std::wstring Fonts::segoeFamily() {
    static std::wstring cached;
    if (!cached.empty()) return cached;
    std::string family;
    // GNOME's interface font ("Cantarell 11", "Ubuntu Sans 11"), when its settings schema is installed.
    if (GSettingsSchemaSource* src = g_settings_schema_source_get_default())
        if (GSettingsSchema* schema = g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE)) {
            if (g_settings_schema_has_key(schema, "font-name")) {
                GSettings* s = g_settings_new("org.gnome.desktop.interface");
                if (gchar* v = g_settings_get_string(s, "font-name")) {
                    PangoFontDescription* d = pango_font_description_from_string(v);
                    if (const char* f = pango_font_description_get_family(d)) family = f;
                    pango_font_description_free(d);
                    g_free(v);
                }
                g_object_unref(s);
            }
            g_settings_schema_unref(schema);
        }
    if (family.empty() || !familyExists(family)) family = resolveFamily("sans-serif");
    cached = toWide(family);
    return cached;
}

bool Fonts::usable(const std::wstring& family) {
    if (family.empty()) return false;
    return latinFamily(toUtf8(family));
}

bool Fonts::setUiFamily(const std::wstring& family) {
    std::wstring next = g_bundled;
    bool ok = true;
    if (!family.empty() && family != g_bundled) {
        if (usable(family)) {
            next = family;
        } else {
            ST_LOG_WARN("fonts", "UI font \"{}\" is not installed or not usable: the bundled font stays", toUtf8(family));
            ok = false;
        }
    }
    g_uiChoice = ok ? family : std::wstring{};
    if (next == g_display) return ok;
    g_display = std::move(next);
    ++g_fontGeneration;
    ST_LOG_INFO("fonts", "UI font: {}", toUtf8(g_display));
    return ok;
}

const std::wstring& Fonts::uiFamily() { return g_uiChoice; }
uint64_t Fonts::generation() { return g_fontGeneration; }

const std::vector<std::wstring>& Fonts::installedFamilies() {
    if (g_installedListed) return g_installed;
    g_installedListed = true;
    FcPattern* pat = latinPattern();
    FcObjectSet* os = FcObjectSetBuild(FC_FAMILY, FC_FILE, nullptr);
    FcFontSet* set = FcFontList(nullptr, pat, os);
    size_t total = 0;
    if (set) {
        total = static_cast<size_t>(set->nfont);
        for (int i = 0; i < set->nfont; ++i) {
            FcChar8* fam = nullptr;
            FcChar8* file = nullptr;
            if (FcPatternGetString(set->fonts[i], FC_FAMILY, 0, &fam) != FcResultMatch || !fam) continue;
            // The bundled fonts are the app's own, not installed ones.
            if (!g_fontDir.empty() && FcPatternGetString(set->fonts[i], FC_FILE, 0, &file) == FcResultMatch && file &&
                std::string_view(reinterpret_cast<const char*>(file)).starts_with(g_fontDir))
                continue;
            g_installed.push_back(toWide(reinterpret_cast<const char*>(fam)));
        }
        FcFontSetDestroy(set);
    }
    FcObjectSetDestroy(os);
    FcPatternDestroy(pat);
    std::sort(g_installed.begin(), g_installed.end(), [](const std::wstring& a, const std::wstring& b) {
        return toLowerTr(a) < toLowerTr(b);
    });
    g_installed.erase(std::unique(g_installed.begin(), g_installed.end()), g_installed.end());
    ST_LOG_INFO("fonts", "{} usable font families of {} faces", g_installed.size(), total);
    return g_installed;
}

ComPtr<TextLayout> makeFamilyLayout(std::wstring_view text, const std::wstring& family, float size, float weight,
                                    float maxWidth) {
    PangoFontDescription* desc = describe(family, size, weight, 0);
    // The family's own line height (DirectWrite's default spacing there).
    PangoFontMetrics* fm = pango_context_get_metrics(context(), desc, nullptr);
    const float ascent = dips(pango_font_metrics_get_ascent(fm)), descent = dips(pango_font_metrics_get_descent(fm));
    pango_font_metrics_unref(fm);
    TextLayout::Params p;
    p.maxWidth = maxWidth;
    p.maxHeight = size * 1.4f;
    p.lineHeight = std::max(1.f, ascent + descent);
    p.baseline = ascent;
    p.trims = true;
    auto layout = build(text, desc, p, 0);
    pango_font_description_free(desc);
    return layout;
}

ComPtr<TextLayout> makeLayout(std::wstring_view text, const TextStyle& style, float maxWidth, const TextOptions& opts,
                              float maxHeight) {
    const float lineH = style.size * style.lineHeight;
    float h = maxHeight;
    if (h <= 0) h = opts.wrap ? 100000.f : lineH;
    if (opts.wrap && opts.maxLines > 0) h = std::min(h, lineH * static_cast<float>(opts.maxLines) + 0.5f);

    std::wstring upper;
    if (style.uppercase) {
        upper = toUpperTr(text);
        text = upper;
    }
    const float opsz = style.mono ? 0.f : (style.opsz > 0 ? style.opsz : std::clamp(style.size, 12.f, 96.f));
    PangoFontDescription* desc = describe(style.mono ? g_mono : g_display, style.size, style.weight, opsz);
    TextLayout::Params p;
    p.maxWidth = maxWidth;
    p.maxHeight = h;
    p.lineHeight = lineH;
    p.baseline = lineH * 0.8f;
    p.align = static_cast<int>(opts.align);
    p.wrap = opts.wrap;
    p.trims = opts.ellipsis;
    if (opts.wrap && h < 99999.f) p.maxLines = std::max(1, static_cast<int>(std::floor((h + 0.01f) / std::max(0.01f, lineH))));
    auto layout = build(text, desc, p, style.tracking * style.size);
    pango_font_description_free(desc);
    return layout;
}

} // namespace st::gfx
