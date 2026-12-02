#pragma once
// "Ana sayfayı düzenle" on the page (docs/DEVELOPMENT.md, "Customize Home"): the Home's movable sections, the editor
// that orders and hides them, the "Sabitlenenler" shelf and the menu items that pin a collection to it. The layout
// itself (order, hidden, pins; per account) is app/HomeLayout. Also the support card ("Bir kahve ısmarla") and the
// app's other ways to reach the developer's support page.
#include "app/HomeLayout.h"
#include "app/HomeWidgets.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/Popups.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace st::app::home {

class Editor;

// The page's sections, shown in the user's order. The page adds one per shelf (or block) and builds into the column
// add() returns, in its natural order, then calls arrange(). A section can be rebuilt (reset()), and the sections of a
// `group` dropped and added again later (the open catalog's part lands after the rest): they come back at the group's
// place. A `fixed` section (a placeholder, an error) is not in the editor, never hidden and keeps its natural place.
// Sections with nothing in them take no room. While editing, the editor shows instead of the sections; otherwise the
// "Ana sayfayı düzenle" button sits under the last one.
class Sections : public ui::Widget {
public:
    Sections();
    ui::Column* add(const std::string& id, std::wstring title, const std::string& group = {}, bool fixed = false);
    // The support card's section: placed right after the first section with something in it, until the user moves it.
    ui::Column* addAfterFirst(const std::string& id, std::wstring title);
    ui::Column* reset(const std::string& id);   // that section emptied (to build again); nullptr when there is none
    void clearGroup(const std::string& group);
    void arrange();                             // order / visibility from homelayout::current()
    void setEditing(bool on);
    bool editing() const { return editing_; }
    float preferredHeight(float w) override;
    void layout() override;

private:
    class Section;
    Section* find(const std::string& id) const;
    std::vector<std::string> naturalOrder() const;
    float place(float w, bool apply);
    std::vector<std::string> natural_;               // section ids in the page's order
    std::vector<std::pair<std::string, size_t>> groupAt_;   // a cleared group: where its sections go again
    std::string afterFirst_;                         // addAfterFirst()'s id
    std::unordered_set<std::string> listed_;         // rows of this editing session: they stay while their data
                                                     // reloads (a section shown again is fetched then)
    Editor* editor_ = nullptr;
    ui::Button* edit_ = nullptr;                     // "Ana sayfayı düzenle"
    bool editing_ = false;
};

// Editing (there is one Home): while on, the page shows the editor. Ends with the page.
bool editing();
void setEditing(bool on);
void subscribeEditing(std::weak_ptr<const void> owner, std::function<void()> fn);
void openEditor();   // the command palette: Ana Sayfa, editing

// ---- Pins -----------------------------------------------------------------------------------------------------------
homelayout::Pin pinOf(std::string kind, std::string id, const std::string& name, const std::vector<catalog::Image>& images,
                      std::wstring subtitle = {});
// "Ana sayfaya sabitle" / "Ana sayfadan kaldır" for a collection's menus.
ui::MenuItem pinMenuItem(homelayout::Pin pin);
// A Home card's context menu by kind ("album", "playlist", "liked", "artist"): the shared card menus with the pin item.
std::function<void(gfx::Point)> cardMenu(std::string kind, std::string id, std::string name, std::vector<catalog::Image> images);
// The "Sabitlenenler" shelf (nothing without pins). `resolve` turns a player context ("album:<id>", "liked"...) into
// what the library knows of it now (fresher than what the pin kept); it may return nothing.
void addPinnedShelf(ui::Column* c, const std::function<std::optional<Item>(const std::string& context)>& resolve);

// ---- Support ----------------------------------------------------------------------------------------------------------
inline constexpr const wchar_t* kSupportUrl = L"https://buymeacoffee.com/berkayay";
inline constexpr int64_t kSupportSnoozeDays = 60;   // the card's × hides it this long
// Opens the support page in the default browser (SHADETUBE_NO_BROWSER: only logged, docs 5.4).
void openSupportPage();
// The Home's support card; nothing while the user's × keeps it away (Settings::supportCardHiddenAt).
void addSupportCard(ui::Column* c);
bool supportCardDue(int64_t hiddenAt, int64_t nowUnix);

} // namespace st::app::home
