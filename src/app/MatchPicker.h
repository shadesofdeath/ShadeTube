#pragma once
// "Yanlış eşleşme mi?" (docs/DEVELOPMENT.md, "Match picker"): when a song plays from the wrong YouTube video, a dialog of
// the overlay family lists the matcher's candidates for it (the current match on top, then the best five) under a
// search field. Other words search YouTube (the backup source when YouTube can't be asked), a YouTube link gives that
// video; each row shows the thumbnail, title, channel, length and the score against the song. The pick is pinned for
// the track (youtube::MatchService::pin, or Player::useMatch while it plays). Opened from Now Playing's "Yanlış
// eşleşme?" and the track menu's "YouTube kaynağını değiştir".
#include "catalog/Models.h"

namespace st::youtube {
struct Match;
}

namespace st::app {

void showMatchPicker(const catalog::Track& t);
// What picking a video does (the dialog; SHADETUBE_OVERLAY_DEMO's usematch): pinned for the song (the playing one goes
// on at its position, a prepared next one is prepared again), a downloaded song downloaded again from it (it streams the
// new video meanwhile), a synced YouTube Music row moved to it.
void applyMatchPick(const catalog::Track& t, const youtube::Match& m);

} // namespace st::app
