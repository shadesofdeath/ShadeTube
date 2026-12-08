#pragma once
// YouTube Music radio + endless playback + the kara liste's player wiring (app/Radio.cpp). The public entry points
// radioAvailable() / startRadio() / initPlaybackFeatures() are declared in AppContext.h.
//
// Radio (only while YouTube Music is the open catalog: radioAvailable()): ytm::radio(seed) (YouTube Music's automix
// queue, up to 100 songs) -> kara liste filtered -> replaces the queue (context "ytmradio:<seed>", "<name> radyosu").
// Song, album, artist and playlist seeds have radios. Starting the radio of the song that is playing keeps it playing
// and replaces only what comes after it. A result is dropped when the user started another queue (or switched the
// open catalog) while it loaded.
// Endless playback (Settings::endlessPlayback): when a track starts with at most one playable item after it and
// repeat is off (Player::onQueueLow), the radio of the current YouTube Music song (else the last YouTube Music song of
// the queue) is appended — only tracks not in the queue yet and not blocked. One fetch at a time; each seed is tried
// once per queue (Player::queueGeneration) and at most kEndlessSeedsPerQueue seeds, so a radio that brings nothing
// new never loops. The result is re-checked against the setting, repeat and the open catalog before it is appended.
#include <string>

namespace st::app {

// The radio seed for a catalog id: the id itself when it is a YouTube video ("yt:<id>": YouTube Music's song radio)
// or a YouTube Music album / artist / playlist ("ytm:*"), else "" — MusicBrainz ids, old "spotify:*" ids, "local:"
// files, Liked Songs. Callers hide their radio entry for "". The radio is YouTube Music's automix queue (ytm::radio;
// context "ytmradio:<seed>"); it needs no account.
std::string radioSeed(const std::string& id);

// Endless playback: checks now whether the queue needs more (e.g. right after the setting was turned on). Only the
// player's own queue-low hook (fromPlayer) may resume a queue that has already ended.
void endlessCheck(bool fromPlayer = false);

} // namespace st::app
