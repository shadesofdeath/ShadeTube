#include "app/Accounts.h"

#include "app/AppContext.h"
#include "app/Source.h"
#include "app/SpotifyExport.h"
#include "core/I18n.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "ui/Controls.h"
#include "ui/Window.h"

#include <cmath>
#include <utility>

namespace st::app::accounts {

using gfx::Color;
using gfx::colors;
using gfx::Rect;
namespace type = gfx::type;

const std::vector<std::wstring>& perAccountFiles() {
    // The listening history and every imported history next to it (ListenStats::importedFileFor: Spotify, Last.fm and
    // ListenBrainz, each with its import cursors), then the rest.
    static const std::vector<std::wstring> names = {L"listening.json",       L"listening-imported.json", L"listening-lastfm.json",
                                                    L"listening-listenbrainz.json", L"blacklist.json", L"new-releases.json",
                                                    L"smart-lists.json",     L"library-recents.json",
                                                    L"rule-lists.json",      L"rule-sources.json",
                                                    L"home-layout.json",     L"snoozed.json"};
    return names;
}

std::filesystem::path dataDir() { return paths::appData(); }

std::filesystem::path file(const wchar_t* name) { return dataDir() / name; }

std::vector<ui::MenuItem> menuItems() {
    std::vector<ui::MenuItem> items;
    // The open catalog, as in Ayarlar › Katalog.
    const bool yt = Settings::get().openCatalog == "ytmusic";
    auto pick = [](const char* id) {
        return [id = std::string(id)] {
            if (Settings::get().openCatalog == id) return;
            Settings::get().openCatalog = id;
            Settings::get().markDirty();
            source::applyOpenCatalog(true);
        };
    };
    // A choice of two: the check mark says which (no icons, like the menus' other radio groups).
    ui::MenuItem ytm{L"YouTube Music", "", L"", pick("ytmusic")};
    ytm.checked = yt;
    ui::MenuItem mb{L"MusicBrainz", "", L"", pick("musicbrainz")};
    mb.checked = !yt;
    items.push_back(std::move(ytm));
    items.push_back(std::move(mb));
    items.push_back(ui::MenuItem::sep());
    if (spotify_export::kCanImport) {
        items.push_back({tr(L"Spotify kitaplığını içe aktar…"), "download", L"", [] { spotify_export::openImport(); }});
        items.push_back(ui::MenuItem::sep());
    }
    items.push_back(privateSessionMenuItem());   // Gizli oturum (app/PrivateSession)
    return items;
}

void openMenu(gfx::Point windowPos) {
    if (ctx().window) ui::Menu::open(ctx().window, windowPos, menuItems());
}

// ---------------------------------------------------------------------------------------------------
// Title bar chip

AccountChip::AccountChip() : text_({}, type::monoLabel) {
    focusable = true;
    sync();
}

void AccountChip::sync() {
    const std::wstring label = source::sourceLabel();
    if (label != label_) {
        const bool first = label_.empty();
        label_ = label;
        text_.setText(label_);
        if (!first && parent()) parent()->requestLayout();   // the title bar sizes the chip to its label
    }
}

float AccountChip::naturalWidth() {
    sync();
    return std::ceil(text_.measure().w) + 8 + 6 + 10 + 8;
}

void AccountChip::paint(gfx::Canvas& c) {
    sync();
    const Rect r = rect();
    const auto& col = colors();
    const float h = hover_;
    if (h > 0.001f) c.fillPill(r, col.overlayHover.mulAlpha(h));
    const Color fg = Color::lerp(col.fgTertiary, col.fgSecondary, h);
    const float tw = std::max(0.f, r.w - 8 - 6 - 10 - 8);
    c.text(text_, {r.x + 8, r.y, tw, r.h}, fg, gfx::VAlign::Center);
    c.icon("chevron-down", {r.right() - 8 - 10, r.cy() - 5, 10, 10}, fg.mulAlpha(0.6f + 0.4f * h));
}

bool AccountChip::onMouseDown(const ui::MouseEvent& e) {
    if (e.button != ui::MouseButton::Left) return false;
    pressed_ = true;
    return true;
}

void AccountChip::onMouseUp(const ui::MouseEvent& e) {
    const bool was = std::exchange(pressed_, false);
    if (was && rect().contains(e.pos)) open();
}

void AccountChip::onMouseEnter() { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }

void AccountChip::onMouseLeave() { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }

bool AccountChip::onActivate() {
    open();
    return true;
}

std::wstring AccountChip::tooltip() const { return tr(L"Katalog"); }

void AccountChip::open() {
    const Rect wr = toWindow(rect());
    openMenu({wr.x, wr.bottom() + 4});
}

} // namespace st::app::accounts
