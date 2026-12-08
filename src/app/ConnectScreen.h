#pragma once
// The welcome screen ("Nocturne" hero). Shown as a full-window overlay by the Shell on the first start (until a catalog
// is picked: Settings::catalogChosen). "YouTube Music ile keşfet" / "MusicBrainz ile keşfet" set that open catalog
// (Settings::openCatalog) and dismiss the overlay; "Spotify kitaplığını içe aktar…" picks YouTube Music the same way and
// opens the import of Spotify's data export (app/SpotifyExport).
#include "app/AppContext.h"
#include "gfx/Text.h"
#include "ui/Widget.h"

namespace st::ui {
class Button;
}

namespace st::app {

class ConnectScreen : public ui::Widget {
public:
    ConnectScreen();
    void layout() override;
    void layoutCompact();
    void paint(ui::Canvas& c) override;

private:
    ui::Button* ytm_;      // the primary choice
    ui::Button* mb_;       // beside or under it
    ui::Button* import_;   // under "Spotify'dan mı geliyorsun?"
    gfx::Text brand_, tag_, title1_, title2_, subtitle_, stepsHead_, without_;
    gfx::Text steps_[3];
    // Geometry from layout(), for paint(): it follows the window (a 960 DIP minimum, 150 % zoom, long languages). The
    // hero takes the largest display size whose lines fit its column; the brand lockup gives way on short windows (the
    // title bar names the app there).
    bool lockup_ = true;
    float heroSize_ = 64;
    gfx::Rect hero1_{}, hero2_{}, sub_{}, stepsHeadR_{}, stepR_[3]{}, withoutR_{};
};

} // namespace st::app
