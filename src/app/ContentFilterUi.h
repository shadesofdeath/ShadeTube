#pragma once
// İçerik filtreleri, the app side (the list, the matching and the rules every picker asks: app/ContentFilter.h).
//
// - The policy follows Settings (aiFilter, skipExplicit): applySettings() after a change (Ayarlar), at start.
// - The AI list is only held while the AI filter is on: read from the cache (cache\content-filters\ai-artists.txt) on a
//   worker, fetched when the copy is a week old (checked ~30 s after start, then every 10 minutes; a failed attempt
//   waits 6 h) and by "Şimdi güncelle"; offline the copy in use stays. Turning the filter off drops it from memory.
// - A change of the list, the corrections, the policy or the kara liste: the player re-picks its prepared next song,
//   the window repaints (rows re-read their badges), endless playback checks the queue again.
// - Track and artist menus: "Yapay zekâ değil" / "Yapay zekâ olarak işaretle" (only while the AI filter is on).
// - Ayarlar › İçerik filtreleri (buildContentFilterRows, SettingsWidgets.h).
#include "catalog/Models.h"
#include "core/Async.h"
#include "ui/Popups.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace st::app::filters {

void applySettings();

struct ListStatus {
    size_t entries = 0;        // of the copy in use, else of the cached copy (0: none)
    int64_t fetchedAt = 0;     // unix seconds (0: never)
    std::string source;        // AiListSource::name
    std::string error;         // the last attempt's failure
    bool busy = false;         // a fetch is running
};
ListStatus listStatus();
void refreshNow();             // "Şimdi güncelle": fetches now (the cache is replaced only by a usable list)
void subscribe(Lifetime::Ref owner, std::function<void()> fn);   // the list's status changed; dies with `owner`

// The menu items for these credits (one item; a submenu for several): "Yapay zekâ değil" for an AI artist (the list's,
// the user's mark or a name match), else "Yapay zekâ olarak işaretle". Nothing while the AI filter is off.
void addAiMenuItems(std::vector<ui::MenuItem>& items, const std::vector<catalog::ArtistRef>& credits);

} // namespace st::app::filters
