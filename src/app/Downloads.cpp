#include "app/Downloads.h"

#include "app/AppContext.h"
#include "app/Bpm.h"
#include "app/InternetRadio.h"
#include "app/LyricsService.h"
#include "app/SponsorBlock.h"
#include "audio/Downloader.h"
#include "audio/KeyNotation.h"
#include "catalog/TrackKind.h"
#include "core/FileName.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "lyrics/Lyrics.h"
#include "player/AudioCache.h"
#include "ui/Window.h"
#include "youtube/MatchService.h"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <random>
#include <unordered_map>

namespace st::app {

using json = nlohmann::json;
using namespace catalog;

namespace {
std::filesystem::path downloadsFile() { return paths::appData() / L"downloads.json"; }

constexpr size_t kNameChars = 80;   // per path part (artist, album, title)

// SponsorBlock segments of the matched video to cut out of the MP3 (worker thread; blocking, k-anonymity
// hash-prefix lookup only). Never throws: a failed lookup just means an untrimmed download, unless the song cache kept
// the video's segments (a song played before, downloaded offline).
std::vector<std::pair<int64_t, int64_t>> sponsorCuts(const youtube::Match& m, const player::AudioCache* cache) {
    std::vector<std::pair<int64_t, int64_t>> cuts;
    if (m.videoId.empty()) return cuts;
    const auto categories = SponsorBlock::defaultCategories();
    std::vector<SponsorBlock::Segment> raw;
    try {
        raw = SponsorBlock::fetchSegments(m.videoId, categories, /*hashPrefix=*/true);
    } catch (const std::exception& e) {
        const auto stored = cache ? cache->sponsor(m.videoId, SponsorBlock::categoriesKey(categories)) : std::nullopt;
        if (!stored) {
            ST_LOG_WARN("downloads", "sponsorblock lookup failed, downloading untrimmed: {}", e.what());
            return cuts;
        }
        ST_LOG_WARN("downloads", "sponsorblock lookup failed ({}): using the segments the song cache kept", e.what());
        raw = SponsorBlock::segmentsFromJson(*stored);
    } catch (...) {
        ST_LOG_WARN("downloads", "sponsorblock lookup failed, downloading untrimmed");
        return cuts;
    }
    for (const auto& seg : SponsorBlock::normalize(std::move(raw), int64_t{m.durationSec} * 1000)) cuts.emplace_back(seg.startMs, seg.endMs);
    ST_LOG_INFO("downloads", "sponsorblock: {} segment(s) to cut from {}", cuts.size(), m.videoId);
    return cuts;
}

// The song cache's copy of the stream this download would fetch (the track's known video in the format the download's
// stream choice picks), so the download needs no stream request. Worker thread.
struct CachedSource {
    youtube::Resolved resolved;
    std::wstring path;
};
std::optional<CachedSource> cachedForDownload(youtube::MatchService& matcher, player::AudioCache* cache, const Track& t, bool mp3,
                                              bool lowQ) {
    if (!cache) return std::nullopt;
    if (matcher.keptMatchStale(t)) return std::nullopt;   // not the remix it names: resolve() looks again
    std::optional<youtube::Match> m = matcher.cachedMatch(t.id);
    if (!m && !t.videoId.empty()) {
        m.emplace();
        m->videoId = t.videoId;
        m->title = t.name;
        m->score = 100;
        m->manual = true;
    }
    if (!m) return std::nullopt;
    auto hit = cache->find(m->videoId, player::AudioCache::profile(/*allowWebm=*/mp3, lowQ), {});
    if (!hit || (!mp3 && hit->song.mimeType != "audio/mp4")) return std::nullopt;
    ST_LOG_INFO("downloads", "\"{}\" converted from the song cache ({})", t.name, hit->song.key);
    return CachedSource{{*m, hit->song.stream()}, std::move(hit->path)};
}
} // namespace

std::wstring downloadTargetPath(const Track& t, bool mp3) {
    const auto& s = Settings::get();
    std::filesystem::path base = s.downloadsDir.empty() ? paths::downloadsDir() : std::filesystem::path(toWide(s.downloadsDir));
    const std::wstring artist = sanitizeFileName(t.artists.empty() ? std::string_view("Bilinmeyen Sanatçı") : t.artists[0].name, kNameChars);
    const std::wstring title = sanitizeFileName(t.name.empty() ? t.id : t.name, kNameChars);
    std::filesystem::path dir = base / artist;
    if (!t.album.name.empty()) dir /= sanitizeFileName(t.album.name, kNameChars);
    return (dir / (title + (mp3 ? L".mp3" : L".m4a"))).wstring();
}

std::wstring cutSummary(int segments, int64_t ms) {
    if (segments <= 0) return {};
    // At least "1 sn": a segment that only grazed the end of the audio still removed something.
    const int64_t sec = std::max<int64_t>(1, (ms + 500) / 1000);
    std::wstring dur;
    if (sec < 60) dur = i18n::format(tr(L"{} sn"), sec);
    else if (sec % 60 == 0) dur = i18n::format(tr(L"{} dk"), sec / 60);
    else dur = i18n::format(tr(L"{} dk {} sn"), {std::to_wstring(sec / 60), std::to_wstring(sec % 60)});
    // "2 bölüm kesildi (1 dk 5 sn)": the count, then the total length removed.
    return i18n::plural(L"{} bölüm kesildi ({})", segments, {i18n::number(segments), dur});
}

// ===================================================================================================

void DownloadManager::notify() {
    std::erase_if(listeners_, [](const auto& l) { return l.first.expired(); });
    auto snapshot = listeners_;
    for (auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
}

void DownloadManager::touch() {
    dirty_ = true;
    notify();
}

DownloadItem* DownloadManager::find(const std::string& id) {
    for (auto& it : items_)
        if (it.track.id == id) return &it;
    return nullptr;
}
const DownloadItem* DownloadManager::find(const std::string& id) const {
    for (const auto& it : items_)
        if (it.track.id == id) return &it;
    return nullptr;
}
const DownloadItem* DownloadManager::item(const std::string& id) const { return find(id); }

bool DownloadManager::isDownloaded(const std::string& id) const {
    const auto* it = find(id);
    return it && it->state == DlState::Done;
}
bool DownloadManager::isActive(const std::string& id) const {
    const auto* it = find(id);
    return it && (it->state == DlState::Queued || it->state == DlState::Downloading);
}
int DownloadManager::activeCount() const {
    return static_cast<int>(std::count_if(items_.begin(), items_.end(),
                                          [](const DownloadItem& i) { return i.state == DlState::Queued || i.state == DlState::Downloading; }));
}
int64_t DownloadManager::totalBytes() const {
    int64_t n = 0;
    for (const auto& i : items_)
        if (i.state == DlState::Done) n += i.sizeBytes;
    return n;
}

void DownloadManager::enqueue(const Track& t, const std::string& collectionId) {
    // A live radio station has nothing to download; a podcast episode downloads as-is on the Podcastler pages.
    if (t.id.empty() || radio::isStationId(t.id) || catalog::isPodcastId(t.id)) return;
    if (auto* it = find(t.id)) {
        it->synced = false;   // the user asked for it: their own download from now on
        if (it->state == DlState::Failed) {
            it->state = DlState::Queued;   // retry
            it->error.clear();
        }
    } else {
        DownloadItem d;
        d.track = t;
        d.state = DlState::Queued;
        d.addedAt = nowUnix();
        items_.insert(items_.begin(), std::move(d));
    }
    if (!collectionId.empty()) addToCollection(collectionId, t.id);
    touch();
    startNext();
}

void DownloadManager::enqueue(const std::vector<Track>& tracks, const std::string& collectionId) {
    for (const auto& t : tracks) enqueue(t, collectionId);
}

void DownloadManager::enqueueSynced(const std::vector<Track>& tracks) {
    // Index once: a synced Liked Songs list can queue thousands of tracks.
    std::unordered_map<std::string, size_t> index;
    index.reserve(items_.size() + tracks.size());
    for (size_t i = 0; i < items_.size(); ++i) index.emplace(items_[i].track.id, i);
    bool changed = false;
    for (const auto& t : tracks) {
        if (t.id.empty() || radio::isStationId(t.id)) continue;
        if (const auto found = index.find(t.id); found != index.end()) {
            auto* it = &items_[found->second];
            if (it->state != DlState::Failed) continue;   // queued, downloading or done: nothing to do
            it->state = DlState::Queued;                  // retry (keeps its origin)
            it->error.clear();
            it->progress = 0;
        } else {
            DownloadItem d;
            d.track = t;
            d.state = DlState::Queued;
            d.addedAt = nowUnix();
            d.synced = true;
            items_.push_back(std::move(d));   // after the user's own downloads (startNext takes the first queued)
            index.emplace(t.id, items_.size() - 1);
        }
        changed = true;
    }
    if (!changed) return;
    touch();
    startNext();
}

void DownloadManager::keepAsManual(const std::vector<std::string>& ids) {
    bool changed = false;
    for (const auto& id : ids)
        if (auto* it = find(id); it && it->synced) {
            it->synced = false;
            changed = true;
        }
    if (changed) touch();
}

void DownloadManager::cancel(const std::string& id) {
    if (id == activeId_) {
        if (cancelFlag_) cancelFlag_->store(true);
        if (cts_) cts_->cancel();
    }
    // Queued (not active) → just drop it.
    if (auto* it = find(id); it && it->state == DlState::Queued) {
        std::erase_if(items_, [&](const DownloadItem& d) { return d.track.id == id; });
        touch();
    }
}

void DownloadManager::remove(const std::string& id) {
    if (id == activeId_) {
        if (cancelFlag_) cancelFlag_->store(true);
        if (cts_) cts_->cancel();
    }
    // The file goes with its last record: another catalog's copy of the song may play the same file.
    if (const auto* it = find(id); it && !it->filePath.empty() && !dlrec::fileShared(items_, it->filePath, id)) {
        std::error_code ec;
        std::filesystem::remove(toWide(it->filePath), ec);
    }
    std::erase_if(items_, [&](const DownloadItem& d) { return d.track.id == id; });
    for (auto& c : collections_) std::erase(c.trackIds, id);
    touch();
}

void DownloadManager::redownload(const std::string& id) {
    auto* it = find(id);
    if (!it) return;
    if (it->state == DlState::Downloading) {   // it may have resolved the old video: start over when it has stopped
        restart_.insert(id);
        if (id == activeId_) {
            if (cancelFlag_) cancelFlag_->store(true);
            if (cts_) cts_->cancel();
        }
        return;
    }
    if (it->state != DlState::Done) return;   // queued: its turn resolves the new pick; failed: as it was
    ST_LOG_INFO("downloads", "\"{}\": its YouTube source changed; downloading it again", it->track.name);
    if (!it->filePath.empty() && !dlrec::fileShared(items_, it->filePath, id)) {
        std::error_code ec;
        std::filesystem::remove(toWide(it->filePath), ec);
    }
    it->state = DlState::Queued;
    it->filePath.clear();
    it->sizeBytes = 0;
    it->progress = 0;
    it->cutSegments = 0;
    it->cutMs = 0;
    it->error.clear();
    fresh_.insert(id);
    touch();
}

void DownloadManager::shutdown() {
    quitting_ = true;
    if (cancelFlag_) cancelFlag_->store(true);
    if (cts_) cts_->cancel();
    if (!activeId_.empty()) ST_LOG_INFO("downloads", "exit: the active download stops (queued again at the next start)");
}

void DownloadManager::startNext() {
    if (quitting_ || !activeId_.empty()) return;   // one at a time
    auto* matcher = ctx().matcher;
    if (!matcher) return;
    const int kbps = Settings::get().downloadMp3Kbps;
    const bool mp3 = kbps > 0;
    DownloadItem* job = nullptr;
    bool shared = false;
    const bool syncOk = !syncAllowed || syncAllowed();   // sync downloads wait while sync is paused / on a metered net
    for (auto& it : items_) {
        if (it.state != DlState::Queued || (!syncOk && it.synced)) continue;
        // Another catalog's copy of the song already downloaded its file (the same Artist \ Album \ Title): this
        // record takes that file instead of downloading it again over the one the other plays.
        const std::wstring target = downloadTargetPath(it.track, mp3);
        if (const auto* other = fresh_.contains(it.track.id) ? nullptr : dlrec::doneWithFile(items_, target, it.track.id)) {
            std::error_code ec;
            if (std::filesystem::exists(target, ec)) {
                ST_LOG_INFO("downloads", "\"{}\" shares the file of {}", it.track.name, other->track.id);
                it.state = DlState::Done;
                it.filePath = other->filePath;
                it.sizeBytes = other->sizeBytes;
                it.cutSegments = other->cutSegments;
                it.cutMs = other->cutMs;
                it.progress = 1.f;
                it.error.clear();
                shared = true;
                continue;
            }
        }
        job = &it;
        break;
    }
    if (shared) dirty_ = true;
    if (!job) {
        if (shared) touch();
        return;
    }

    activeId_ = job->track.id;
    job->state = DlState::Downloading;
    job->progress = 0;
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    cts_ = std::make_shared<YoutubeExplode::CancellationTokenSource>();
    notify();

    const Track track = job->track;
    const std::string trackId = track.id;
    auto* cache = ctx().audioCache;
    const bool trim = mp3 && Settings::get().sponsorBlockEnabled;   // passthrough can't be cut (no re-encode)
    const bool lowQ = Settings::get().quality == AudioQuality::Normal;
    const std::wstring target = downloadTargetPath(track, mp3);
    auto cancel = cancelFlag_;
    const auto ct = cts_->token();
    const auto lyricsQuery = downloadLyricsQuery(track);   // nullopt: lyrics in downloads are off
    const int musicalKey = bpm::music(track).key;           // into TKEY when known (app/Bpm)
    const std::string keyTag = musicalKey >= 0 ? audio::key::name(musicalKey) : std::string();

    struct Out {
        audio::DownloadStatus status = audio::DownloadStatus::NetworkError;
        std::wstring path;
        int64_t size = 0;
        std::string error;
        int cutSegments = 0;
        int64_t cutMs = 0;
    };

    async(
        Priority::Low, life_.ref(),
        // `matcher` and `cache` belong to App: at exit shutdown() cancels this (the flag stops the transcode, the token
        // the requests) and App waits for the pool before it frees them.
        [matcher, cache, track, kbps, mp3, trim, lowQ, target, cancel, ct, trackId, lyricsQuery, keyTag]() -> Out {
            Out o;
            o.path = target;
            try {
                std::error_code ec;
                std::filesystem::create_directories(std::filesystem::path(target).parent_path(), ec);
                // A song the song cache holds in the format this download would pick is converted from that file (no
                // stream request, also offline). Passthrough keeps only an MP4 as .m4a.
                const auto cached = cachedForDownload(*matcher, cache, track, mp3, lowQ);
                const auto resolved = cached ? cached->resolved : matcher->resolve(track, /*allowWebm=*/mp3, lowQ, ct);

                audio::DownloadRequest req;
                req.url = resolved.stream.url;
                if (cached) req.localPath = cached->path;
                req.mimeType = resolved.stream.mimeType;
                req.contentLength = resolved.stream.contentLength;
                req.outPath = target;
                req.mp3Kbps = kbps;
                // YouTube's loudness (vs. -14 LUFS) as a ReplayGain 2 track gain (to -18 LUFS).
                if (resolved.stream.loudnessDb) req.replayGainDb = static_cast<float>(-4.0 - *resolved.stream.loudnessDb);
                if (trim && !cancel->load()) req.cutMs = sponsorCuts(resolved.match, cache);
                req.title = track.name;
                req.artist = track.artistLine();
                req.album = track.album.name;
                req.year = track.album.name.empty() ? std::string{} : std::string{};
                req.key = keyTag;
                if (const auto* img = cancel->load() ? nullptr : pickImage(track.album.images, 300)) {
                    try {
                        const auto resp = http::get(img->url, {}, ct);
                        if (resp.isSuccessStatusCode() && !resp.body.empty())
                            req.coverJpeg.assign(resp.body.begin(), resp.body.end());
                    } catch (...) {
                    }
                }
                // Lyrics: into the MP3's tag (USLT / SYLT) and, once the file exists, a synced .lrc next to it.
                const auto lyr = cancel->load() ? std::nullopt : addDownloadLyrics(req, lyricsQuery);
                auto progressCb = [trackId](float f) {
                    Dispatcher::post([trackId, f] {
                        auto& dm = ctx().downloads;
                        // find + update without exposing internals: use public path
                        dm.reportProgress(trackId, f);
                    });
                };
                audio::DownloadStats stats;
                o.status = audio::downloadTrack(req, progressCb, *cancel, &stats);
                if (o.status == audio::DownloadStatus::Ok) {
                    std::error_code ec2;
                    o.size = static_cast<int64_t>(std::filesystem::file_size(target, ec2));
                    o.cutSegments = stats.segmentsCut;
                    o.cutMs = stats.cutMs;
                    if (lyr) writeLyricsSidecar(target, *lyr, track);
                    // The download plays from now on (Player::localFileFor): the song is never kept twice.
                    if (cache) cache->removeVideo(resolved.match.videoId);
                }
            } catch (const std::exception& e) {
                o.status = audio::DownloadStatus::NetworkError;
                o.error = e.what();
            }
            return o;
        },
        [this, trackId, cancel](Result<Out> r) {
            if (quitting_) return;   // stopped by the exit: stays queued
            activeId_.clear();
            cancelFlag_.reset();
            cts_.reset();
            auto* it = find(trackId);
            const bool wasCancelled = cancel && cancel->load();
            fresh_.erase(trackId);
            const bool restart = restart_.erase(trackId) > 0;
            if (it && wasCancelled && restart) {   // its source changed while it downloaded
                it->state = DlState::Queued;
                it->progress = 0;
                fresh_.insert(trackId);
            } else if (it) {
                if (wasCancelled) {
                    std::erase_if(items_, [&](const DownloadItem& d) { return d.track.id == trackId; });
                    for (auto& c : collections_) std::erase(c.trackIds, trackId);
                } else if (r && r->status == audio::DownloadStatus::Ok) {
                    it->state = DlState::Done;
                    it->filePath = toUtf8(r->path);
                    it->sizeBytes = r->size;
                    it->progress = 1.f;
                    it->cutSegments = r->cutSegments;
                    it->cutMs = r->cutMs;
                    if (r->cutSegments > 0)
                        toast(i18n::format(tr(L"\"{}\" indirildi · {}"),
                                           {toWide(it->track.name), cutSummary(r->cutSegments, r->cutMs)}));
                } else {
                    it->state = DlState::Failed;
                    it->error = r ? (r->error.empty() ? audio::toString(r->status) : r->error) : "hata";
                    ST_LOG_WARN("downloads", "\"{}\" failed: {}", it->track.name, it->error);
                }
            }
            touch();
            startNext();   // pump the next queued item
        });
}

void DownloadManager::reportProgress(const std::string& id, float f) {
    if (auto* it = find(id); it && it->state == DlState::Downloading) {
        if (f - it->progress >= 0.01f || f >= 1.f) {
            it->progress = f;
            notify();
            if (ctx().window) ctx().window->invalidate();
        }
    }
}

void DownloadManager::tick() { startNext(); }

// ---- Collections ----------------------------------------------------------------------------------

const Collection* DownloadManager::collection(const std::string& id) const {
    for (const auto& c : collections_)
        if (c.id == id) return &c;
    return nullptr;
}

std::string DownloadManager::createCollection(const std::wstring& name) {
    static std::mt19937_64 rng(std::random_device{}());
    char id[40];
    snprintf(id, sizeof id, "col:%016llx", static_cast<unsigned long long>(rng()));
    Collection c;
    c.id = id;
    c.name = toUtf8(name.empty() ? tr(L"Yeni klasör") : name);
    c.createdAt = nowUnix();
    collections_.insert(collections_.begin(), c);
    touch();
    return c.id;
}

void DownloadManager::renameCollection(const std::string& id, const std::wstring& name) {
    for (auto& c : collections_)
        if (c.id == id) c.name = toUtf8(name);
    touch();
}

void DownloadManager::deleteCollection(const std::string& id) {
    std::erase_if(collections_, [&](const Collection& c) { return c.id == id; });
    touch();
}

void DownloadManager::addToCollection(const std::string& id, const std::string& trackId) {
    if (auto* it = find(trackId); it && it->synced) {
        it->synced = false;   // in one of the user's folders: their own download now (sync cleanup leaves it alone)
        dirty_ = true;
    }
    for (auto& c : collections_)
        if (c.id == id && std::find(c.trackIds.begin(), c.trackIds.end(), trackId) == c.trackIds.end()) {
            c.trackIds.push_back(trackId);
            touch();
        }
}

void DownloadManager::addToCollection(const std::string& id, const std::vector<Track>& tracks) {
    for (const auto& t : tracks) {
        if (!isDownloaded(t.id) && !isActive(t.id)) enqueue(t, id);
        else addToCollection(id, t.id);
    }
}

void DownloadManager::removeFromCollection(const std::string& id, const std::string& trackId) {
    for (auto& c : collections_)
        if (c.id == id) std::erase(c.trackIds, trackId);
    touch();
}

std::vector<Track> DownloadManager::collectionTracks(const std::string& id) const {
    std::vector<Track> out;
    const auto* c = collection(id);
    if (!c) return out;
    for (const auto& tid : c->trackIds)
        if (const auto* it = find(tid)) out.push_back(it->track);
    return out;
}

// ---- Persistence ----------------------------------------------------------------------------------

namespace {

// A 0.12 download whose name was cut inside an emoji: its record holds the half pair as U+FFFD, so the file was never
// found again (and the song downloaded anew at every start). The file is found by the name it reads back as and moved
// to the name the sanitizer gives now, its .lrc with it; folders left empty go. The new path, or nullopt.
std::optional<std::string> recoverLossyFile(const std::string& stored) {
    namespace fs = std::filesystem;
    const auto actual = dlrec::findLossyPath(stored);
    if (!actual) return std::nullopt;
    const fs::path clean = dlrec::cleanedPath(*actual);
    std::error_code ec;
    fs::create_directories(clean.parent_path(), ec);
    if (!fs::exists(clean, ec) && !safefile::move(*actual, clean)) {
        ST_LOG_WARN("downloads", "could not rename a download with a broken name (error {})", safefile::lastError());
        return std::nullopt;
    }
    if (const fs::path lrc = lyrics::sidecarPath(*actual); fs::exists(lrc, ec))
        safefile::move(lrc, lyrics::sidecarPath(clean));
    for (fs::path dir = actual->parent_path(); dir.has_relative_path() && dir != clean.parent_path(); dir = dir.parent_path())
#ifdef _WIN32
        if (dlrec::cleanedPath(dir) == dir || !RemoveDirectoryW(dir.c_str())) break;   // only the broken, now empty ones
#else
        if (dlrec::cleanedPath(dir) == dir || ::rmdir(dir.c_str()) != 0) break;   // only the broken, now empty ones
#endif
    ST_LOG_INFO("downloads", "a download with a broken file name found again and renamed");
    return toUtf8(clean.wstring());
}

} // namespace

void DownloadManager::load() {
    // A damaged file is set aside (never saved over) and the previous copy loaded: core/SafeFile.
    const auto j = safefile::readJson(downloadsFile());
    if (!j) return;
    auto records = dlrec::fromJson(*j);
    int missing = 0, queued = 0;
    for (auto& d : records.items) {
        if (d.state == DlState::Queued) ++queued;
        if (d.state == DlState::Done) {
            std::error_code ec;
            if (d.filePath.empty() || !std::filesystem::exists(toWide(d.filePath), ec)) {
                if (auto found = d.filePath.empty() ? std::nullopt : recoverLossyFile(d.filePath)) {
                    d.filePath = std::move(*found);
                } else {
                    ++missing;   // a "done" record whose file vanished: gone (the song can be downloaded again)
                    continue;
                }
                dirty_ = true;
            }
        }
        items_.push_back(std::move(d));
    }
    collections_ = std::move(records.collections);
    ST_LOG_INFO("downloads", "loaded: {} items ({} queued), {} collections{}", items_.size(), queued, collections_.size(),
                missing ? std::format(", {} without their file left out", missing) : std::string());
}

void DownloadManager::saveIfDirty(bool now) {
    if (!dirty_) return;
    dirty_ = false;
    // Made here (UI thread), written on a worker (flushed to the disk: a few MB with a large synced library); the exit
    // writes at once, and an older worker save never lands after it (the ticket).
    auto data = std::make_shared<std::string>(dlrec::toJson(items_, collections_).dump(-1, ' ', false, json::error_handler_t::replace));
    const uint64_t ticket = safefile::ticket();
    if (now) {
        safefile::write(downloadsFile(), *data, {.ticket = ticket});
        return;
    }
    background(Priority::Low, [data, ticket] { safefile::write(downloadsFile(), *data, {.ticket = ticket}); });
}

} // namespace st::app
