#pragma once
// "Maksimum'u kontrol et": the user asks which songs of a list have a Maksimum version (YouTube Premium's 256 kbps
// audio), so the lists' MAX badge (app/MaxTracks) is there before the songs ever played. Offered while Maksimum is
// chosen and its YouTube Music session is in use (youtube/PremiumSession): a list header's menu (the whole list,
// fetched like an export) and the track menu (the selected songs).
//
// One song at a time on a worker, paced by the signed-in requests it took (kRequestPaceMs each: a song is its match's
// manifest plus up to 2 candidates' in MatchService::preferPremium): MatchService::premiumAvailable() matches it like a play (the
// anonymous YouTube Music search; the match is kept) and asks its manifest with the session (no audio is fetched, and
// it adds nothing to the account's history). Songs already known are skipped (a "none" for MaxTracks::kNoneDays).
// Toasts at the start, every kToastEvery songs and at the end; the same menu entry stops it. A rate limit (HTTP 429)
// stops it at once. One check at a time; leaving Maksimum or signing out stops it too. UI thread only.
//
// A check survives a restart: the songs still to check are kept in <appData>/max-check.json (written at the start,
// every kSaveEvery songs and at exit; removed when the check ends or is stopped), and resume() picks it up a few
// seconds after startup once Maksimum's session is in use.
#include "app/PlaylistTransfer.h"
#include "catalog/Models.h"
#include "ui/Popups.h"

#include <optional>
#include <string>
#include <vector>

namespace st::app::maxcheck {

inline constexpr int kRequestPaceMs = 2000;   // per signed-in player request, at least one per song
inline constexpr size_t kToastEvery = 25;
inline constexpr size_t kSaveEvery = 10;

bool available();   // Maksimum chosen and its session in use
bool running();
void cancel();
// The running check (the player bar's quality menu shows it): songs done, of how many, with a Maksimum version.
struct Progress {
    size_t done = 0, total = 0, found = 0;
};
std::optional<Progress> progress();
// "Maksimum kontrolünü durdur (n / m)" for the running check.
ui::MenuItem stopMenuItem();
// Checks the songs of `tracks` not known yet (no local files, episodes or stations).
void start(std::vector<catalog::Track> tracks);
// A list header's entry: "Maksimum'u kontrol et" (the whole list), or the running check's stop; nullopt when a check
// cannot run.
std::optional<ui::MenuItem> listMenuItem(transfer::What what, const std::string& id, const std::string& name);
// The track menu's entry for the selected songs (same rules).
std::optional<ui::MenuItem> tracksMenuItem(const std::vector<catalog::Track>& tracks);
// Startup: continues a check the last run left (nothing when there is none or Maksimum's session is not in use: the
// file waits for a later start). persist(): keeps the running check's rest (exit).
void resume();
void persist();

} // namespace st::app::maxcheck
