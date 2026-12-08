#pragma once
// The catalog "source" seam: an open catalog, MusicBrainz or YouTube Music (Settings::openCatalog, picked on the
// connect screen or in Ayarlar). Pages call these dispatchers on a worker thread. Detail lookups route by id — a "ytm:*"
// id to YouTube Music, an MBID to MusicBrainz — so mixed histories keep working whichever catalog is active. Ids from
// the Spotify catalog ("spotify:*", from versions before 0.18 or a Spotify data export) have no catalog to ask: they
// still play (matched by title and artist) and link to open.spotify.com.
#include "catalog/Models.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <string>

namespace st::app::source {

using CT = YoutubeExplode::CancellationToken;

enum class Catalog { MusicBrainz, YouTubeMusic };

// UI-thread helpers.
Catalog active();              // the open catalog
bool ytmMode();                // YouTube Music is the open catalog
std::wstring sourceLabel();    // titlebar tag: "AÇIK KATALOG · MUSICBRAINZ" / "· YOUTUBE MUSIC"
std::wstring catalogName();    // the open catalog's name: "MusicBrainz" / "YouTube Music"
// Settings::openCatalog changed (or was read at startup): mirrors it for the worker-thread dispatchers. A switch
// reopens the current page against the new catalog.
void applyOpenCatalog(bool reopen = false);

// Worker-thread dispatchers (the open catalog: the mirror applyOpenCatalog() keeps).
catalog::SearchResults search(const std::string& query, int limit, const CT& ct = {});
// Search as you type (the command palette): the same, except that YouTube Music asks one request instead of five.
catalog::SearchResults quickSearch(const std::string& query, int limit, const CT& ct = {});
// Whether the open catalog is YouTube Music, for worker threads (the mirror applyOpenCatalog() keeps).
bool ytmCatalog();
catalog::Album album(const std::string& id, const CT& ct = {});
catalog::ArtistPage artistPage(const std::string& id, const CT& ct = {});
// The whole of one part of an artist's discography when artistPage gave only its first releases (its *Total > 0);
// empty for a source whose lists are already complete.
std::vector<catalog::Album> artistReleases(const std::string& artistId, catalog::ReleaseGroup group, const CT& ct = {});

// True for an id from the Spotify catalog (a "spotify:" URI): no catalog answers for it.
bool isSpotifyId(const std::string& id);
// True for a YouTube Music collection ("ytm:album:", "ytm:artist:", "ytm:playlist:").
bool isYtmId(const std::string& id);
// The web link of an album / artist / playlist id ("" when it has none: local lists) and its "copy" menu label.
std::wstring webLink(const std::string& kind, const std::string& id, const std::string& albumPlaylist = {});
std::wstring copyLinkLabel(const std::string& id);

} // namespace st::app::source
