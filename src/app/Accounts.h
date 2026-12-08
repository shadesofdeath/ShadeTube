#pragma once
// Where the app's files live, and the title bar's catalog chip with its menu. Before 0.18 these files could live in a
// Spotify account's folder: app/LegacySpotify brings them back to the profile root.

#include "gfx/Text.h"
#include "gfx/Types.h"
#include "ui/Anim.h"
#include "ui/Popups.h"
#include "ui/Widget.h"

#include <filesystem>
#include <string>
#include <vector>

namespace st::app::accounts {

// The app's data folder (paths::appData()) and a file in it.
std::filesystem::path dataDir();
std::filesystem::path file(const wchar_t* name);

// The files that lived in an account's folder before 0.18 (a name also covers its ".old" / ".bak" / ".tmp" siblings).
const std::vector<std::wstring>& perAccountFiles();

// The chip's menu: the open catalog (YouTube Music / MusicBrainz), "Spotify kitaplığını içe aktar…", Gizli oturum.
std::vector<ui::MenuItem> menuItems();
void openMenu(gfx::Point windowPos);

// The title bar's source tag ("AÇIK KATALOG · YOUTUBE MUSIC") as a button that opens the menu under it. Mono label in
// fg.tertiary like the tag it replaces; hover / focus show a chevron and a soft pill.
class AccountChip : public ui::Widget {
public:
    AccountChip();
    float naturalWidth();
    void paint(gfx::Canvas& c) override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseUp(const ui::MouseEvent& e) override;
    void onMouseEnter() override;
    void onMouseLeave() override;
    LPCWSTR cursor() const override { return IDC_HAND; }
    bool activatable() const override { return true; }
    bool onActivate() override;
    std::wstring tooltip() const override;

private:
    void sync();
    void open();
    std::wstring label_;
    gfx::Text text_;
    ui::Anim hover_;
    bool pressed_ = false;
};

} // namespace st::app::accounts
