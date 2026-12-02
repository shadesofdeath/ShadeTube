#pragma once
// The tempo (BPM) of songs in the app: app/BpmStore holds what is known (bpm.json), audio/Tempo measures it. This is
// the app side: the background worker, the lookups for the track tables / rule lists / Now Playing, the settings rows
// and the tag editor's hand-over. The musical key and the energy (audio/Key) ride along: the same decode measures
// them, a key tag (ID3 TKEY, Vorbis INITIALKEY / KEY, MP4 initialkey) is read with the tempo tag, and a file whose
// tempo is known but whose key was never looked at (bpm.json of 0.12, a tempo tag without a key tag) is analysed again
// for it. Akıllı sırala (app/SmartReorder) asks for songs on demand: analyseNow().
//
// Sources, in order: a BPM tag in the file (ID3 TBPM, MP4 tmpo, Vorbis BPM; read for local files and downloads), else
// ShadeTube's own analysis of audio the app already has: local files, downloads and the song cache (player/AudioCache).
// No catalog offers a tempo without an API key ShadeTube doesn't have, so nothing is asked on the network.
//
// The worker (UI-thread scheduling, one job at a time on a Low priority worker): tags are read in batches of up to 25
// files every few seconds; an analysis decodes 70 s of one song (mono, 11 kHz) at below-normal thread priority and the
// next one waits at least kAnalysisGapMs, so at most ~5 songs a minute; nothing starts while the player is opening a
// song, in the first minute after the start, or with Settings::bpmAnalysis off (tags are still read: no audio is
// decoded). A file is looked at again only when it changed (size / last write time). Results are saved on a worker
// (at most every 30 s) and announced through subscribe(); nothing is shown while it works (Ayarlar › Yerel müzik
// has the counts).
//
// UI thread only (snapshot() is for workers).
#include "app/BpmStore.h"
#include "catalog/Models.h"
#include "core/Async.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace st::ui {
class Column;
}

namespace st::app::bpm {

inline constexpr int64_t kAnalysisGapMs = 12'000;   // between two analyses (decode + estimate of one song)

void init();   // initFeatures(): loads bpm.json on a worker, then the worker starts its rounds

// A track's tempo (its id, its video, then its song identity); 0 = unknown. Answers are remembered until the store
// changes (a sort of 5 000 rows folds each title once).
float of(const catalog::Track& t);
// The same for a song identity already folded (app/RuleLists keys).
float of(const catalog::Track& t, const std::wstring& key);
// The tempo, key and energy of a track by the same lookups (remembered like of()).
Music music(const catalog::Track& t);
Music music(const catalog::Track& t, const std::wstring& key);
// Settings::keyNotation: "8A" (Camelot, the default) or "A min".
bool camelot();
std::wstring keyText(int musicalKey);   // "" when unknown
// A copy of the store for workers (shared; renewed after changes).
std::shared_ptr<const Store> snapshot();
uint64_t revision();
bool loaded();   // bpm.json has been read
// The store changed (results landed, a tag was written). Coalesced; dies with `owner`.
void subscribe(Lifetime::Ref owner, std::function<void()> fn);
// Announces a change by hand (Settings::keyNotation changed: the cells show the key the other way).
void notifyChanged();

// The tag editor wrote a tempo (0 = removed) into the file these ids play from (`stamp`: the file after the write).
void noteTag(const std::vector<std::string>& ids, const std::wstring& key, int bpm, uint64_t stamp);
// ... a musical key (audio/KeyNotation index; -1 = removed: the file is looked at again for it).
void noteKey(const std::vector<std::string>& ids, int musicalKey);
// ... other tags (same audio: the tag writer checks it): what is known stays current under the file's new stamp.
void noteRewrite(const std::vector<std::string>& ids, uint64_t stamp);

struct Status {
    size_t known = 0;        // ids with a tempo
    size_t keys = 0;         // ids with a key
    size_t fromTags = 0, fromAnalysis = 0;
    size_t waiting = 0;      // files not looked at yet (as of the last round)
    bool running = false;    // a job is under way
};
Status status();

// Ayarlar › Yerel müzik: the "Tempo analizi" toggle and the counts.
void buildSettingsRows(ui::Column* c, std::function<void()> rebuild);

// ---- on demand ("Analiz et" in Akıllı sırala) ------------------------------------------------------------------------
// The songs are analysed now, ahead of the background rounds and also with Settings::bpmAnalysis off (the user asked):
// a file on this PC (local file, a file dropped on the window, download, the song cache) at once, one after another;
// with `fetch`, any other song's YouTube audio is downloaded into the song cache first (as playing it would; a temporary file when the cache is off),
// one at a time, kFetchGapMs apart, waiting while the player opens a song, and backing off after a failure (YouTube
// refusing requests: 15 s, 30 s, 60 s...; kMaxFetchFailures in a row end the fetching). A new request joins a running
// one. Progress is announced through subscribe().
inline constexpr int64_t kFetchGapMs = 3'000;
inline constexpr int kMaxFetchFailures = 4;
inline constexpr int64_t kFetchBytesEstimate = 4ll << 20;   // "~4 MB per song" (a 4 min song at ~130 kbit/s)

// Per track: its audio is on this PC (analysable without the network). One pass over the sources for the whole list.
std::vector<bool> onThisPc(const std::vector<catalog::Track>& tracks);
// A song whose audio could be fetched (not a local file, a podcast episode or a radio station).
bool fetchable(const catalog::Track& t);
void analyseNow(const std::vector<catalog::Track>& tracks, bool fetch);
void cancelNow();
struct NowProgress {
    int total = 0, done = 0;     // songs asked for / finished (analysed, failed or skipped)
    int failed = 0;              // could not be fetched or decoded
    int fetched = 0;             // downloaded for it
    int64_t bytes = 0;           // ... their size
    bool running = false;
    bool gaveUp = false;         // YouTube kept refusing: the rest were not fetched
};
NowProgress nowProgress();

} // namespace st::app::bpm
