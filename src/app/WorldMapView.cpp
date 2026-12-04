// Sanatçı dünya haritası, the map widget (see WorldMapView.h).
#include "app/WorldMapView.h"

#include "app/ArtistCountries.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "gfx/Theme.h"

#ifndef _WIN32
#include "app/WinCompat_linux.h"
#endif

#include <algorithm>
#include <cmath>

namespace st::app {

using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {
constexpr float kPointRadius = 3.5f;   // a point country's dot (DIPs)
constexpr float kPointHit = 7.f;       // ...and how near the pointer must be

gfx::Point toScreen(const WorldMapView::Frame& f, worldmap::MapPoint p) { return {f.offset.x + p.x * f.scale, f.offset.y + p.y * f.scale}; }

std::vector<gfx::Point> toPoints(const std::vector<worldmap::MapPoint>& ring) {
    std::vector<gfx::Point> out;
    out.reserve(ring.size());
    for (const auto& p : ring) out.push_back({p.x, p.y});
    return out;
}

// Land without plays (and the legend's first swatch): the raised surface, a step towards the text color so the
// continents read on either theme.
gfx::Color land() { return gfx::Color::lerp(colors().bgRaised, colors().fgPrimary, 0.06f); }
} // namespace

WorldMapView::WorldMapView()
    : atlas_(worldmap::Atlas::embedded()), cardName_({}, type::body), cardTime_({}, type::caption), cardTop_({}, type::caption),
      readout_({}, type::secondary), note_({}, type::caption), legendLow_(tr(L"Az"), type::caption), legendHigh_(tr(L"Çok"), type::caption) {
    focusable = true;
    std::vector<std::vector<gfx::Point>> all;
    paths_.reserve(atlas_.countries().size());
    for (const auto& c : atlas_.countries()) {
        std::vector<std::vector<gfx::Point>> rings;
        for (const auto& ring : c.rings) {
            rings.push_back(toPoints(ring));
            all.push_back(rings.back());
        }
        paths_.emplace_back(std::move(rings));
    }
    borders_ = gfx::Path(std::move(all));
    totals_.assign(atlas_.countries().size(), nullptr);
    countries::mapShown(true);
    // SHADETUBE_STATS_HOVER = <ISO code> (dev / screenshots): that country drawn hovered, its card at its label point.
    wchar_t buf[8];
    if (GetEnvironmentVariableW(L"SHADETUBE_STATS_HOVER", buf, 8) == 2) devHover_ = worldmap::mapCode(toUtf8(buf));
}

WorldMapView::~WorldMapView() { countries::mapShown(false); }

void WorldMapView::setData(worldmap::CountryListening data) {
    data_ = std::move(data);
    std::fill(totals_.begin(), totals_.end(), nullptr);
    for (const auto& t : data_.countries)
        if (const auto* c = atlas_.find(t.code)) totals_[static_cast<size_t>(c - atlas_.countries().data())] = &t;
    if (keyIndex_ >= static_cast<int>(data_.countries.size())) keyIndex_ = -1;
    invalidate();
}

void WorldMapView::setSelected(const std::string& code) {
    if (selected_ == code) return;
    selected_ = code;
    invalidate();
}

void WorldMapView::setNote(std::wstring note) {
    if (note_.text() == note) return;
    note_.setText(std::move(note));
    requestLayout();
    invalidate();
}

float WorldMapView::mapHeight(float width) const {
    const float w = atlas_.max().x - atlas_.min().x, h = atlas_.max().y - atlas_.min().y;
    if (!(w > 0)) return 0;
    return std::min(kMaxMapH, std::floor(width * h / w));
}

float WorldMapView::preferredHeight(float width) {
    return mapHeight(width) + kReadoutGap + kReadout + (note_.text().empty() ? 0 : kNoteGap + kNote);
}

WorldMapView::Frame WorldMapView::frameFor(const gfx::Rect& r, const worldmap::Atlas& atlas) {
    Frame f;
    const float w = atlas.max().x - atlas.min().x, h = atlas.max().y - atlas.min().y;
    if (!(w > 0) || !(h > 0)) return f;
    const float mapH = std::min(kMaxMapH, std::floor(r.w * h / w));
    f.scale = std::min(r.w / w, mapH / h);
    const float drawnW = w * f.scale, drawnH = h * f.scale;
    f.map = {r.x + (r.w - drawnW) * 0.5f, r.y + (mapH - drawnH) * 0.5f, drawnW, drawnH};
    f.offset = {f.map.x - atlas.min().x * f.scale, f.map.y - atlas.min().y * f.scale};
    return f;
}

WorldMapView::Frame WorldMapView::frame() const { return frameFor(rect(), atlas_); }

const worldmap::Country* WorldMapView::countryAt(gfx::Point p) const {
    const Frame f = frame();
    if (!(f.scale > 0) || !f.map.inset(-kPointHit).contains(p)) return nullptr;
    const worldmap::MapPoint m{(p.x - f.offset.x) / f.scale, (p.y - f.offset.y) / f.scale};
    const auto* first = atlas_.countries().data();
    // Point countries are hit only where a dot is drawn (they have plays).
    return atlas_.hitTest(m, kPointHit / f.scale, [this, first](const worldmap::Country& c) {
        return totals_[static_cast<size_t>(&c - first)] != nullptr;
    });
}

gfx::Color WorldMapView::fillOf(const worldmap::CountryTotal* t) const {
    const auto& col = colors();
    if (!t || data_.maxMs <= 0 || t->listenedMs <= 0) return land();
    // The heatmap's scale: square root, so a country with a little stays visible next to the top one.
    const float v = std::sqrt(static_cast<float>(t->listenedMs) / static_cast<float>(data_.maxMs));
    return accent().base.mulAlpha(0.16f + 0.84f * v);
}

gfx::Rect WorldMapView::screenBounds(const worldmap::Country& c) const {
    const Frame f = frame();
    if (c.isPoint()) {
        const gfx::Point p = toScreen(f, c.label);
        return {p.x - kPointRadius - 2, p.y - kPointRadius - 2, 2 * kPointRadius + 4, 2 * kPointRadius + 4};
    }
    const gfx::Point a = toScreen(f, c.min), b = toScreen(f, c.max);
    return {a.x, a.y, b.x - a.x, b.y - a.y};
}

std::wstring WorldMapView::timeOf(const worldmap::CountryTotal& t) const {
    std::wstring s = durationText ? durationText(t.listenedMs) : std::to_wstring(t.listenedMs / 60'000);
    if (t.streams > 0) s += L" · " + i18n::plural(L"{} dinleme", t.streams);
    return s;
}

void WorldMapView::paint(gfx::Canvas& c) {
    const gfx::Rect r = rect();
    const auto& col = colors();
    const Frame f = frame();
    if (!(f.scale > 0)) return;
    const auto& list = atlas_.countries();
    if (!devHover_.empty() && !hot_)
        if ((hot_ = atlas_.find(devHover_))) hotAt_ = toScreen(f, hot_->label);
    // Land: neutral, then the countries with plays on the accent scale over it.
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].isPoint()) continue;
        c.fillPath(paths_[i], f.offset, f.scale, land());
        if (totals_[i]) c.fillPath(paths_[i], f.offset, f.scale, fillOf(totals_[i]));
    }
    // Borders in the page's color: the countries read as separate shapes on either theme.
    c.strokePath(borders_, f.offset, f.scale, col.bgBase, 0.75f);
    // Hovered / selected / keyboard country: outlined (a shape) or ringed (a dot).
    const worldmap::Country* sel = selected_.empty() ? nullptr : atlas_.find(selected_);
    const worldmap::Country* key = keyboardFocused() && keyIndex_ >= 0 ? atlas_.find(data_.countries[static_cast<size_t>(keyIndex_)].code) : nullptr;
    for (const worldmap::Country* mark : {hot_, key, sel}) {
        if (!mark || mark->isPoint()) continue;
        const size_t i = static_cast<size_t>(mark - list.data());
        if (mark == hot_ && mark != sel) c.fillPath(paths_[i], f.offset, f.scale, col.overlayHover);
        c.strokePath(paths_[i], f.offset, f.scale, mark == sel ? col.fgPrimary : col.fgSecondary, mark == sel ? 2.f : 1.25f);
    }
    // The small countries with plays: dots (a ring in the page's color keeps them apart from the land under them).
    for (size_t i = 0; i < list.size(); ++i) {
        if (!list[i].isPoint() || !totals_[i]) continue;
        const gfx::Point p = toScreen(f, list[i].label);
        const bool marked = &list[i] == hot_ || &list[i] == sel || &list[i] == key;
        c.fillCircle(p, kPointRadius + 1.5f, marked ? (&list[i] == sel ? col.fgPrimary : col.fgSecondary) : col.bgBase);
        c.fillCircle(p, kPointRadius, land());
        c.fillCircle(p, kPointRadius, fillOf(totals_[i]));
    }

    const float mapH = mapHeight(r.w);
    paintReadout(c, {r.x, r.y + mapH + kReadoutGap, r.w, kReadout});
    if (!note_.text().empty())
        c.text(note_, {r.x, r.y + mapH + kReadoutGap + kReadout + kNoteGap, r.w, kNote}, col.fgTertiary, gfx::VAlign::Center);

    if (hot_) paintCard(c, *hot_, {r.x, r.y, r.w, mapH});
}

void WorldMapView::paintReadout(gfx::Canvas& c, const gfx::Rect& row) {
    const auto& col = colors();
    // Legend: "Az" five swatches "Çok" (the heatmap's).
    const float lowW = std::ceil(legendLow_.measure().w), highW = std::ceil(legendHigh_.measure().w);
    const float legendW = lowW + 8 + 5 * (kSwatch + 3) + 5 + highW;
    float x = row.right() - legendW;
    c.text(legendLow_, {x, row.y, lowW, row.h}, col.fgTertiary, gfx::VAlign::Center);
    x += lowW + 8;
    for (int i = 0; i < 5; ++i) {
        const gfx::Rect sw{x + i * (kSwatch + 3), row.y + (row.h - kSwatch) * 0.5f, kSwatch, kSwatch};
        c.fillRounded(sw, gfx::radii().badge, land());
        if (i > 0) c.fillRounded(sw, gfx::radii().badge, accent().base.mulAlpha(0.16f + 0.84f * std::sqrt(i / 4.f)));
    }
    x += 5 * (kSwatch + 3) + 5;
    c.text(legendHigh_, {x, row.y, highW, row.h}, col.fgTertiary, gfx::VAlign::Center);

    // The selected country, else the top one.
    std::wstring text;
    if (const auto* t = selected_.empty() ? nullptr : data_.find(selected_)) {
        text = worldmap::countryName(t->code) + L" · " + timeOf(*t) + L" · " + i18n::plural(L"{} sanatçı", static_cast<int64_t>(t->artists.size()));
    } else if (!selected_.empty()) {
        text = worldmap::countryName(selected_) + L" · " + tr(L"Dinleme yok");
    } else if (!data_.countries.empty()) {
        const auto& top = data_.countries.front();
        text = i18n::format(tr(L"En çok dinlediğin ülke: {}"), {worldmap::countryName(top.code)}) + L" · " +
               (durationText ? durationText(top.listenedMs) : std::wstring());
    }
    readout_.setText(std::move(text));
    c.text(readout_, {row.x, row.y, std::max(0.f, row.w - legendW - 16), row.h}, col.fgSecondary, gfx::VAlign::Center);
}

void WorldMapView::paintCard(gfx::Canvas& c, const worldmap::Country& country, const gfx::Rect& map) {
    const auto& col = colors();
    const auto* t = totals_[static_cast<size_t>(&country - atlas_.countries().data())];
    cardName_.setText(worldmap::countryName(country.code));
    cardTime_.setText(t ? timeOf(*t) : std::wstring(tr(L"Dinleme yok")));
    cardTop_.setText(t && !t->artists.empty() ? i18n::format(tr(L"En çok: {}"), {toWide(t->artists.front().artist.name)}) : std::wstring());
    constexpr float padX = 12, padY = 9, lineGap = 2;
    const float nameH = std::ceil(cardName_.measure().h), timeH = std::ceil(cardTime_.measure().h);
    const float topH = cardTop_.text().empty() ? 0 : std::ceil(cardTop_.measure().h);
    const float w = std::min(map.w, std::max({cardName_.measure().w, cardTime_.measure().w, cardTop_.measure().w}) + 2 * padX + 1);
    const float h = padY * 2 + nameH + lineGap + timeH + (topH > 0 ? lineGap + topH : 0);
    // Beside the pointer, flipped to stay on the map.
    float x = hotAt_.x + 16, y = hotAt_.y + 18;
    if (x + w > map.right()) x = hotAt_.x - 12 - w;
    if (y + h > map.bottom()) y = hotAt_.y - 12 - h;
    x = std::clamp(x, map.x, std::max(map.x, map.right() - w));
    y = std::clamp(y, map.y, std::max(map.y, map.bottom() - h));
    const gfx::Rect card{std::round(x), std::round(y), std::ceil(w), std::ceil(h)};
    c.shadow(card, gfx::radii().tooltip, 16, 6, col.shadowMenu);
    c.fillRounded(card, gfx::radii().tooltip, col.bgElevated);
    c.strokeRounded(card, gfx::radii().tooltip, col.hairStrong);
    float ty = card.y + padY;
    c.text(cardName_, {card.x + padX, ty, card.w - 2 * padX, nameH}, col.fgPrimary);
    ty += nameH + lineGap;
    c.text(cardTime_, {card.x + padX, ty, card.w - 2 * padX, timeH}, col.fgSecondary);
    if (topH > 0) {
        ty += timeH + lineGap;
        c.text(cardTop_, {card.x + padX, ty, card.w - 2 * padX, topH}, col.fgSecondary);
    }
}

void WorldMapView::setHot(const worldmap::Country* c, gfx::Point at) {
    if (c == hot_ && (!c || (std::abs(at.x - hotAt_.x) < 0.5f && std::abs(at.y - hotAt_.y) < 0.5f))) return;
    hot_ = c;
    hotAt_ = at;
    invalidate();
}

void WorldMapView::onMouseMove(const ui::MouseEvent& e) { setHot(countryAt(e.pos), e.pos); }
void WorldMapView::onMouseLeave() { setHot(nullptr, {}); }

bool WorldMapView::onMouseDown(const ui::MouseEvent& e) {
    if (e.button != ui::MouseButton::Left) return false;
    pressed_ = countryAt(e.pos);
    return true;
}

void WorldMapView::onMouseUp(const ui::MouseEvent& e) {
    const auto* at = countryAt(e.pos);
    const bool click = at == pressed_;
    pressed_ = nullptr;
    if (!click) return;
    // A country: selected (again: cleared); the sea: cleared.
    const std::string code = at && at->code != selected_ ? at->code : std::string();
    if (code == selected_) return;
    setSelected(code);
    if (onSelect) onSelect(code);
}

LPCWSTR WorldMapView::cursor() const { return hot_ ? IDC_HAND : IDC_ARROW; }

bool WorldMapView::onActivate() {
    if (keyIndex_ < 0 || keyIndex_ >= static_cast<int>(data_.countries.size())) return false;
    const std::string code = data_.countries[static_cast<size_t>(keyIndex_)].code;
    setSelected(code);
    if (onSelect) onSelect(code);
    return true;
}

bool WorldMapView::onKeyDown(const ui::KeyEvent& e) {
    if (e.ctrl || e.alt) return false;
    const int n = static_cast<int>(data_.countries.size());
    switch (e.vk) {
    case VK_LEFT:
    case VK_RIGHT:
        if (n == 0) return false;
        keyIndex_ = keyIndex_ < 0 ? 0 : (keyIndex_ + (e.vk == VK_RIGHT ? 1 : n - 1)) % n;
        invalidate();
        return true;
    case VK_ESCAPE:
        if (selected_.empty()) return false;
        setSelected({});
        if (onSelect) onSelect({});
        return true;
    default: return false;
    }
}

gfx::Rect WorldMapView::focusRect() const {
    if (keyIndex_ >= 0 && keyIndex_ < static_cast<int>(data_.countries.size()))
        if (const auto* c = atlas_.find(data_.countries[static_cast<size_t>(keyIndex_)].code)) return screenBounds(*c).inset(-4);
    return frame().map;
}

} // namespace st::app
