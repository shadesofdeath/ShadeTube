#pragma once
// The rule lists' cached collections: the track lists of the saved open-catalog albums (MusicBrainz / YouTube Music),
// for app/RuleLists' "albums" source (the app doesn't hold their track lists itself). Local likes and local playlists
// are in library.json already and are not cached here.
//
// Fetched only while some rule list draws from the saved albums (setWanted), one album at a time on a Low priority
// worker, 1.5 s apart; a failed album waits 15 minutes. An album is fetched again after 7 days. Track lists live in
// <app data>\rule-sources\<hash>.json (one cover per track, no row uids), the index in rule-sources.json. In memory
// only the index is held: the rule lists read a list when it changed. Entries an older version cached from Spotify
// (Liked Songs, playlists, "spotify:album:" albums) are dropped with their lists when the index is read.
//
// UI thread only (readTracks runs on workers).
#include "app/RuleLists.h"
#include "core/Async.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace st::app::rulesrc {

struct Collection {
    std::string id;                 // the album id
    rules::Source kind = rules::Source::Albums;
    std::string name;
    int year = 0;                   // albums: the release year (0 = unknown)
    std::filesystem::path file;     // its track list; empty = not fetched yet
    int64_t fetchedAt = 0;          // unix seconds
    int count = 0;                  // tracks in the file
};

void init();                         // from the rule lists' init: hooks (housekeeping, exit)
void setWanted(uint32_t sources);    // rules::Source bits some list draws from (only Albums is cached; 0 = nothing)
// The collections that apply now, fetched ones only.
std::vector<Collection> collections();
bool busy();                         // a fetch is under way or due
// Worker: a cached track list.
std::vector<catalog::Track> readTracks(const std::filesystem::path& file);
// A collection was fetched / dropped. Dies with `owner`.
void subscribe(Lifetime::Ref owner, std::function<void()> fn);

} // namespace st::app::rulesrc
