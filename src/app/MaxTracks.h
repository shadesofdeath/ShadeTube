#pragma once
// What is known about songs' Maksimum versions (YouTube Premium's 256 kbps audio, itag 141 / 774): track lists mark the
// songs that have one with a "MAX" badge (app/Components TrackTable) beside the explicit mark. It is only known once a
// song's manifest was asked with the YouTube Music sign-in (Maksimum chosen, youtube/PremiumSession): a song that
// played in Maksimum, or one the user had checked ("Maksimum'u kontrol et", app/MaxCheck). Lists never ask by
// themselves.
//
// A Premium stream belongs to a video, not to a song: each entry keeps the YouTube video that has it, and the badge is
// shown only while the song is matched to that video (a song re-matched to a lyric video or a re-upload loses it). An
// entry from before videos were kept (file v2) has none: it is shown, and a check asks it again.
//
// A song without one is remembered too, for kNoneDays: a check skips it until then (YouTube may add one later). A play
// in Maksimum that finds none turns a MAX entry into such a "none".
// Kept in <appData>/max-tracks.json (the newest kMax of each kind), saved on a debounce and at exit (core/SafeFile).
// UI thread only. Standalone (core only) so tests compile it directly.
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace st::app::maxtracks {

inline constexpr size_t kMax = 20000;
inline constexpr int64_t kNoneDays = 30;

// Reads the store (once, UI thread, at startup). `file` empty = <appData>/max-tracks.json.
void load(std::filesystem::path file = {});
// The song has a Maksimum version on `videoId` (it played with a Premium stream, or a check found one). Empty ids are
// ignored.
void note(const std::string& trackId, const std::string& videoId);
// None was found (at unix time `now`), on the song's video and its other candidates: skipped by checks for kNoneDays;
// a MAX entry of the song is dropped.
void noteNone(const std::string& trackId, int64_t now);
// The badge: the song has a Maksimum version on `videoId` (the video it is matched to now; "" = not known, any entry).
bool has(const std::string& trackId, const std::string& videoId = {});
// For a check: true / false while known (a "none" only for kNoneDays after `now`; an entry without its video counts as
// not checked), nullopt = not checked.
std::optional<bool> known(const std::string& trackId, int64_t now);
size_t count();       // songs with a Maksimum version
// Bumped on every change: rows re-read their badge when it moved.
uint64_t revision();
// Writes the store when it changed since the last save (housekeeping, exit).
void save();

} // namespace st::app::maxtracks
