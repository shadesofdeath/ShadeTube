#pragma once
// Several queues in the app (player/Queues.h is the model, Player the switching): the queue panel's picker menu, the
// name / delete dialogs and the command palette's entries. UI thread only.
//
// Rules the UI states (docs/DEVELOPMENT.md "Several queues"): at most QueueSet::kMax queues; switching changes what
// plays (the queue left keeps its song and position, the other one continues from its own, playing when something
// played); "Yeni sıra" makes an empty queue the active one; "Kuyruğu yeni sıraya taşı" moves the upcoming songs into a
// new queue and leaves the playing song alone; shuffle and repeat are per queue. Listen together: only the host
// switches (guests see the host's active queue; the picker is hidden for them).
#include "gfx/Types.h"

#include <functional>
#include <string>
#include <vector>

namespace st::ui {
struct MenuItem;
}

namespace st::app::queues {

// The picker is shown (a player exists and this PC is no listen-together guest).
bool available();
// The active queue's name ("Sıra 1", "Parti").
std::wstring activeName();
// The picker's menu: every queue (the active one checked, its song count as the hint), then "Yeni sıra…", "Kuyruğu yeni
// sıraya taşı…", "Sırayı yeniden adlandır…", "Sırayı sil".
std::vector<ui::MenuItem> menuItems();
void showMenu(gfx::Point windowPos);

void promptNew();                 // name dialog -> Player::newQueue (a toast at the limit)
void promptMoveUpcoming();        // name dialog -> Player::moveUpcomingToNewQueue, a toast with "Geç"
void promptRename(int index);
void confirmDelete(int index);    // asks when the queue has songs
void switchTo(int index);         // Player::switchQueue + a short toast

// Command palette: "Sıraya geç: <ad>" for each other queue, "Yeni sıra", "Kuyruğu yeni sıraya taşı".
struct PaletteCommand {
    std::string key;
    std::wstring title;
    std::string icon;
    std::function<void()> run;
};
std::vector<PaletteCommand> paletteCommands();

} // namespace st::app::queues
