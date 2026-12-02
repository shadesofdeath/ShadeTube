#pragma once
// "Akıllı sırala": a list's songs in an order that flows (app/SmartOrder: keys that go together on the Camelot wheel,
// close tempos, an energy curve that starts calm, builds and eases out), shown before anything changes.
//
// The dialog shows the order now and the new one side by side, each song with its key and BPM (the key in the accent
// where it goes well with the song before), the count of such transitions in both orders, and the energy of both as two
// lines. Songs with neither a key nor a tempo go to the end in their order, and the dialog says so; "Analiz et"
// measures the songs whose key or tempo is missing now (app/Bpm::analyseNow): the files on this PC, and with the
// switch on the others' YouTube audio through the song cache (~4 MB a song, the total shown first). The preview
// follows as results land; closing the dialog stops that analysis (what was measured stays).
// "Uygula" hands the order to the list's owner (Target::apply), then a toast offers "Eski sıraya dön" (apply with the
// order the list had).
//
// Where: own playlists and the Spotify playlists the user may edit (app/CollectionPage, the "…" menu), the queue (the
// queue panel's header and row menu), and a rule list's sort (app/RuleLists SortKey::Flow: no dialog, it is a sort).
#include "catalog/Models.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace st::app::smartreorder {

struct Target {
    std::wstring title;                     // the list's name (under the dialog's title)
    std::vector<catalog::Track> tracks;     // its songs, in their order now
    std::optional<catalog::Track> anchor;   // the queue: the song playing before them (the first one should suit it)
    // Puts the list in the order tracks[order[0]], tracks[order[1]], ... and calls done(ok), at once or later. The
    // toast's "Eski sıraya dön" calls it again with 0, 1, 2, ... (the order it had).
    std::function<void(const std::vector<int>& order, std::function<void(bool ok)> done)> apply;
};

// Opens the dialog (nothing for fewer than 2 songs).
void open(Target target);

// The queue: the songs that follow the playing one from the list it plays (Player::context; the songs the user queued
// in front of them keep their places), after the playing song (or the last queued one). Applied through
// Player::reorderUpcoming, refused once the queue has changed.
bool queueAvailable();   // two such songs at least, and no Birlikte dinle session deciding over the queue
void openQueue();

} // namespace st::app::smartreorder
