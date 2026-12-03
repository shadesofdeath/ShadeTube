#pragma once
// Durable user-data files (settings, library, downloads, lists, stores...): a save survives a power cut, and a damaged
// file is never silently replaced.
//
// write(): the data goes to <file>.tmp, which is flushed to the disk (FlushFileBuffers) and closed - a failed write,
// flush or close fails the save and leaves the current file alone; then the current file becomes <file>.old and the
// .tmp takes its name, both renames write-through (MOVEFILE_WRITE_THROUGH). A power cut at any point leaves the new
// file, or the current one, or no file next to a complete .tmp and the previous generation in .old.
//
// read(): the file's content when `accept` takes it. A missing file falls back to a complete .tmp (a cut between the
// two renames), then to .old. A file that is there but unusable (truncated, zero-filled, not JSON...) is moved aside as
// <file>.corrupt (<file>.corrupt-2... when one exists) so the next save can never replace the only copy of what was
// there, and .old is loaded instead; a copy loaded from .tmp / .old is put back as the file. The incident is kept for
// the app to tell the user once (takeIncidents()). A file
// that is there but cannot be read (still locked by another program after a few tries), or a damaged one that cannot
// be moved aside, is never written over for the rest of the session.
//
// Any thread. Saves of one file are serialized; a file saved from several threads (a worker's save and the exit's)
// passes a ticket() taken when its data was made, and an older save never lands after a newer one.
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace st::safefile {

struct WriteOptions {
    bool keepOld = true;     // keep the replaced file as <file>.old (read()'s fallback)
    uint64_t ticket = 0;     // 0 = always written; else skipped (true) when a save with a newer ticket already landed
};
bool write(const std::filesystem::path& file, std::string_view data, const WriteOptions& options = {});
// Orders the saves of one file made on several threads: take it when the data is made, pass it to write().
uint64_t ticket();

enum class From { None, Main, Tmp, Old };

struct ReadResult {
    std::optional<std::string> data;   // the accepted content; nullopt = nothing usable (start empty / defaults)
    From from = From::None;
    bool damaged = false;              // the file was there but unusable (moved aside to keptAs, or protected)
    bool locked = false;               // the file was there but could not be read
    std::filesystem::path keptAs;      // where the damaged file went ("" = it stayed: never written over)
};
// `accept` = whether the content is usable (empty = anything is). It may run more than once (main, .tmp, .old).
ReadResult read(const std::filesystem::path& file, const std::function<bool(const std::string&)>& accept = {});

// JSON files: content that parses and passes `valid` (empty = an object). nullopt = nothing usable.
std::optional<nlohmann::json> readJson(const std::filesystem::path& file,
                                       const std::function<bool(const nlohmann::json&)>& valid = {});

// What read() found damaged since the last call (for the app's one-time notice).
struct Incident {
    std::filesystem::path file;
    std::filesystem::path keptAs;      // "" = it could not be moved aside (never written over this session)
    bool restored = false;             // an earlier copy (.old / .tmp) was loaded instead
};
std::vector<Incident> takeIncidents();

// Whether saves of `file` are refused this session (it could not be read, or damaged and not moved aside).
bool isProtected(const std::filesystem::path& file);

// <file><suffix> (".old", ".tmp", ".corrupt"...).
std::filesystem::path sibling(const std::filesystem::path& file, std::wstring_view suffix);

// Renames `from` over `to` (replacing it), on the disk before it returns: a file written next to its target swapped in.
// Windows: MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH); Linux: rename() and the folder's fsync. false: see lastError().
bool replace(const std::filesystem::path& from, const std::filesystem::path& to);
// Moves `from` to `to`, a name that is free, across volumes too. Windows: MoveFileExW(COPY_ALLOWED | WRITE_THROUGH);
// Linux: rename(), else (another file system) a copy that is flushed, then the original removed.
bool move(const std::filesystem::path& from, const std::filesystem::path& to);
// The system error of the last failed replace() / move() on this thread (GetLastError / errno), for logs.
unsigned long lastError();

} // namespace st::safefile
