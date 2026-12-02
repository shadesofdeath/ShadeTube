#pragma once
// Kulaklık düzeltmesi (Ayarlar > Ses): headphone correction profiles from the AutoEq project
// (https://github.com/jaakkopasanen/AutoEq, MIT; the measurements are credited to their sources in the UI and in
// THIRD_PARTY_NOTICES.md) or from a ParametricEQ.txt / Equalizer APO file, one per output device. The engine applies the
// profile of the device it plays on (audio/ParametricEq, AudioEngine::setDeviceEq) and switches with the device.
//
// The AutoEq data is fetched on demand only: results/INDEX.md (~0.9 MB, ~8800 entries, refreshed weekly; a stale copy is
// used when GitHub can't be reached) when the search dialog opens, and one "<model> ParametricEQ.txt" when a profile is
// picked. Both are cached under paths::cacheDir()/autoeq. Nothing is sent but the file requests themselves.
//
// The profiles live in %LOCALAPPDATA%\ShadeTube\autoeq.json (UI thread; a damaged file is kept as autoeq.json.bad).
// Standalone (core + audio only) so tests compile it directly.
#include "audio/ParametricEq.h"

#include <YoutubeExplode/Http/HttpClient.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::autoeq {

// ---- the AutoEq index -----------------------------------------------------------------------------------------------

// One line of results/INDEX.md: "- [Model](./source/rig form/Model) by source[ on rig]". The same model appears once per
// measurement source, in AutoEq's order of preference (oratory1990 first, then crinacle, ...).
struct Entry {
    std::string model;    // "Sennheiser HD 600"
    std::string source;   // "oratory1990"; with several targets from one source, the target follows in parentheses
    std::string rig;      // the measurement rig ("GRAS 43AG-7"), "" when the index names none
    std::string form;     // "over-ear" / "in-ear" / "earbud" ("" when unknown)
    std::string path;     // "oratory1990/over-ear/Sennheiser%20HD%20600" as the index has it (percent-encoded)
};
std::vector<Entry> parseIndex(std::string_view markdown);

// Entries whose model name has every word of the query (case / accent folded), best first: names that start with the
// query, then names with a word that starts with it, then the rest; index order within (so a model's sources stay
// together, the preferred first). At most `limit`.
std::vector<size_t> search(const std::vector<Entry>& index, std::string_view query, size_t limit = 300);

std::string indexUrl();
std::string profileUrl(const Entry& e);   // ".../results/<path>/<model>%20ParametricEQ.txt"
std::string pageUrl(const Entry& e);      // the entry's page on GitHub (credits)
std::string describeSource(const Entry& e);   // "oratory1990" / "crinacle · GRAS 43AG-7"

// Network (worker threads; throw std::runtime_error with a short reason, OperationCanceledException on `ct`).
// The parsed index: cached copy when fresh (< 7 days), else downloaded (falling back to the stale copy).
std::shared_ptr<const std::vector<Entry>> loadIndex(const YoutubeExplode::CancellationToken& ct);
// The entry's profile (cached per entry once downloaded).
audio::PeqProfile fetchProfile(const Entry& e, const YoutubeExplode::CancellationToken& ct);

// ---- profiles per output device -------------------------------------------------------------------------------------

struct DeviceProfile {
    std::wstring deviceId;      // the WASAPI endpoint id
    std::string deviceName;     // its name when the profile was set (shown while it's not connected)
    std::string name;           // "Sennheiser HD 600", or the imported file's name
    std::string source;         // AutoEq: the source ("oratory1990" / "crinacle · GRAS 43AG-7"); a file: ""
    std::string path;           // AutoEq: the index path (credits link); a file: ""
    audio::PeqProfile profile;  // profile.enabled = applied
    bool fromFile() const { return path.empty(); }
};

void load();                                            // the store file (default paths::appData()/autoeq.json); once
void setStoreFile(const std::filesystem::path& file);   // tests: another file (drops the state, loads that file)
const std::vector<DeviceProfile>& profiles();
const DeviceProfile* profileFor(std::wstring_view deviceId);
void setProfile(DeviceProfile p);                       // replaces the device's profile
void setEnabled(std::wstring_view deviceId, bool on);
void removeProfile(std::wstring_view deviceId);
// What the engine gets (AudioEngine::setDeviceEq): the enabled profiles by device id.
std::map<std::wstring, audio::PeqProfile> engineProfiles();
uint64_t revision();
void onChanged(std::function<void()> fn);   // after every change (UI thread); never unregistered

} // namespace st::app::autoeq
