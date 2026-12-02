#pragma once
// ListenBrainz LB Radio (https://troi.readthedocs.io/en/latest/lb_radio.html) for the radio builder (app/Stations).
//
// Two ways to the same kind of list:
//  - explore(): /1/explore/lb-radio?prompt=…&mode=… builds the station on the server from a troi prompt
//    ("artist:(Daft Punk) tag:(house)::or"). Since 2026 ListenBrainz answers it only with a user token (401 otherwise),
//    so it is used only when the user connected ListenBrainz (Ayarlar > Bağlantılar).
//  - The public building blocks LB Radio itself is made of (no token): artistRadio() (/1/lb-radio/artist/<mbid>: the
//    artist's and similar artists' recordings in a popularity range) and tagRadio() (/1/lb-radio/tags: recordings
//    tagged with any / all of the tags), named by recordingMetadata() (/1/metadata/recording: title, artists, length,
//    ISRCs, release, year, cover).
// Modes follow troi: easy = popular songs of the closest artists, hard = deep cuts further out.
//
// Parsing is pure (tests feed captured answers); the network calls block (worker threads) and go through mb::net
// (ListenBrainz rate limits, the disk cache).
#include "catalog/Models.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace st::mb::lbradio {

using CT = YoutubeExplode::CancellationToken;
using json = nlohmann::json;

enum class Mode { Easy, Medium, Hard };
const char* modeName(Mode m);                 // "easy" / "medium" / "hard"
// The "Tanıdık ↔ Keşif" knob (0 = familiar .. 1 = discovery) -> the mode: < 0.34 easy, < 0.67 medium, else hard.
Mode modeFor(double discovery);
// The recordings' popularity range of a mode (percent, as /1/lb-radio/* take it): easy 60-100, medium 30-80, hard 0-50.
struct PopRange {
    int begin = 0, end = 100;
};
PopRange popularity(Mode m);

struct Recording {
    std::string mbid;                       // recording MBID
    std::string title;
    std::vector<catalog::ArtistRef> artists;   // id = artist MBID
    int durationMs = 0;
    int year = 0;                           // first release year (0 = unknown)
    std::string releaseGroupMbid, releaseName;
    std::vector<catalog::Image> images;     // Cover Art Archive
    std::vector<std::string> isrcs;
    int64_t listens = 0;                    // artist radio: total listen count
    bool named() const { return !title.empty() && !artists.empty(); }
};

// ---- Prompts --------------------------------------------------------------------------------------------------------
struct PromptTerm {
    enum class Kind { Artist, Tag } kind = Kind::Artist;
    std::string value;   // an artist name or MBID; a tag
};
// troi prompt syntax: one "artist:(…)" per artist, the tags as one "tag:(a,b)::or" term. Characters troi reserves in a
// value (parentheses, ':' and ',') are dropped; empty values are skipped. "" when nothing is left.
std::string prompt(const std::vector<PromptTerm>& terms);

// ---- Parsing (pure) -------------------------------------------------------------------------------------------------
// A JSPF playlist (an LB Radio answer {"payload": {"jspf": {"playlist": …}}}, or {"playlist": …} / the playlist itself):
// its tracks, named from the JSPF (title, creator, duration, the MusicBrainz extension's artists and cover). Tracks
// without a recording MBID are skipped; "identifier" may be a string or a list.
std::vector<Recording> parseJspf(const json& root);
// /1/lb-radio/tags: [{"recording_mbid", "percent", "tag_count", "source"}] -> recordings known by MBID only, distinct.
std::vector<Recording> parseTagRecordings(const json& root);
// /1/lb-radio/artist/<mbid>: {"<artist mbid>": [{"recording_mbid", "similar_artist_mbid", "similar_artist_name",
// "total_listen_count"}]} -> recordings with that artist, distinct, the artists taking turns (one of each, then the
// next of each...), each artist's recordings in the answer's order.
std::vector<Recording> parseArtistRadio(const json& root);
// /1/metadata/recording?inc=artist+release: names the recordings it knows (title, artists, length, ISRCs, release,
// year, cover); the others stay as they were. Tolerates missing parts.
void applyMetadata(std::vector<Recording>& recordings, const json& root);
// A MusicBrainz-catalog track (id = recording MBID, album = release group with its cover).
catalog::Track toTrack(const Recording& r);

// ---- Network (blocking, worker threads) -----------------------------------------------------------------------------
// Throws mb::ApiError (401 without a valid token), transport exceptions and OperationCanceledException.
std::vector<Recording> explore(const std::string& prompt, Mode mode, const std::string& token, const CT& ct);
std::vector<Recording> artistRadio(const std::string& artistMbid, Mode mode, int maxSimilarArtists, int perArtist,
                                   bool fresh, const CT& ct);
// `all`: recordings tagged with every tag (troi's "and"), else with any of them.
std::vector<Recording> tagRadio(const std::vector<std::string>& tags, Mode mode, bool all, int count, bool fresh,
                                const CT& ct);
// Names the recordings without a title (and, `years`, those without a year: an explore answer has none), up to 50 per
// request; the ones LB doesn't know stay as they were.
void recordingMetadata(std::vector<Recording>& recordings, bool years, const CT& ct);

} // namespace st::mb::lbradio
