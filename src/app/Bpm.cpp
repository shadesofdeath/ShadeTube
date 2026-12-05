// The tempo of songs in the app (see Bpm.h): the store's file, the background worker, lookups, settings rows, and the
// on-demand analysis of Akıllı sırala.
#include "app/Bpm.h"

#include "app/AppContext.h"
#include "app/DroppedFiles.h"
#include "app/InternetRadio.h"
#include "app/LocalLibrary.h"
#include "app/RuleLists.h"
#include "app/SettingsWidgets.h"
#include "audio/AudioEngine.h"
#include "audio/Key.h"
#include "audio/KeyNotation.h"
#include "audio/ProgressiveBuffer.h"
#include "audio/TagWriter.h"
#include "audio/Tempo.h"
#include "catalog/TrackKind.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "player/AudioCache.h"
#include "player/Player.h"
#include "youtube/MatchService.h"

#ifdef _WIN32
#include <windows.h>
#else
#include "app/WinCompat_linux.h"   // Sleep, GetEnvironmentVariableW

#include <sys/resource.h>   // setpriority
#include <sys/syscall.h>    // SYS_gettid
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <unistd.h>         // getpid

#include <cerrno>
#include <exception>
#include <thread>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <fstream>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace st::app::bpm {

namespace {

constexpr int64_t kStartDelayMs = 60'000;     // nothing in the first minute (the startup's own work)
constexpr int64_t kTagGapMs = 3'000;          // between two batches of tag reads
constexpr size_t kTagBatch = 25;
constexpr int64_t kRescanMs = 5 * 60'000;     // candidates listed again at least this often
constexpr int64_t kSaveAfterMs = 30'000;
constexpr double kAnalyseSeconds = 70;

std::filesystem::path storeFile() { return paths::appData() / L"bpm.json"; }   // per PC (not per account)

// A file the worker may look at.
struct Candidate {
    std::wstring path;
    std::string mime;
    std::vector<std::string> ids;   // the first one decides "done" (Store::current)
    catalog::Track track;           // for the song key (name + first artist); empty for cached streams
    uint64_t stamp = 0;
    bool tags = false;              // a format whose tags we read (MP3 / M4A / FLAC), not read yet
    int tagBpm = 0, tagKey = -1;    // what an earlier read of its tags found
};

struct Done {
    Candidate c;
    bool tagRead = false;
    int tagBpm = 0;
    int tagKey = -1;
    audio::tempo::FileResult analysis;
    bool analysed = false;
    audio::key::Analysis music;     // key + energy, from the same decode
    bool keyed = false;
    std::wstring key;
};

// The on-demand requests (analyseNow).
struct DemandItem {
    catalog::Track track;
    std::optional<Candidate> cand;  // its file on this PC; else the song cache / a download
};
struct DemandOut {
    std::vector<Done> done;
    bool skipped = false;           // no audio (and no fetching)
    bool fetchTried = false;
    int64_t bytes = 0;              // downloaded
    std::string error;
};
struct Demand {
    std::deque<DemandItem> queue;
    std::unordered_set<std::string> queued;   // track ids in the queue or under way
    bool fetch = false;
    bool running = false;
    int total = 0, done = 0, failed = 0, fetched = 0;
    int64_t bytes = 0;
    int failStreak = 0;
    int64_t nextFetchAt = 0;
    bool gaveUp = false;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
};

struct State {
    bool wired = false, loaded = false, loading = false;
    Store store;
    std::shared_ptr<const Store> snap;
    uint64_t snapRev = ~0ull;
    std::unordered_map<std::string, Music> memo;   // track id -> answer, while the store's revision holds
    uint64_t memoRev = ~0ull;
    bool dirty = false;
    int64_t dirtySince = 0;
    bool saving = false;
    bool running = false;
    int64_t startedAt = 0;          // steadyMs() of init
    int64_t nextTagAt = 0, nextAnalysisAt = 0;
    std::vector<Candidate> tagQueue, analysisQueue;
    int64_t listedAt = 0;
    uint64_t listedLocalGen = ~0ull;
    size_t listedDownloads = SIZE_MAX, listedCached = SIZE_MAX;
    bool listedWithAnalysis = false;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners;
    bool notifyPosted = false;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    std::vector<Entry> early;   // put before the file was read
    bool fast = false;          // dev: SHADETUBE_BPM_FAST
    Demand demand;
    Lifetime life;
};


State& state() {
    static State s;
    return s;
}

bool put(Entry e) {
    auto& s = state();
    if (!s.loaded) s.early.push_back(e);
    return s.store.put(std::move(e));
}

void notify() {
    auto& s = state();
    if (s.notifyPosted) return;
    s.notifyPosted = true;
    Dispatcher::post([] {
        auto& st = state();
        st.notifyPosted = false;
        std::erase_if(st.listeners, [](const auto& l) { return l.first.expired(); });
        const auto ls = st.listeners;
        for (const auto& [owner, fn] : ls)
            if (!owner.expired() && fn) fn();
    });
}

void markDirty() {
    auto& s = state();
    if (!s.dirty) s.dirtySince = steadyMs();
    s.dirty = true;
    notify();
}

void saveNow() {
    auto& s = state();
    if (!s.dirty || s.saving) return;
    s.dirty = false;
    s.saving = true;
    auto json = std::make_shared<nlohmann::json>(s.store.toJson());
    async(Priority::Low, s.life.ref(), [json, ticket = safefile::ticket()] { return Store::save(*json, storeFile(), ticket); },
          [](Result<bool> r) {
              state().saving = false;
              if (!r || !*r) ST_LOG_WARN("bpm", "bpm.json could not be written");
          });
}

uint64_t fileStamp(const std::wstring& path) {
#ifndef _WIN32
    int64_t size = 0;
    uint64_t mtime = 0;   // FILETIME ticks, as local::Entry keeps them
    if (!local::fileInfo(path, size, mtime)) return 0;
    return stampOf(size, mtime);
#else
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(local::openablePath(path).c_str(), GetFileExInfoStandard, &fa)) return 0;
    const int64_t size = static_cast<int64_t>(fa.nFileSizeHigh) << 32 | fa.nFileSizeLow;
    const uint64_t mtime = static_cast<uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32 | fa.ftLastWriteTime.dwLowDateTime;
    return stampOf(size, mtime);
#endif
}

// Where a file stands: nothing to do, its key still to look at (the tempo is known), or everything.
enum class Need { Nothing, Key, All };
Need need(const std::string& id, uint64_t stamp, bool analysis) {
    const auto& st = state().store;
    if (!st.current(id, stamp)) return Need::All;
    if (st.keyCurrent(id, stamp) || !analysis) return Need::Nothing;   // without the analysis a key waits for a tag
    return Need::Key;
}

void queueCandidate(Candidate c, Need n) {
    auto& s = state();
    // A file whose tempo is known waits for the analysis (its tags are read again in the same job: a key tag may be
    // all it needs).
    if (n == Need::Key) s.analysisQueue.push_back(std::move(c));
    else (c.tags ? s.tagQueue : s.analysisQueue).push_back(std::move(c));
}

// The files the worker hasn't looked at (or that changed): local files, then downloads, then the song cache.
void listCandidates() {
    auto& s = state();
    s.tagQueue.clear();
    s.analysisQueue.clear();
    s.listedAt = steadyMs();
    const bool analysis = Settings::get().bpmAnalysis;
    s.listedWithAnalysis = analysis;
    auto& lib = LocalLibrary::get();
    s.listedLocalGen = lib.generation();
    const auto& entries = lib.entries();
    const auto& tracks = lib.tracks();
    for (size_t i = 0; i < entries.size() && i < tracks.size(); ++i) {
        const auto& e = entries[i];
        const uint64_t stamp = stampOf(e.size, e.mtime);
        const Need n = need(tracks[i].id, stamp, analysis);
        if (n == Need::Nothing) continue;
        Candidate c;
        c.path = e.path;
        c.mime = player::Player::localMimeType(e.path);
        c.ids = {tracks[i].id};
        c.track = tracks[i];
        c.stamp = stamp;
        c.tags = audio::tags::writableExtension(e.path);
        queueCandidate(std::move(c), n);
    }
    size_t downloads = 0;
    for (const auto& d : ctx().downloads.items()) {
        if (d.state != DlState::Done || d.filePath.empty()) continue;
        ++downloads;
        const uint64_t stamp = stampOf(d.sizeBytes, 0);
        const Need n = need(d.track.id, stamp, analysis);
        if (n == Need::Nothing) continue;
        Candidate c;
        c.path = toWide(d.filePath);
        c.mime = player::Player::localMimeType(c.path);
        c.ids = {d.track.id};
        c.track = d.track;
        c.stamp = stamp;
        c.tags = audio::tags::writableExtension(c.path);
        queueCandidate(std::move(c), n);
    }
    s.listedDownloads = downloads;
    size_t cached = 0;
    if (auto* cache = ctx().audioCache; cache && cache->loaded()) {
        for (auto& [song, path] : cache->songs()) {
            ++cached;
            const uint64_t stamp = stampOf(song.length, song.hash);
            const std::string vid = "yt:" + song.videoId;
            const Need n = need(vid, stamp, analysis);
            if (n == Need::Nothing) continue;
            Candidate c;
            c.path = path;
            c.mime = song.mimeType;
            c.ids = {vid};
            for (const auto& id : song.trackIds) c.ids.push_back(id);
            c.stamp = stamp;
            queueCandidate(std::move(c), n);
        }
    }
    s.listedCached = cached;
    // Tags first come out of the tag queue: a file without a tag moves on to the analysis queue (front).
    std::reverse(s.tagQueue.begin(), s.tagQueue.end());
    std::reverse(s.analysisQueue.begin(), s.analysisQueue.end());
}

bool sourcesChanged() {
    auto& s = state();
    size_t downloads = 0;
    for (const auto& d : ctx().downloads.items())
        if (d.state == DlState::Done && !d.filePath.empty()) ++downloads;
    const size_t cached = ctx().audioCache && ctx().audioCache->loaded() ? static_cast<size_t>(ctx().audioCache->stats().count) : 0;
    return LocalLibrary::get().generation() != s.listedLocalGen || downloads != s.listedDownloads || cached != s.listedCached ||
           Settings::get().bpmAnalysis != s.listedWithAnalysis;
}

// One batch. With `analyse`, a file is decoded unless its tags hold both the tempo and the key.
std::vector<Done> analyseBatch(std::vector<Candidate> batch, bool analyse, const std::shared_ptr<std::atomic<bool>>& cancel) {
    std::vector<Done> out;
    for (auto& c : batch) {
        if (cancel->load()) break;
        Done d;
        if (!c.track.name.empty()) d.key = rules::songKey(c.track);
        d.tagBpm = c.tagBpm;
        d.tagKey = c.tagKey;
        if (c.tags) {
            const auto r = audio::tags::read(c.path);
            d.tagRead = r.ok;
            if (r.ok) {
                d.tagBpm = r.tags.bpm;
                d.tagKey = audio::key::parse(r.tags.key);
            }
        }
        if (analyse && (d.tagBpm <= 0 || d.tagKey < 0)) {
            d.analysis = audio::tempo::analyzeFile(c.path, c.mime, kAnalyseSeconds, cancel.get(),
                                                   [&d](const float* mono, size_t frames, uint32_t rate) {
                                                       d.music = audio::key::analyze(mono, frames, rate);
                                                       d.keyed = true;
                                                   });
            d.analysed = true;
        }
        d.c = std::move(c);
        out.push_back(std::move(d));
    }
    return out;
}

// Worker: one batch at a priority below the player's work.
std::vector<Done> runJob(std::vector<Candidate> batch, bool analyse, std::shared_ptr<std::atomic<bool>> cancel) {
#ifdef _WIN32
    const int before = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // never ahead of the player's work
    std::vector<Done> out = analyseBatch(std::move(batch), analyse, cancel);
    SetThreadPriority(GetCurrentThread(), before);
    return out;
#else
    // Linux: on a thread of its own at nice +10, which ends with the batch. The pool's threads are shared, and a raised
    // nice value can't be taken back without privileges (RLIMIT_NICE), so the pool thread only waits for it.
    std::vector<Done> out;
    std::exception_ptr error;
    std::thread worker([&] {
#ifdef __APPLE__
        // macOS: the thread's QoS class (Darwin's SYS_gettid is another call; PRIO_PROCESS is the whole process).
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
        const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
        errno = 0;
        const int nice = ::getpriority(PRIO_PROCESS, tid);
        if (errno == 0) ::setpriority(PRIO_PROCESS, tid, std::min(nice + 10, 19));
#endif
        try {
            out = analyseBatch(std::move(batch), analyse, cancel);
        } catch (...) {
            error = std::current_exception();
        }
    });
    worker.join();
    if (error) std::rethrow_exception(error);
    return out;
#endif
}

void apply(std::vector<Done> results) {
    auto& s = state();
    bool changed = false;
    const int64_t now = nowUnix();
    for (auto& d : results) {
        const auto& a = d.analysis;
        const bool cancelled = d.analysed && !a.ok && a.error == "cancelled";
        if (d.tagBpm > 0) {
            Entry e{static_cast<float>(d.tagBpm), Source::Tag, 1.f, now, d.c.stamp, d.c.ids, d.key};
            if (d.tagKey >= 0) {
                e.musicalKey = d.tagKey;
                e.keyFrom = KeyFrom::Tag;
                e.keyConfidence = 1;
            }
            changed |= s.store.put(e);
            if (d.analysed && !cancelled) {   // the tag holds the tempo; the key and the energy come from the analysis
                const bool got = a.ok && d.keyed;
                changed |= s.store.putKey(d.c.ids, got ? d.music.key.key : -1, KeyFrom::Analysis,
                                          got ? static_cast<float>(d.music.key.confidence) : 0.f,
                                          got ? static_cast<float>(d.music.energy) : -1.f);
            } else if (!d.analysed && d.tagKey < 0) {   // a tempo tag without a key tag: the analysis looks at the key
                d.c.tags = false;
                d.c.tagBpm = d.tagBpm;
                s.analysisQueue.insert(s.analysisQueue.begin(), std::move(d.c));
            }
            continue;
        }
        if (!d.analysed) {   // a tag read without a tempo: the file waits for the analysis
            d.c.tags = false;
            d.c.tagKey = d.tagKey;
            s.analysisQueue.push_back(std::move(d.c));
            continue;
        }
        if (!a.ok) {
            ST_LOG_INFO("bpm", "not analysed ({}): {}", a.error, toUtf8(std::filesystem::path(d.c.path).filename().wstring()));
            if (cancelled) continue;
            // Kept as "no beat" so a file that can't be decoded isn't tried again until it changes.
        } else {
            ST_LOG_INFO("bpm", "{:.1f} BPM (confidence {:.2f}, {:.0f} s in {:.0f} + {:.0f} ms), key {} ({:.2f}), energy {:.2f}: {}",
                        a.tempo.bpm, a.tempo.confidence, a.seconds, a.decodeMs, a.analyzeMs,
                        d.keyed && d.music.key.key >= 0 ? audio::key::name(d.music.key.key) : std::string("-"),
                        d.keyed ? d.music.key.confidence : 0.0, d.keyed ? d.music.energy : -1.0,
                        toUtf8(std::filesystem::path(d.c.path).filename().wstring()));
        }
        Entry e{static_cast<float>(a.tempo.bpm), Source::Analysis, static_cast<float>(a.tempo.confidence), now, d.c.stamp,
                d.c.ids, d.key};
        if (d.tagKey >= 0) {
            e.musicalKey = d.tagKey;
            e.keyFrom = KeyFrom::Tag;
            e.keyConfidence = 1;
        } else {
            e.keyFrom = KeyFrom::Analysis;   // looked at (also when it couldn't be decoded: not tried again)
            if (a.ok && d.keyed) {
                e.musicalKey = d.music.key.key;
                e.keyConfidence = static_cast<float>(d.music.key.confidence);
            }
        }
        if (a.ok && d.keyed) e.energy = static_cast<float>(d.music.energy);
        changed |= s.store.put(std::move(e));
    }
    if (changed) markDirty();
}

void startJob(std::vector<Candidate> batch, bool analyse) {
    auto& s = state();
    s.running = true;
    async(
        Priority::Low, s.life.ref(),
        [batch = std::move(batch), analyse, cancel = s.cancel]() mutable { return runJob(std::move(batch), analyse, cancel); },
        [](Result<std::vector<Done>> r) {
            auto& st = state();
            st.running = false;
            if (r) apply(std::move(*r));
        });
}

bool playerBusy() {
    const auto* p = ctx().player;
    return p && (p->status() == player::Status::Resolving || p->status() == player::Status::Buffering);
}

// ---- on demand ---------------------------------------------------------------------------------------------------

bool demandActive() {
    const auto& d = state().demand;
    return d.running || !d.queue.empty();
}

std::wstring tempFileFor(const std::string& mime) {
    static std::atomic<int> n{0};
    const std::wstring ext = mime.find("webm") != std::string::npos ? L".webm" : L".m4a";
    return (std::filesystem::temp_directory_path() /
#ifdef _WIN32
            (L"shadetube-analysis-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++) + ext))
#else
            (L"shadetube-analysis-" + std::to_wstring(static_cast<long>(::getpid())) + L"-" + std::to_wstring(n++) + ext))
#endif
        .wstring();
}

// Worker: a song's audio (the song cache, else downloaded into it), then the analysis.
DemandOut demandJob(DemandItem item, bool fetch, player::AudioCache* cache, youtube::MatchService* matcher, bool webm, bool low,
                    std::shared_ptr<std::atomic<bool>> cancel) {
    DemandOut o;
    std::wstring temp;
    try {
        if (!item.cand) {
            const catalog::Track& t = item.track;
            std::string vid = t.videoId;
            if (matcher)
                if (const auto m = matcher->cachedMatch(t.id)) vid = m->videoId;
            std::optional<player::AudioCache::Hit> hit;
            if (cache && cache->loaded()) hit = cache->findAny(vid, t.id, webm);
            if (!hit) {
                if (!fetch || !matcher) {
                    o.skipped = true;
                    return o;
                }
                o.fetchTried = true;
                const youtube::Resolved r = matcher->resolve(t, webm, low);
                if (cancel->load()) {
                    o.error = "cancelled";
                    return o;
                }
                const std::string profile = player::AudioCache::profile(webm, low);
                const auto song = player::AudioCache::songFor(r, profile, t.id);
                const bool keep = cache && cache->loaded() && cache->limit() > 0 && song;
                bool stored = false;
                audio::ProgressiveBuffer buf(r.stream.url, L"", r.stream.contentLength, nullptr);
                buf.setOnComplete([&](const uint8_t* data, int64_t length) {
                    o.bytes = length;
                    if (keep && cache->store(*song, data, length)) {
                        stored = true;
                        return;
                    }
                    // No song cache: a temporary file for the analysis, deleted after it.
                    const std::wstring path = tempFileFor(r.stream.mimeType);
                    std::ofstream f(std::filesystem::path(path), std::ios::binary);
                    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(length));
                    if (f.good()) temp = path;
                });
                buf.start();
                while (!buf.finished()) {
                    if (cancel->load()) {
                        buf.cancel();
                        break;
                    }
                    Sleep(100);
                }
                buf.release();   // (the hook has run, or never will)
                if (cancel->load()) o.error = "cancelled";
                else if (buf.failed() || (!stored && temp.empty()))
                    o.error = buf.failed() ? buf.errorMessage() : std::string("the download could not be kept");
                if (!o.error.empty()) {
                    if (!temp.empty()) {
                        std::error_code ec;
                        std::filesystem::remove(temp, ec);
                    }
                    return o;
                }
                if (stored) hit = cache->find(r.match.videoId, profile, t.id);
                Candidate c;
                c.track = t;
                c.ids = {"yt:" + r.match.videoId};
                if (!t.id.empty()) c.ids.push_back(t.id);
                if (hit) {
                    c.path = hit->path;
                    c.mime = hit->song.mimeType;
                    c.stamp = stampOf(hit->song.length, hit->song.hash);
                } else if (!temp.empty()) {
                    c.path = temp;
                    c.mime = r.stream.mimeType;
                } else {
                    o.error = "the cached song could not be found";
                    return o;
                }
                item.cand = std::move(c);
            } else {
                Candidate c;
                c.track = t;
                c.path = hit->path;
                c.mime = hit->song.mimeType;
                c.ids = {"yt:" + hit->song.videoId};
                if (!t.id.empty()) c.ids.push_back(t.id);
                c.stamp = stampOf(hit->song.length, hit->song.hash);
                item.cand = std::move(c);
            }
        }
        o.done = runJob({*item.cand}, true, cancel);
    } catch (const std::exception& e) {
        o.error = e.what();
    } catch (...) {
        o.error = "unknown error";
    }
    if (!temp.empty()) {
        std::error_code ec;
        std::filesystem::remove(temp, ec);
    }
    return o;
}

void pumpDemand() {
    auto& s = state();
    auto& d = s.demand;
    if (d.running || d.queue.empty() || s.running || !s.loaded) return;
    const int64_t now = steadyMs();
    DemandItem& next = d.queue.front();
    const bool remote = !next.cand;
    if (remote) {
        if (playerBusy()) return;   // the housekeeping tick tries again
        if (d.fetch && now < d.nextFetchAt) return;
    }
    DemandItem item = std::move(next);
    d.queue.pop_front();
    d.running = true;
    const bool webm = audio::AudioEngine::supportsWebm() && Settings::get().quality != AudioQuality::Normal;
    const bool low = Settings::get().quality == AudioQuality::Normal;
    const std::string id = item.track.id;
    async(
        Priority::Low, s.life.ref(),
        [item = std::move(item), fetch = d.fetch, cache = ctx().audioCache, matcher = ctx().matcher, webm, low,
         cancel = d.cancel]() mutable { return demandJob(std::move(item), fetch, cache, matcher, webm, low, cancel); },
        [id, cancel = d.cancel](Result<DemandOut> r) {
            auto& st = state();
            auto& dm = st.demand;
            dm.running = false;
            if (cancel != dm.cancel) {   // cancelled meanwhile: a new request has its own counts
                pumpDemand();
                return;
            }
            dm.queued.erase(id);
            ++dm.done;
            if (!r) {
                ++dm.failed;
            } else if (!r->error.empty()) {
                if (r->error != "cancelled") {
                    ++dm.failed;
                    ST_LOG_INFO("bpm", "on demand: not analysed: {}", r->error);
                    if (r->fetchTried) {
                        // YouTube refusing (rate limits) or the network down: wait longer each time, then stop fetching.
                        ++dm.failStreak;
                        dm.nextFetchAt = steadyMs() + std::min<int64_t>(15'000ll << std::min(dm.failStreak - 1, 3), 120'000);
                        if (dm.failStreak >= kMaxFetchFailures) {
                            dm.gaveUp = true;
                            dm.fetch = false;
                        }
                    }
                }
            } else if (r->skipped) {
                ++dm.failed;
            } else {
                if (r->fetchTried) {
                    ++dm.fetched;
                    dm.bytes += r->bytes;
                    dm.failStreak = 0;
                    dm.nextFetchAt = steadyMs() + kFetchGapMs;
                }
                bool failed = r->done.empty();
                for (const auto& x : r->done) failed |= x.analysed && !x.analysis.ok;
                if (failed) ++dm.failed;
                apply(std::move(r->done));
            }
            notify();
            pumpDemand();
        });
}

void tick() {
    auto& s = state();
    if (!s.loaded) return;
    const int64_t now = steadyMs();
    if (s.dirty && now - s.dirtySince >= kSaveAfterMs) saveNow();
    if (demandActive()) {   // the user's request comes first; the background rounds wait for it
        pumpDemand();
        return;
    }
    if (s.running) return;
    if (now - s.startedAt < kStartDelayMs) return;
    if (playerBusy()) return;
    if ((s.tagQueue.empty() && s.analysisQueue.empty() && now - s.listedAt >= kRescanMs) || sourcesChanged() ||
        now - s.listedAt >= kRescanMs * 6)
        listCandidates();
    if (!s.tagQueue.empty() && now >= s.nextTagAt) {
        std::vector<Candidate> batch;
        while (!s.tagQueue.empty() && batch.size() < kTagBatch) {
            batch.push_back(std::move(s.tagQueue.back()));
            s.tagQueue.pop_back();
        }
        s.nextTagAt = now + kTagGapMs;
        startJob(std::move(batch), false);
        return;
    }
    if (!Settings::get().bpmAnalysis || s.analysisQueue.empty() || now < s.nextAnalysisAt) return;
    std::vector<Candidate> one;
    one.push_back(std::move(s.analysisQueue.back()));
    s.analysisQueue.pop_back();
    s.nextAnalysisAt = now + (s.fast ? 500 : kAnalysisGapMs);
    startJob(std::move(one), true);
}

// The sources on this PC, indexed once per request.
struct PcIndex {
    std::unordered_map<std::string, Candidate> files;   // track id -> local file / download
    std::unordered_set<std::string> cachedTracks, cachedVideos;
};
PcIndex pcIndex() {
    PcIndex x;
    auto& lib = LocalLibrary::get();
    const auto& entries = lib.entries();
    const auto& tracks = lib.tracks();
    for (size_t i = 0; i < entries.size() && i < tracks.size(); ++i) {
        Candidate c;
        c.path = entries[i].path;
        c.mime = player::Player::localMimeType(c.path);
        c.ids = {tracks[i].id};
        c.track = tracks[i];
        c.stamp = stampOf(entries[i].size, entries[i].mtime);
        c.tags = audio::tags::writableExtension(c.path);
        x.files.emplace(tracks[i].id, std::move(c));
    }
    for (const auto& d : ctx().downloads.items()) {
        if (d.state != DlState::Done || d.filePath.empty()) continue;
        Candidate c;
        c.path = toWide(d.filePath);
        c.mime = player::Player::localMimeType(c.path);
        c.ids = {d.track.id};
        c.track = d.track;
        c.stamp = stampOf(d.sizeBytes, 0);
        c.tags = audio::tags::writableExtension(c.path);
        x.files.emplace(d.track.id, std::move(c));
    }
    if (auto* cache = ctx().audioCache; cache && cache->loaded())
        for (const auto& [song, path] : cache->songs()) {
            x.cachedVideos.insert(song.videoId);
            for (const auto& id : song.trackIds) x.cachedTracks.insert(id);
        }
    return x;
}

// A song from a file dropped on the window (app/DroppedFiles: outside the Yerel dosyalar folders), as a candidate.
std::optional<Candidate> droppedFile(const catalog::Track& t) {
    if (t.id.rfind("local:", 0) != 0) return std::nullopt;
    const std::wstring path = dropped::Store::get().pathFor(t.id);
    const uint64_t stamp = path.empty() ? 0 : fileStamp(path);
    if (!stamp) return std::nullopt;
    Candidate c;
    c.path = path;
    c.mime = player::Player::localMimeType(path);
    c.ids = {t.id};
    c.track = t;
    c.stamp = stamp;
    c.tags = audio::tags::writableExtension(path);
    return c;
}

bool cachedIn(const PcIndex& x, const catalog::Track& t) {
    if (x.cachedTracks.contains(t.id) || (!t.videoId.empty() && x.cachedVideos.contains(t.videoId))) return true;
    if (auto* m = ctx().matcher)
        if (const auto match = m->cachedMatch(t.id)) return x.cachedVideos.contains(match->videoId);
    return false;
}

} // namespace

void init() {
    auto& s = state();
    if (s.wired) return;
    s.wired = true;
    s.startedAt = steadyMs();
    // Dev: SHADETUBE_BPM_FAST=1 starts at once and analyses back to back (measurements, screenshots).
    if (GetEnvironmentVariableW(L"SHADETUBE_BPM_FAST", nullptr, 0) > 0) {
        s.startedAt -= kStartDelayMs;
        s.fast = true;
    }
    s.loading = true;
    async(Priority::Low, s.life.ref(), [] { return std::make_shared<Store>(Store::load(storeFile())); },
          [](Result<std::shared_ptr<Store>> r) {
              auto& st = state();
              st.loading = false;
              st.loaded = true;
              if (r && *r) {
                  st.store = std::move(**r);
                  for (auto& e : st.early) st.store.put(std::move(e));   // what was recorded meanwhile (a tag write)
                  ST_LOG_INFO("bpm", "{} songs with a tempo, {} with a key ({} ids)", st.store.known(), st.store.knownKeys(),
                              st.store.size());
              }
              st.early.clear();
              notify();
          });
    ctx().housekeepingHooks.push_back([] { tick(); });
    ctx().persistHooks.push_back([] {
        auto& st = state();
        st.cancel->store(true);
        st.demand.cancel->store(true);
        if (st.dirty) Store::save(st.store.toJson(), storeFile(), safefile::ticket());
        st.dirty = false;
    });
}

Music music(const catalog::Track& t, const std::wstring& key) {
    auto& s = state();
    return s.store.music(t.id, t.videoId, key);
}

Music music(const catalog::Track& t) {
    auto& s = state();
    if (t.id.empty() || s.store.size() == 0) return {};
    if (s.memoRev != s.store.revision()) {
        s.memo.clear();
        s.memoRev = s.store.revision();
    }
    if (const auto it = s.memo.find(t.id); it != s.memo.end()) return it->second;
    Music m = s.store.music(t.id, t.videoId, {});
    if ((m.bpm <= 0 || m.key < 0) && !t.name.empty()) {   // the same song from another source
        const Music k = s.store.music({}, {}, rules::songKey(t));
        if (m.bpm <= 0) m.bpm = k.bpm;
        if (m.key < 0 && k.key >= 0) {
            m.key = k.key;
            m.keyConfidence = k.keyConfidence;
        }
        if (m.energy < 0) m.energy = k.energy;
        m.keyLooked |= k.keyLooked;
    }
    if (s.memo.size() > 50'000) s.memo.clear();
    s.memo.emplace(t.id, m);
    return m;
}

float of(const catalog::Track& t, const std::wstring& key) { return state().store.of(t.id, t.videoId, key); }

float of(const catalog::Track& t) { return music(t).bpm; }

bool camelot() { return Settings::get().keyNotation != "musical"; }

std::wstring keyText(int musicalKey) { return keyLabel(musicalKey, camelot()); }

std::shared_ptr<const Store> snapshot() {
    auto& s = state();
    if (!s.snap || s.snapRev != s.store.revision()) {
        s.snap = std::make_shared<const Store>(s.store);
        s.snapRev = s.store.revision();
    }
    return s.snap;
}

uint64_t revision() { return state().store.revision(); }
bool loaded() { return state().loaded; }

void subscribe(Lifetime::Ref owner, std::function<void()> fn) { state().listeners.emplace_back(std::move(owner), std::move(fn)); }

void notifyChanged() {
    state().memoRev = ~0ull;
    notify();
}

void noteTag(const std::vector<std::string>& ids, const std::wstring& key, int value, uint64_t stamp) {
    auto& s = state();
    if (ids.empty()) return;
    if (value > 0) {
        Entry e{static_cast<float>(value), Source::Tag, 1.f, nowUnix(), stamp, ids, key};
        // The audio is the same: its key and energy stay.
        if (const Entry* old = s.store.byId(ids.front())) {
            e.musicalKey = old->musicalKey;
            e.keyFrom = old->keyFrom;
            e.keyConfidence = old->keyConfidence;
            e.energy = old->energy;
        }
        if (put(std::move(e))) markDirty();
        return;
    }
    // The tag was removed: the file is looked at again (its analysis, if it has one, comes back with the next round).
    if (s.store.forget(ids)) {
        markDirty();
        s.listedAt = 0;
    }
}

void noteKey(const std::vector<std::string>& ids, int musicalKey) {
    auto& s = state();
    if (ids.empty()) return;
    const bool changed = audio::key::valid(musicalKey) ? s.store.putKey(ids, musicalKey, KeyFrom::Tag, 1.f, -1.f) : s.store.forgetKey(ids);
    if (!changed) return;
    markDirty();
    if (!audio::key::valid(musicalKey)) s.listedAt = 0;
}

void noteRewrite(const std::vector<std::string>& ids, uint64_t stamp) {
    if (!ids.empty() && state().store.restamp(ids, stamp)) markDirty();
}

Status status() {
    auto& s = state();
    Status st;
    st.known = s.store.known();
    st.keys = s.store.knownKeys();
    st.fromTags = s.store.known(Source::Tag);
    st.fromAnalysis = s.store.known(Source::Analysis);
    st.waiting = s.tagQueue.size() + s.analysisQueue.size();
    st.running = s.running;
    return st;
}

void buildSettingsRows(ui::Column* c, std::function<void()> rebuild) {
    settingsToggle(c, tr(L"Tempo (BPM) analizi"),
                   tr(L"Etiketinde BPM olmayan yerel dosyaların, indirilenlerin ve önbellekteki şarkıların temposunu bu "
                      L"bilgisayarda, arka planda ölçer: dakikada birkaç şarkı, çalmayı yavaşlatmadan. Kapalıyken yalnızca "
                      L"dosyaların BPM etiketleri okunur."),
                   Settings::get().bpmAnalysis, [](bool v) { Settings::get().bpmAnalysis = v; });
    const Status st = status();
    std::wstring desc;
    if (st.known == 0)
        desc = tr(L"Henüz temposu bilinen şarkı yok.");
    else
        desc = i18n::format(tr(L"{}: {} etiketten, {} analizden."),
                            {i18n::plural(L"{} şarkının temposu biliniyor", static_cast<int64_t>(st.known)),
                             i18n::number(static_cast<int64_t>(st.fromTags)), i18n::number(static_cast<int64_t>(st.fromAnalysis))});
    if (st.keys > 0) desc += L" " + i18n::plural(L"{} şarkının tonu biliniyor.", static_cast<int64_t>(st.keys));
    if (st.waiting > 0) desc += L" " + i18n::plural(L"{} dosya sırada.", static_cast<int64_t>(st.waiting));
    c->add<SettingRow>(tr(L"Tempo bilgisi"), desc);
    {
        auto* row = c->add<SettingRow>(tr(L"Ton gösterimi"),
                                       tr(L"Şarkıların tonu, tempo analizinde aynı sesten ölçülür (ya da dosyanın ton etiketinden "
                                          L"okunur). Camelot çarkı uyumlu tonları kolay gösterir: aynı numara, bir yanındaki ya da "
                                          L"aynı numaranın öbür harfi."));
        auto* seg = row->control<Segmented>(240.f, std::vector<std::wstring>{L"Camelot (8A)", tr(L"Müzikal (A min)")}, camelot() ? 0 : 1);
        seg->onChange = [rebuild](int i) {
            Settings::get().keyNotation = i == 0 ? "camelot" : "musical";
            Settings::get().markDirty();
            notifyChanged();   // the track tables' "Ton" column
            if (rebuild) rebuild();
        };
    }
}

// ---- on demand ---------------------------------------------------------------------------------------------------

std::vector<bool> onThisPc(const std::vector<catalog::Track>& tracks) {
    const PcIndex x = pcIndex();
    std::vector<bool> out;
    out.reserve(tracks.size());
    for (const auto& t : tracks) out.push_back(x.files.contains(t.id) || cachedIn(x, t) || droppedFile(t));
    return out;
}

bool fetchable(const catalog::Track& t) {
    return !t.id.empty() && t.id.rfind("local:", 0) != 0 && !catalog::isPodcastId(t.id) && !radio::isStationId(t.id);
}

void analyseNow(const std::vector<catalog::Track>& tracks, bool fetch) {
    auto& s = state();
    auto& d = s.demand;
    if (!demandActive()) {   // a new round of counts
        d = Demand{};
        d.cancel = std::make_shared<std::atomic<bool>>(false);
    }
    d.fetch = d.fetch || fetch;
    if (fetch) {
        d.gaveUp = false;
        d.failStreak = 0;
    }
    const PcIndex x = pcIndex();
    std::vector<DemandItem> local, remote;
    for (const auto& t : tracks) {
        if (t.id.empty() || d.queued.contains(t.id)) continue;
        DemandItem item;
        item.track = t;
        if (const auto it = x.files.find(t.id); it != x.files.end()) {
            item.cand = it->second;
        } else if (auto dropped = droppedFile(t)) {
            item.cand = std::move(dropped);
        } else if (!cachedIn(x, t) && !(fetch && fetchable(t))) {
            continue;   // nothing to analyse it from
        }
        d.queued.insert(t.id);
        (item.cand || cachedIn(x, t) ? local : remote).push_back(std::move(item));
    }
    // What is here goes first (no network), the downloads after.
    for (auto& i : local) d.queue.push_back(std::move(i));
    for (auto& i : remote) d.queue.push_back(std::move(i));
    d.total += static_cast<int>(local.size() + remote.size());
    notify();
    pumpDemand();
}

void cancelNow() {
    auto& d = state().demand;
    d.cancel->store(true);
    d.queue.clear();
    d.queued.clear();
    // A job still under way stops at its next check (its result is dropped; `running` holds until then).
    d.cancel = std::make_shared<std::atomic<bool>>(false);
    d.total = d.done = d.failed = d.fetched = 0;
    d.bytes = 0;
    notify();
}

NowProgress nowProgress() {
    const auto& d = state().demand;
    NowProgress p;
    p.total = d.total;
    p.done = d.done;
    p.failed = d.failed;
    p.fetched = d.fetched;
    p.bytes = d.bytes;
    p.running = p.total > p.done && demandActive();
    p.gaveUp = d.gaveUp;
    return p;
}

} // namespace st::app::bpm

namespace st::app {
void initTempo() { bpm::init(); }
} // namespace st::app
