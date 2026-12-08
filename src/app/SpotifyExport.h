#pragma once
// Spotify's own data export as the user's library ("Spotify kitaplığını içe aktar…": the welcome screen, the title bar's
// catalog menu, Ayarlar › Katalog). Spotify's privacy page ("Download your data" › Account data) sends
// my_spotify_data.zip, whose "Spotify Account Data" folder holds:
//   YourLibrary.json     "tracks" (liked songs: artist, album, track, uri), "albums" (artist, album, uri), "artists"
//                        (name, uri); shows, episodes and bans are not read.
//   Playlist1.json, ...  "playlists": name, description, items with "track" (trackName, artistName, albumName,
//                        trackUri) or "localTrack" (uri "spotify:local:<artist>:<album>:<title>:<seconds>",
//                        URL-encoded) and "addedDate"; episodes and audiobooks are counted as skipped.
// The user picks that zip, the unpacked folder or the .json files themselves. Other files of the export (listening
// history, user data...) are skipped here (the listening history has its own import in İstatistikler).
//
// read() turns them into a Library (this file; standalone: core + nlohmann::json + app/HistoryImport's ZIP reader, so
// tests/spotifyexport compiles it). openImport() (app/SpotifyExportUi.cpp) asks for the files, shows what was found,
// matches every song in the active catalog behind a progress dialog (app/CatalogMatch) and adds them to the local
// library: liked songs to Beğenilen Şarkılar, each playlist as a local playlist (one with the same name gets only the
// songs it lacks, so importing the same export twice adds nothing twice), albums and artists the catalog has to the
// library. A song no catalog result fits is kept by its name (MatchService finds its video when it plays). Nothing is
// sent to Spotify: the export is a file on the user's disk.

#include "app/ServiceImport.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::spotify_export {

struct Playlist {
    std::string name;
    std::string description;
    std::vector<svc::Song> songs;   // in the list's order; serviceId = the spotify:track: URI ("" for a local file)
    int skipped = 0;                // podcast episodes, audiobooks and rows that name no song
};

struct Album {
    std::string title, artist, uri;
};

struct Artist {
    std::string name, uri;
};

struct Library {
    std::vector<svc::Song> liked;   // YourLibrary.json's "tracks", in its order
    std::vector<Playlist> playlists;
    std::vector<Album> albums;
    std::vector<Artist> artists;
    int documents = 0;      // library documents read (YourLibrary.json, PlaylistN.json)
    int otherFiles = 0;     // other .json files of the export, skipped
    bool empty() const { return liked.empty() && playlists.empty() && albums.empty() && artists.empty(); }
    int playlistSongs() const;
};

// One document of the export by its file name (any folder; "YourLibrary.json", "Playlist1.json"...), added to `into`.
// False when the name is none of them or the JSON doesn't look like one (nothing is added then).
bool parse(std::string_view fileName, std::string_view json, Library& into);
// "spotify:local:Daft+Punk:Discovery:One+More+Time:320" -> its song (title, artist, album, length); nullopt when the
// URI names no title.
std::optional<svc::Song> localSong(std::string_view uri);

// The picked files: a .zip (every entry), a .json, or a folder (the .json files in it and its subfolders). Throws
// std::runtime_error when a picked file can't be read (a damaged zip) or nothing in it is a library document.
Library read(const std::vector<std::filesystem::path>& files);

// Every distinct song of the export, liked ones first: one per Spotify URI (a local file: per title + artist).
// `liked[i]` / `playlists[p][i]` get the index of each row's song in the returned list.
std::vector<svc::Song> distinctSongs(const Library& lib, std::vector<size_t>& liked, std::vector<std::vector<size_t>>& playlists);

// False on Android: no file picker there yet (ui/Platform_android.cpp), so the import's buttons are not shown.
#ifdef __ANDROID__
inline constexpr bool kCanImport = false;
#else
inline constexpr bool kCanImport = true;
#endif

// UI thread (app/SpotifyExportUi.cpp): the file picker (posted: safe from a click handler), then importFiles().
void openImport();
// UI thread: reads `files` on a worker, shows what they hold and imports it when the user agrees (dev:
// SHADETUBE_OVERLAY_DEMO's spotifyimport=<path>).
void importFiles(std::vector<std::filesystem::path> files);

} // namespace st::app::spotify_export
