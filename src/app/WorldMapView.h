#pragma once
// "Sanatçı dünya haritası" (İstatistikler, docs/DEVELOPMENT.md 3.94), the map widget: the countries (app/WorldMap's
// atlas, Equal Earth) colored by the listening time of their artists on the accent scale of the "Dinleme saatleri"
// heatmap (neutral land without plays), the countries too small for the map as dots when they have plays. Hovering a
// country highlights it with a card (name, time and plays, the top artist); a click selects it (onSelect: the Stats
// page opens the country's panel below). Under the map a readout (the top country, or the selected one) with the
// legend, and a note (how many artists' countries are known, lookups still running).
//
// Keyboard: Left / Right step through the countries with plays (most time first), Enter selects, Escape clears.
#include "app/WorldMap.h"
#include "gfx/Canvas.h"
#include "ui/Widget.h"

#include <functional>
#include <string>
#include <vector>

namespace st::app {

class WorldMapView : public ui::Widget {
public:
    WorldMapView();
    ~WorldMapView() override;

    void setData(worldmap::CountryListening data);
    const worldmap::CountryListening& data() const { return data_; }
    void setSelected(const std::string& code);
    const std::string& selected() const { return selected_; }
    void setNote(std::wstring note);
    // The duration text of the page ("12 sa 40 dk").
    std::function<std::wstring(int64_t ms)> durationText;
    std::function<void(const std::string& code)> onSelect;   // "" = cleared

    float preferredHeight(float width) override;
    void paint(gfx::Canvas& c) override;
    void onMouseMove(const ui::MouseEvent& e) override;
    void onMouseLeave() override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseUp(const ui::MouseEvent& e) override;
    LPCWSTR cursor() const override;
    bool activatable() const override { return true; }
    bool onActivate() override;
    bool onKeyDown(const ui::KeyEvent& e) override;
    gfx::Rect focusRect() const override;

    // Pure geometry (tests and the hover card): the map's place in a widget `width` DIPs wide.
    struct Frame {
        gfx::Rect map;           // where the world is drawn
        float scale = 1;         // DIPs per map unit
        gfx::Point offset;       // screen = offset + map point * scale
    };
    static Frame frameFor(const gfx::Rect& r, const worldmap::Atlas& atlas);

private:
    static constexpr float kMaxMapH = 560, kReadoutGap = 14, kReadout = 20, kNoteGap = 4, kNote = 18, kSwatch = 10;
    float mapHeight(float width) const;
    Frame frame() const;
    const worldmap::Country* countryAt(gfx::Point p) const;
    gfx::Color fillOf(const worldmap::CountryTotal* t) const;
    gfx::Rect screenBounds(const worldmap::Country& c) const;
    void paintCard(gfx::Canvas& c, const worldmap::Country& country, const gfx::Rect& map);
    void paintReadout(gfx::Canvas& c, const gfx::Rect& row);
    std::wstring timeOf(const worldmap::CountryTotal& t) const;
    void setHot(const worldmap::Country* c, gfx::Point at);

    const worldmap::Atlas& atlas_;
    std::vector<gfx::Path> paths_;                // per atlas country (empty for point countries)
    gfx::Path borders_;                           // every ring: the borders, stroked once
    std::vector<const worldmap::CountryTotal*> totals_;   // per atlas country (nullptr = no plays)
    worldmap::CountryListening data_;
    std::string selected_;
    const worldmap::Country* hot_ = nullptr;
    const worldmap::Country* pressed_ = nullptr;
    gfx::Point hotAt_;
    int keyIndex_ = -1;                           // keyboard: the index in data_.countries
    std::string devHover_;                        // SHADETUBE_STATS_HOVER (screenshots)
    gfx::Text cardName_, cardTime_, cardTop_, readout_, note_, legendLow_, legendHigh_;
};

} // namespace st::app
