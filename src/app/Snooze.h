#pragma once
// "30 gün ertele" (docs/DEVELOPMENT.md, "Snoozed songs"): a song the user is tired of for a while. Until it expires the
// player never picks it by itself — auto-advance, next / previous, a header-played or shuffled list, the repeat wrap and
// the prefetch pass over it, song radio, endless playback and smart shuffle leave it out — while a row the user picks
// directly still plays (the kara liste's rules, app/Radio.cpp wires both). Lists dim it with an "ERTELENDİ · 12 GÜN"
// badge; its menu has "Ertelemeyi kaldır"; Ayarlar › Kara liste lists them. Expiry needs nothing: an entry whose time
// is up simply stops matching, and prune() (housekeeping) drops it from the file.
//
// Stored per Spotify account in snoozed.json (app/Accounts; the profile's own without an account), rewritten on every
// change (write, flush, atomic replace; a damaged file is kept as .bad). UI thread only. Standalone (core + catalog) so
// tests compile it directly.
//
// Matching: the song's id, or another release of the same recording: the same title + first artist (case / accent
// folded) with durations within 3 s when both are known, or from another catalog when one is unknown (the kara liste's
// rule, so a snoozed Spotify song stays snoozed as its YouTube Music copy).
#include "catalog/Models.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace st::app::snooze {

inline constexpr int kDays = 30;
inline constexpr size_t kMaxEntries = 2000;

struct Entry {
    std::string id;
    std::string name;
    std::string artists;   // the artist line ("A, B")
    std::string artist0;   // the first artist (half of the title + artist key)
    int durationMs = 0;    // 0 = unknown
    int64_t at = 0;        // unix seconds snoozed
    int64_t until = 0;     // unix seconds it ends
};

// The clock (unix seconds); tests set their own. Default: the system clock.
void setClock(std::function<int64_t()> clock);
int64_t now();

bool isSnoozed(const catalog::Track& t);
int64_t snoozedUntil(const catalog::Track& t);       // 0 = not snoozed (or expired)
// Whole days left, rounded up ("12 gün"): 1 for the last hours. 0 when over.
int daysLeft(int64_t until, int64_t nowUnix);
void snooze(const catalog::Track& t, int days = kDays);   // again on a snoozed song: a new 30 days
void unsnooze(const catalog::Track& t);                    // every entry that matches it
void remove(const Entry& e);                               // exactly this entry (Ayarlar' "Kaldır")
const std::vector<Entry>& entries();                       // the ones still running, the newest first
bool empty();
// Drops the entries whose time is up (saved, listeners told). Cheap when nothing expired; housekeeping calls it.
bool prune();
uint64_t revision();   // bumps on every change, also when an entry expires (lists re-read their rows)

void load();                                               // the store file (default paths::appData()/snoozed.json)
void setStoreFile(const std::filesystem::path& file);      // another file (drops the state, reads that one)
void switchStoreFile(const std::filesystem::path& file);   // another account: setStoreFile + the listeners
void onChanged(std::function<void()> fn);                  // after every change (UI thread); never unregistered

} // namespace st::app::snooze
