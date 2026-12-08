#pragma once
// The download records and the user's download folders as downloads.json keeps them (app/Downloads), plus the file
// rules around them. Standalone (catalog + core + CatalogJson): the tests compile it directly.
#include "catalog/Models.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace st::app {

enum class DlState { Queued, Downloading, Done, Failed };

struct DownloadItem {
    catalog::Track track;
    DlState state = DlState::Queued;
    float progress = 0.f;        // 0..1 while Downloading
    std::string filePath;        // set when Done (UTF-8)
    std::string error;           // set when Failed
    int64_t sizeBytes = 0;
    int64_t addedAt = 0;
    int cutSegments = 0;         // SponsorBlock segments an older version cut out of its MP3 (0 = none / not trimmed)
    int64_t cutMs = 0;           // audio removed by those cuts, ms
    std::string videoId;         // the YouTube video the file was taken from ("" in older records)
    std::string sponsorKey;      // that video's SponsorBlock segments (SponsorBlock::categoriesKey, segmentsToJson), kept
    std::string sponsorJson;     // so playing the file skips them and keeps the lyrics in time, also offline
    bool synced = false;         // queued by the download sync (app/DownloadSync), not by the user; a manual download
                                 // or a folder add makes it the user's own (sync never deletes those)
};

struct Collection {
    std::string id;              // "col:<hex>"
    std::string name;
    std::vector<std::string> trackIds;   // ids of downloaded tracks in this collection
    int64_t createdAt = 0;
};

namespace dlrec {

struct Records {
    std::vector<DownloadItem> items;
    std::vector<Collection> collections;
};

// downloads.json. Done and failed records, and the user's own queued (or downloading) songs as "queued": a quit or a
// crash does not lose what they asked for. Sync downloads in the queue are not kept: the sync queues them again.
nlohmann::json toJson(const std::vector<DownloadItem>& items, const std::vector<Collection>& collections);
// Records as stored (files are not checked here). Unknown states and records without an id are dropped.
Records fromJson(const nlohmann::json& j);

// Whether a record other than `exceptId` uses the file at `path` (the same file name, compared as Windows does):
// two catalogs' copies of one song share a file, and removing one must not delete what the other plays.
bool fileShared(const std::vector<DownloadItem>& items, const std::string& path, const std::string& exceptId);
// The done record (other than `exceptId`) whose file is `path`, if any.
const DownloadItem* doneWithFile(const std::vector<DownloadItem>& items, const std::wstring& path, const std::string& exceptId);

// A stored path that names no file: 0.12 cut long names inside an emoji, so the name on the disk ends in half a
// surrogate pair, which the UTF-8 record holds as U+FFFD. Finds the file whose names read back as the record's
// (component by component). nullopt when the path is fine or nothing matches.
std::optional<std::filesystem::path> findLossyPath(const std::string& utf8Path);
// The same path with every component as the sanitizer would name it now (half pairs dropped, trailing spaces / dots
// trimmed): where a found lossy file is moved.
std::filesystem::path cleanedPath(const std::filesystem::path& actual);

} // namespace dlrec
} // namespace st::app
