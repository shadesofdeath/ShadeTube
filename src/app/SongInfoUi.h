#pragma once
// "Şarkı hakkında" in the UI (docs/DEVELOPMENT.md, "About the song"): a dialog of the overlay family next to
// "Krediler" - what the song is about (Genius' description) and the songs it relates to, by relation (samples, sampled
// in, interpolations, covers, remixes, live versions). Every related song plays: it is looked up in the active catalog
// (lyricsearch::findInCatalog); one the catalog doesn't have opens a search for it. Clear empty / failed states. The
// data comes from app/SongInfo.
#include "catalog/Models.h"
#include "lyrics/SongFacts.h"

#include <optional>
#include <string>

namespace st::ui {
struct MenuItem;
}

namespace st::app {

// "Şarkı hakkında" for a song's menu (one song; not for stations, podcast episodes or local files without an artist).
std::optional<ui::MenuItem> songInfoMenuItem(const catalog::Track& t);
// It can be asked: a song with a title and an artist (Now Playing's "Şarkı hakkında" link).
bool songInfoAvailable(const catalog::Track& t);
// Opens the dialog for `t`: the cached answer at once, else Genius / MusicBrainz are asked while it is open.
void showSongInfo(const catalog::Track& t);
// The group title of a relation ("Örneklediği şarkılar").
std::wstring songRelationLabel(lyrics::Relation r);

} // namespace st::app
