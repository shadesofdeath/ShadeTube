#pragma once
// "Şarkı hakkında" per track (docs/DEVELOPMENT.md, "About the song"): the chain that finds what a song is about and the
// songs it relates to - Genius (lyrics/SongFacts: its description and song relationships), then MusicBrainz' recording
// and work relationships when Genius names no related song (samples, remixes, covers) - and the per-track cache
// (memory, then cache\songinfo\<key>.json). Nothing runs on its own: the dialog asks while it is open.
// Standalone (lyrics, musicbrainz, catalog, core): tests compile it directly; the UI is app/SongInfoUi.
#include "catalog/Models.h"
#include "lyrics/SongFacts.h"
#include "musicbrainz/MusicBrainz.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace st::app::songinfo {

using CT = YoutubeExplode::CancellationToken;

// One source's answer: its facts (empty: it knows nothing of the song), or nullopt when it failed (asked again).
using Provider = std::function<std::optional<lyrics::SongFacts>(const CT&)>;

struct Request {
    std::string cacheKey;     // the track id (else folded "title|artist")
    Provider genius;          // unset = not asked
    Provider musicbrainz;
};

// Worker thread. The cached answer, else Genius, then MusicBrainz when Genius named no related song (its relations
// join Genius' description). The merged answer is cached; an empty one only when every provider answered. nullopt =
// not cached and nobody answered. Throws only when `ct` is cancelled.
std::optional<lyrics::SongFacts> fetch(const Request& r, const CT& ct = {});
std::optional<lyrics::SongFacts> cached(const std::string& key);

// The real chain for a track: Genius by title and artists; MusicBrainz by the recording (an MBID) or by name and length.
Request requestFor(const catalog::Track& t);
// The cache key of a track ("" = it can't be asked: no title).
std::string keyOf(const catalog::Track& t);

// How long an answer is kept on disk.
inline constexpr int64_t kFoundTtlSec = 30 * 24 * 3600;
inline constexpr int64_t kNoneTtlSec = 3 * 24 * 3600;
inline constexpr size_t kMemoryEntries = 32;

// The cache file's JSON (tests): {"v":1, "at", "source", "title", "artist", "url", "description", "relations":
// {"samples": [[title, artist, mainArtist, image, year, url]...], ...}}. fromJson: nullopt for a broken / other-version /
// expired entry (`now` in unix seconds).
std::string toJson(const lyrics::SongFacts& f, int64_t now);
std::optional<lyrics::SongFacts> fromJson(const std::string& text, int64_t now);
// MusicBrainz' relations as facts (source "musicbrainz"; samples / sampled in / remixes / covers, each at most
// lyrics::kMaxPerRelation).
lyrics::SongFacts fromMusicBrainz(const mb::SongRelations& r);
void setCacheDir(std::filesystem::path dir);   // tests (default paths::cacheDir() / "songinfo")
void clearMemory();

} // namespace st::app::songinfo
