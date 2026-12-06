#pragma once
// Yerel dosyalar: the user's own music folders (Settings::localFolders), played like any other song.
//
// local::scan() walks the folders recursively on worker threads (never the UI thread), reads the tags of new or
// changed files through the Windows property system (System.Title, Music.Artist, Music.AlbumArtist,
// Music.AlbumTitle, Music.TrackNumber, Music.DiscNumber, Media.Duration, Media.Year, Music.Genre; the file name "Artist - Title"
// is the fallback) and copies embedded cover art (System.ThumbnailStream: ID3 APIC / MP4 covr / FLAC PICTURE /
// WM/Picture) once into a cover folder; files without one use the folder's picture (pickFolderArt). Linux reads the
// tags with audio/TagWriter's reader (MP3 / FLAC / MP4) and the Ogg reader, the duration and the other formats through
// FFmpeg's demuxer. The index
// (%LOCALAPPDATA%\ShadeTube\local-library.json: path, size, mtime + tags) lets a rescan skip unchanged files.
// The user's files are only read here; the tag editor (app/TagEditor, audio/TagWriter) writes them when the user
// edits their tags, and hands the re-read entries back through LocalLibrary::updateEntries().
//
// A folder that can't be listed (unplugged drive, offline share, access denied) is not "empty": its indexed tracks
// are carried over unchanged and no cover is pruned, so they come back as soon as it is reachable again. Only a
// folder that is really gone from a reachable volume drops its tracks.
//
// Tracks get the id "local:<FNV-1a 64 of the full path, lower-cased on Windows>" (stable across rescans); artist and album
// ids stay empty, so no Spotify / MusicBrainz action ever sees them. Covers are "file:///" catalog images
// (gfx::ImageCache reads them in place). Paths longer than MAX_PATH are opened with the "\\?\" prefix.
//
// LocalLibrary is the UI-thread side: the snapshot the page and the player's localFileResolvers read, scan
// scheduling, progress and change notifications. The local:: functions only need core + catalog, so
// tests/localfiles compiles this file directly.
#include "catalog/Models.h"
#include "core/Async.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::app {

namespace local {

inline constexpr size_t kMaxFiles = 50'000;                  // per scan over all folders; the rest is skipped (logged)
inline constexpr int64_t kMaxFileBytes = int64_t{1} << 30;   // local playback reads the whole file into memory

struct Entry {
    std::wstring path;                   // full path (never "\\?\"-prefixed: ids and the index use it as is)
    int64_t size = 0;
    uint64_t mtime = 0;                  // last write time (FILETIME ticks)
    std::string title;                   // tag, else from the file name
    std::vector<std::string> artists;
    std::string albumArtist, album;
    int discNumber = 0;                  // 0 = untagged (sorts with disc 1)
    int trackNumber = 0;
    int year = 0;
    int durationMs = 0;                  // 0 = unknown (the player learns it from the decoder)
    bool tagged = false;                 // the title came from the file's tags
    std::wstring cover;                  // image file, "" = none
    bool embeddedCover = false;          // `cover` is our extracted copy (else the user's own folder image)
    std::vector<std::string> genres;     // the genre tag (ID3 TCON / MP4 / WMA: Music.Genre; Vorbis GENRE), split
    bool genresRead = true;              // false: an index row from before genres were read (the next scan reads it)
};

struct ScanStats {
    int files = 0;            // audio files in the result
    int reused = 0;           // unchanged since the previous index (not re-read)
    int read = 0;             // new or changed: tags read
    int failed = 0;           // unreadable, skipped
    int removed = 0;          // in the previous index, gone now
    int carried = 0;          // kept from the previous index because their folder couldn't be listed
    int onlineOnly = 0;       // cloud placeholders (OneDrive "online-only"): skipped, never downloaded by a scan
    bool capped = false;      // stopped at maxFiles
    bool incomplete = false;  // some folder couldn't be listed (its entries were carried over)
    bool cancelled = false;   // the result is partial: don't use it
    std::vector<std::wstring> missingRoots;   // listed folders that couldn't be reached at all
};

// Cancels a running scan: the flag, plus the scan's threads, so file I/O stuck on a stalled network share is
// interrupted (CancelSynchronousIo) instead of holding the app's exit.
class ScanCancel {
public:
    ScanCancel() = default;
    ScanCancel(const ScanCancel&) = delete;
    ScanCancel& operator=(const ScanCancel&) = delete;

    bool requested() const { return flag_.load(std::memory_order_relaxed); }
    void request();   // any thread

    // Registers the calling thread for its lifetime (scan() does it for its own threads).
    class ThreadScope {
    public:
        explicit ThreadScope(ScanCancel* cancel);
        ~ThreadScope();
        ThreadScope(const ThreadScope&) = delete;
        ThreadScope& operator=(const ThreadScope&) = delete;

    private:
        ScanCancel* cancel_;
        void* thread_ = nullptr;   // HANDLE
    };

private:
    std::atomic<bool> flag_{false};
    std::mutex mutex_;
    std::vector<void*> threads_;
};

struct ScanOptions {
    std::vector<std::wstring> folders;
    std::filesystem::path coverDir;                       // extracted covers go here ("" = no covers)
    size_t maxFiles = kMaxFiles;
    int readThreads = 3;                                  // tag readers for the new / changed files
    std::function<void(int done, int total)> progress;    // any worker thread; total = files to read
    std::shared_ptr<ScanCancel> cancel;                   // requested: scan() returns early, stats.cancelled
};

// What local-library.json stores next to the files.
struct IndexMeta {
    int64_t scannedAt = 0;                   // unix seconds of the scan that wrote it
    std::vector<std::wstring> folders;       // the folders that scan covered
    bool capped = false;                     // it stopped at kMaxFiles
};

// Extensions scanned (lower case, with the dot): the formats Media Foundation decodes on Windows 10/11.
const std::vector<std::wstring>& audioExtensions();
bool isAudioFile(const std::wstring& path);
std::string trackIdFor(const std::wstring& path);   // "local:0123456789abcdef"
std::string fileUrl(const std::wstring& path);      // "file:///C:/Music/a%20b.jpg" (what gfx::ImageCache loads)
// The path for Win32 file APIs: "\\?\" (or "\\?\UNC\") prefixed when it is too long for the plain form.
std::wstring openablePath(const std::wstring& path);

// Folder art: which file of a folder is its cover, "" = none. `files`: the folder's files (no folders); "." names
// (hidden on Linux, macOS "._" forks) never count, a `hidden` one (Windows' hidden / system attribute: Windows Media
// Player hides its Folder.jpg and AlbumArt_*) only by its name. Names first, case ignored: cover, folder, front,
// album, portada, caratula / carátula, AlbumArt* (AlbumArt_{GUID}_Large before the _Small / AlbumArtSmall ones); each
// as .jpg, .jpeg, .png, .webp, .bmp, in that order. No name matches: the folder's only visible picture, if one.
struct FolderFile {
    std::wstring name;
    bool hidden = false;
};
std::wstring pickFolderArt(const std::vector<FolderFile>& files);

// Tags + embedded cover of one file into `e` (path/size/mtime already set). COM must be initialized on the calling
// thread. Returns false when the file can't be opened at all (or `cancel` was requested meanwhile).
bool readFile(Entry& e, const std::filesystem::path& coverDir, const ScanCancel* cancel = nullptr);
// readFile() plus what a scan adds: the file's current size and mtime, and the folder's picture when the file has
// no picture of its own. After a tag edit this is exactly the entry the next incremental rescan would keep.
bool refreshEntry(Entry& e, const std::filesystem::path& coverDir);
// Blocking (worker thread): walks the folders, keeps `previous` entries whose size + mtime still match and reads
// the rest. Result sorted by artist, album, disc, track number, title (sortLibrary).
std::vector<Entry> scan(const ScanOptions& o, const std::vector<Entry>& previous, ScanStats* stats = nullptr);
void sortLibrary(std::vector<Entry>& entries);
catalog::Track toTrack(const Entry& e);

// ---- Folders view ------------------------------------------------------------------------------------------------
// The listed folders as trees of the folders that hold tracks (directly or below).
struct FolderNode {
    std::wstring name;          // the folder's own name (a drive root: "D:\")
    std::wstring path;          // full path, spelled like the entries / Settings::localFolders
    int parent = -1;            // -1 = a listed folder
    std::vector<int> children;  // natural name order ("2" before "10")
    std::vector<int> tracks;    // entries directly inside (indices into the entries), natural file name order
    int total = 0;              // tracks here and below
    int64_t totalMs = 0;
    int cover = -1;             // the first track (in tree order) with a cover, -1 = none
};
struct FolderTree {
    uint64_t generation = 0;    // LocalLibrary::generation() it was built for
    std::vector<FolderNode> nodes;
    std::vector<int> roots;     // the listed folders that hold tracks, in Settings order
    std::unordered_map<std::wstring, int> index;   // lower-cased path -> node
    int find(const std::wstring& path) const;      // -1 = no such folder (or it holds no tracks)
    // The tracks of a folder and everything below it, in tree order (its own first, then each subfolder's).
    std::vector<int> subtree(int node) const;
};
// Pure (no disk access). Entries outside every root are left out; nested roots take their own entries.
FolderTree buildFolderTree(const std::vector<Entry>& entries, const std::vector<std::wstring>& roots);

std::vector<Entry> loadIndex(const std::filesystem::path& file, IndexMeta* meta = nullptr);
bool saveIndex(const std::filesystem::path& file, const std::vector<Entry>& entries, const IndexMeta& meta);   // tmp + rename
// Deletes extracted covers that no entry references any more. Returns the number removed.
int pruneCovers(const std::filesystem::path& coverDir, const std::vector<Entry>& entries);

// Path for Settings::localFolders: absolute, normalized, no trailing separator (except a drive root); "" when it
// can't be stored (e.g. a name with an unpaired UTF-16 surrogate, which the UTF-8 settings / index can't hold).
std::wstring normalizeFolder(const std::wstring& path);
// `path` equals or lies inside `folder` (both normalized; case-insensitive on Windows, exact on Linux).
bool isUnder(const std::wstring& path, const std::wstring& folder);
// A scan of `parent` reaches the folder `child`: it lies inside `parent` and no folder on the way is one the walk
// skips (junction / symlink, hidden, system, "." prefixed). Touches the disk (attributes of each level).
bool walkedFrom(const std::wstring& parent, const std::wstring& child);

#ifndef _WIN32
// Linux (stat(2), links followed): a regular file's size and last write time as Entry keeps them (FILETIME ticks);
// false when it is missing or not a regular file. isDirectory: the path is a folder.
bool fileInfo(const std::wstring& path, int64_t& size, uint64_t& mtime);
bool isDirectory(const std::wstring& path);

// The mount points of an fstab file, each with whether a mounts file (the /proc/self/mounts format) lists it. A folder
// on one that isn't mounted is unreachable: its drive is unplugged or its share offline, and the mount folder left
// behind lists fine but empty (no error to go by, as there is on Windows). scan() reads the system's once per scan.
class FstabMounts {
public:
    explicit FstabMounts(const char* fstab = "/etc/fstab", const char* mounts = "/proc/self/mounts");
    // `dir` is on a mount point of the fstab that isn't mounted (the deepest one holding it decides).
    bool offline(const std::wstring& dir) const;

private:
    struct Point {
        std::string dir;
        bool mounted;
    };
    std::vector<Point> points_;   // deepest first; "/" and "none" / "swap" entries left out
};
#endif

} // namespace local

// ---------------------------------------------------------------------------------------------------
// UI thread only.
class LocalLibrary {
public:
    static LocalLibrary& get();

    void start();     // loads the index on a worker (tracks show at once); an incremental rescan follows a few s later
    void tick();      // housekeeping: runs that startup rescan when due
    void rescan();    // incremental, background; while one runs, one more is queued
    void cancel();    // app exit: stops a running scan (a partial result is never applied or saved)

    bool loaded() const { return loaded_; }
    bool scanning() const { return scanning_; }
    int scanDone() const { return scanDone_; }
    int scanTotal() const { return scanTotal_; }   // files to read in the running scan (0 = still walking the folders)
    int64_t lastScanAt() const { return lastScanAt_; }   // unix seconds, 0 = never
    const local::ScanStats& lastStats() const { return stats_; }   // of the last finished scan (empty before it)
    bool capped() const { return stats_.capped || (!scanned_ && indexCapped_); }   // the library stops at kMaxFiles
    // The folder was covered by a finished scan (this run, or the one that wrote the index).
    bool scannedFolder(const std::wstring& folder) const;
    // The last scan couldn't reach this listed folder (its tracks are the ones indexed before).
    bool folderUnavailable(const std::wstring& folder) const;

    const std::vector<catalog::Track>& tracks() const { return tracks_; }
    const std::vector<local::Entry>& entries() const { return *entries_; }   // parallel to tracks() (same order)
    // The same entries, shared: a worker may read them while the library moves on (they are never modified in place).
    std::shared_ptr<const std::vector<local::Entry>> sharedEntries() const { return entries_; }
    int64_t totalMs() const { return totalMs_; }
    uint64_t generation() const { return generation_; }   // bumps whenever tracks() changes
    // The file of a "local:" id, ready for Win32 file APIs (see local::openablePath); "" when unknown.
    std::wstring pathFor(const std::string& trackId) const;
    const local::Entry* entry(const std::string& trackId) const;   // nullptr when unknown (valid until the next change)
    int countUnder(const std::wstring& folder) const;      // tracks inside a (normalized) folder
    static std::filesystem::path coverFolder();           // extracted covers (cache\local-covers)

    // Yerel dosyalar › Klasörler: the folder tree of tracks(), built on a worker once per generation. nullptr while it
    // is being built; subscribers are notified when it is ready.
    std::shared_ptr<const local::FolderTree> folderTree();
    bool folderTreeReady() const { return tree_ && tree_->generation == generation_; }

    // Tag edits (app/TagEditor): entries re-read after their files were rewritten (local::refreshEntry) replace the
    // ones with the same path, without a rescan; the library re-sorts, saves its index (on a worker) and notifies.
    // Paths it doesn't hold are ignored. A scan that ran meanwhile (it may have read the old tags) gets a follow-up.
    void updateEntries(std::vector<local::Entry> fresh);

    // Settings::localFolders. Both save the settings and rescan. addFolder: false when the folder is already
    // scanned (itself, or it is walked from a listed folder); listed folders the new one walks into are dropped.
    // removeFolder cancels a running scan (it may still be reading that folder).
    bool addFolder(const std::wstring& path);
    void removeFolder(const std::wstring& path);

    // Change notifications (tracks, scan state / progress). Subscriptions die with their Lifetime.
    void subscribe(Lifetime::Ref owner, std::function<void()> fn) { listeners_.emplace_back(std::move(owner), std::move(fn)); }

    struct Snapshot;   // built on a worker: entries + tracks + id -> path

private:
    LocalLibrary() = default;
    void notify();
    void apply(std::shared_ptr<Snapshot> s);
    void startScan();
    void saveIndexSoon();

    std::shared_ptr<const std::vector<local::Entry>> entries_ = std::make_shared<std::vector<local::Entry>>();
    std::vector<catalog::Track> tracks_;
    // track id -> index in entries_ / tracks_ (the file is entries_[i].path: no second copy of every path)
    std::unordered_map<std::string, size_t> positions_;
    std::shared_ptr<const local::FolderTree> tree_;
    uint64_t treeBuilding_ = 0;    // generation + 1 of the tree being built (0 = none)
    bool editedDuringScan_ = false;
    bool saving_ = false, saveAgain_ = false;
    int64_t totalMs_ = 0;
    uint64_t generation_ = 0;
    bool loaded_ = false;
    bool started_ = false;
    bool scanning_ = false;
    bool scanned_ = false;         // a scan finished in this run (stats_ is valid)
    bool rescanQueued_ = false;
    int64_t startupScanDue_ = 0;   // GetTickCount64 ms, 0 = done / not scheduled
    int scanDone_ = 0, scanTotal_ = 0;
    int64_t lastScanAt_ = 0;
    bool indexCapped_ = false;
    std::vector<std::wstring> scannedFolders_;
    local::ScanStats stats_;
    std::shared_ptr<local::ScanCancel> cancel_;
    Lifetime life_;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners_;
};

} // namespace st::app
