#pragma once
// The tempo (BPM) of songs known on this PC: what the files' own tags say (ID3 TBPM, MP4 tmpo, Vorbis BPM) and what
// ShadeTube's analysis (audio/Tempo) measured on audio it already has (local files, downloads, the song cache). Kept in
// %LOCALAPPDATA%\ShadeTube\bpm.json, per PC (a song's tempo is the same for every account). The app side (app/Bpm)
// fills it on a background worker and answers the track tables, the rule lists and Now Playing.
//
// Keys, like the app's other per-track data: the track ids an entry belongs to (a local file's "local:<hash>", a
// download's catalog id, the catalog ids a cached stream played for and its video as "yt:<videoId>") and the song's
// identity (folded title + first artist, as ListenStats::keysFor), so the same song from another source shows the same
// tempo. A tag beats an analysis for the same id; otherwise the newer entry wins. An analysis that found no steady beat
// is kept too (bpm 0), so the file is not analysed again until it changes (`stamp`).
//
// bpm.json: {"v":1,"e":[{"b":128.0,"s":"t"|"a","c":0.62,"t":<unix>,"f":"<stamp hex>","i":[ids],"k":"<key>"}]}
//
// The musical key and the energy travel with the tempo (the same analysis decodes the audio once, audio/Key): "y" the
// key as the TKEY tag writes it ("Am", "" = looked at, no key found), "ys" its source ("t" a tag: ID3 TKEY, Vorbis
// INITIALKEY / KEY, MP4 initialkey; "a" the analysis), "yc" its confidence, "n" the energy (0..1). An entry without
// "y" was not looked at for its key (bpm.json of 0.12: those songs are analysed again for it). A tag's key beats the
// analysis' for the same id; a tempo tag holds its ids, the key and energy of a later analysis land on its entry.
//
// Standalone: core + nlohmann (tests compile it directly). Not thread-safe (the UI thread owns the app's store).
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::app::bpm {

enum class Source : uint8_t { Tag, Analysis };
enum class KeyFrom : uint8_t { None, Tag, Analysis };   // None: not looked at for its key

struct Entry {
    float bpm = 0;                   // 0 = analysed, no steady beat
    Source source = Source::Analysis;
    float confidence = 0;            // the analysis' (0..1); tags: 1
    int64_t at = 0;                  // unix seconds
    uint64_t stamp = 0;              // the file's size and last write time mixed (0 = unknown): another one = changed
    std::vector<std::string> ids;
    std::wstring key;                // "" = none
    // The musical key (audio/KeyNotation: 0..23, -1 = none) and the energy (audio/Key: 0..1, -1 = unknown).
    int musicalKey = -1;
    KeyFrom keyFrom = KeyFrom::None;
    float keyConfidence = 0;
    float energy = -1;
};

// What is known of a song's music (Store::music): each field from the first entry that has it.
struct Music {
    float bpm = 0;                   // 0 = unknown
    int key = -1;                    // -1 = unknown
    float keyConfidence = 0;
    float energy = -1;
    bool keyLooked = false;          // an entry was looked at for its key (also when none was found)
};

class Store {
public:
    // Records `e`; its ids and key move to it from older entries (except where an older tag holds them against an
    // analysis). False when nothing changed (the same values for the same keys).
    bool put(Entry e);
    const Entry* byId(const std::string& id) const;
    const Entry* byKey(const std::wstring& key) const;
    // A track's tempo: by its id, its video ("yt:<videoId>"), then its song key. 0 = unknown (or no beat).
    float of(const std::string& id, const std::string& videoId, const std::wstring& key) const;
    // The tempo, key and energy by the same lookup order.
    Music music(const std::string& id, const std::string& videoId, const std::wstring& key) const;
    // An entry for this id exists and was made from the file with this stamp (0 = any): nothing to do for it.
    bool current(const std::string& id, uint64_t stamp) const;
    // ... and it was looked at for its key too.
    bool keyCurrent(const std::string& id, uint64_t stamp) const;
    // A key (and energy, -1 = keep) for the entries of these ids, e.g. the analysis of a file whose tempo came from its
    // tag. A tag's key is kept against an analysis'. False when nothing changed.
    bool putKey(const std::vector<std::string>& ids, int musicalKey, KeyFrom from, float confidence, float energy);
    // Forgets the analysed values (tags stay): everything is analysed again.
    void clearAnalysis();
    // Forgets what is known for these ids (a tag removed: the file is looked at again).
    bool forget(const std::vector<std::string>& ids);
    // Forgets only the key of these ids' entries (a key tag removed: looked at again for it).
    bool forgetKey(const std::vector<std::string>& ids);
    // The file these ids play from was rewritten with the same audio (the tag editor): their entries take its new
    // stamp and stay current.
    bool restamp(const std::vector<std::string>& ids, uint64_t stamp);

    size_t size() const { return byId_.size(); }   // ids with an entry
    size_t known() const;                           // ids with a tempo
    size_t known(Source from) const;                // ... from tags / from the analysis
    size_t knownKeys() const;                       // ids with a key
    uint64_t revision() const { return rev_; }      // bumped by every change

    nlohmann::json toJson() const;
    static Store fromJson(const nlohmann::json& j);
    static Store load(const std::filesystem::path& file);    // missing / broken file = empty
    // core/SafeFile: flushed tmp + rename, the previous file kept as .old; `ticket` (safefile::ticket()) keeps a
    // worker's older save from landing over a newer one.
    static bool save(const nlohmann::json& j, const std::filesystem::path& file, uint64_t ticket = 0);

private:
    void reindex();
    std::vector<Entry> entries_;
    std::unordered_map<std::string, uint32_t> byId_;
    std::unordered_map<std::wstring, uint32_t> byKey_;
    uint64_t rev_ = 0;
};

// A file's stamp from its size and last write time (FILETIME ticks).
uint64_t stampOf(int64_t size, uint64_t mtime);
// "128" for a column / a fact ("" when unknown).
std::wstring label(float bpm);
// "8A" (camelot) or "A min" ("" when unknown).
std::wstring keyLabel(int musicalKey, bool camelot);

} // namespace st::app::bpm
