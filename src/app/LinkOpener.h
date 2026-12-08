#pragma once
// Opening pasted links (app/Links): the search box (Enter or the hint row) and Ctrl+V outside a text field. UI thread.
//   MusicBrainz / YouTube Music album, artist     -> that page
//   MusicBrainz recording                         -> plays in its album (from that song) and shows the album; alone
//                                                     when the album can't be loaded
//   YouTube playlist                              -> its page (YouTube Music catalog), else imported as a local list
//   Deezer / Apple Music / TIDAL link             -> imported / matched in the open catalog (app/PlaylistTransfer)
//   YouTube video                                 -> plays as a single song pinned to exactly that video (never
//                                                     re-matched), titled from the video ("Artist - Title")
//   shadetube://jam/ invite                       -> joins the "Birlikte dinle" session (app/Together)
//   Spotify link (any kind)                       -> a toast: Spotify's catalog is not asked, so none opens
//   Unsupported                                   -> a toast; nothing is searched
#include "app/Links.h"

#include <string>

namespace st::app {

// What the hint row names the link ("Spotify albümü", "YouTube videosu"...). "" for Kind::None.
std::wstring linkLabel(const links::Link& link);
// What opening it does ("Albümü aç", "Şarkıyı çal", "Videoyu şarkı olarak çal"...). "" when it doesn't open (linkOpens()).
std::wstring linkAction(const links::Link& link);
// Icon for the hint row ("spotify-link", "youtube-source", "link").
const char* linkIcon(const links::Link& link);
// True when openLink() does something with it (false: None, Unsupported, and every Spotify link).
bool linkOpens(const links::Link& link);

// Opens `link` (see above). False only for Kind::None: the caller searches for the text instead.
bool openLink(const links::Link& link);
// Ctrl+V outside a text field: opens the link on the clipboard. False when the clipboard holds no link at all.
bool openClipboardLink();

} // namespace st::app
