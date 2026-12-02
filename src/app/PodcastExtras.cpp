#include "app/PodcastExtras.h"

#include "app/AppContext.h"
#include "app/Podcasts.h"
#include "catalog/TrackKind.h"
#include "core/Async.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "player/Player.h"
#include "ui/Window.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace st::app::podcast {

namespace fs = std::filesystem;

namespace {

constexpr size_t kChaptersJsonMax = 512u << 10;
constexpr size_t kTranscriptMax = 8u << 20;      // word-level JSON transcripts of long episodes run to several MB
constexpr size_t kHeadBytes = 256u << 10;        // the first request for an episode's tags
constexpr size_t kId3Max = 4u << 20;             // a tag with big pictures: read up to this much
constexpr size_t kMoovMax = 8u << 20;
constexpr size_t kRemembered = 16;

struct ChapterState {
    std::string episode;                 // the episode the chapters are for ("" = nothing playing)
    std::vector<Chapter> chapters;
    std::deque<std::pair<std::string, std::vector<Chapter>>> recent;   // results by episode id, newest last
    uint64_t revision = 0;
    std::vector<std::pair<std::weak_ptr<const void>, std::function<void()>>> listeners;
    Lifetime life;
};
ChapterState& cs() {
    static ChapterState s;
    return s;
}

void notify() {
    auto& s = cs();
    ++s.revision;
    std::erase_if(s.listeners, [](const auto& l) { return l.first.expired(); });
    const auto snapshot = s.listeners;
    for (const auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
    if (auto* w = ctx().window) w->invalidate();
}

// ---- chapters from the audio's tags (worker) ----------------------------------------------------------------------

bool readAt(std::ifstream& f, uint64_t offset, size_t n, std::string& out) {
    out.assign(n, '\0');
    f.clear();
    f.seekg(static_cast<std::streamoff>(offset));
    f.read(out.data(), static_cast<std::streamsize>(n));
    out.resize(static_cast<size_t>(std::max<std::streamsize>(0, f.gcount())));
    return out.size() == n;
}

uint32_t be32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return (uint32_t(u[0]) << 24) | (uint32_t(u[1]) << 16) | (uint32_t(u[2]) << 8) | u[3];
}

std::vector<Chapter> chaptersFromFile(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string head;
    readAt(f, 0, 16, head);
    if (const size_t tag = id3TagSize(head); tag > 0) {
        std::string data;
        readAt(f, 0, std::min(tag, kId3Max), data);
        return parseId3Chapters(data);
    }
    if (head.size() < 8 || head.substr(4, 4) != "ftyp") return {};
    // MP4: walk the top-level boxes to moov (it may come after the media data).
    std::error_code ec;
    const uint64_t size = fs::file_size(path, ec);
    uint64_t at = 0;
    for (int guard = 0; !ec && at + 8 <= size && guard < 64; ++guard) {
        std::string h;
        if (!readAt(f, at, 16, h) && h.size() < 8) break;
        uint64_t len = be32(h.data());
        if (len == 1 && h.size() >= 16) len = (uint64_t(be32(h.data() + 8)) << 32) | be32(h.data() + 12);
        else if (len == 0) len = size - at;
        if (len < 8) break;
        if (h.substr(4, 4) == "moov") {
            if (len > kMoovMax) return {};
            std::string moov;
            readAt(f, at, static_cast<size_t>(len), moov);
            return parseMp4Chapters(moov);
        }
        at += len;
    }
    return {};
}

std::vector<Chapter> chaptersFromStream(const std::string& url) {
    auto& client = Client::shared();
    std::string head = client.fetchHead(url, kHeadBytes, false);
    if (const size_t tag = id3TagSize(head); tag > 0) {
        if (tag > head.size()) {
            if (tag > kId3Max) return {};
            head = client.fetchHead(url, tag, false);
        }
        return parseId3Chapters(head);
    }
    if (head.size() < 8 || head.substr(4, 4) != "ftyp") return {};
    // MP4 with moov ahead of the media ("fast start"): fetch as far as its end.
    size_t at = 0;
    while (at + 8 <= head.size()) {
        uint64_t len = be32(head.data() + at);
        if (len == 1 && at + 16 <= head.size()) len = (uint64_t(be32(head.data() + at + 8)) << 32) | be32(head.data() + at + 12);
        if (len < 8) return {};
        if (head.compare(at + 4, 4, "moov") == 0) {
            if (at + len > kMoovMax) return {};
            if (at + len > head.size()) head = client.fetchHead(url, static_cast<size_t>(at + len), false);
            return parseMp4Chapters(std::string_view(head).substr(at));
        }
        if (head.compare(at + 4, 4, "mdat") == 0) return {};   // moov at the end: not read
        at += static_cast<size_t>(len);
    }
    return {};
}

struct ChapterJob {
    std::string id;
    std::string chaptersUrl;
    std::string url;
    std::string mimeType;
    fs::path file;
    int64_t durationMs = 0;
};

std::vector<Chapter> loadChapters(const ChapterJob& job) {
    std::vector<Chapter> out;
    const char* from = "";
    bool failed = false;   // a request failed: the answer is not final (asked again next time)
    if (!job.chaptersUrl.empty()) {
        try {
            out = parseChaptersJson(Client::shared().fetchText(job.chaptersUrl, kChaptersJsonMax));
            from = "the feed";
        } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& e) {
            ST_LOG_WARN("podcasts", "chapters file failed: {}", e.what());
            failed = true;
        }
    }
    if (out.empty() && !job.file.empty()) {
        out = chaptersFromFile(job.file);
        from = "the file's tags";
    }
    if (out.empty() && job.file.empty()) {
        // Only for MP3 / MP4 audio: other containers carry no chapters this reads.
        std::string type = job.mimeType;
        const bool candidate = type.empty() || type == "audio/mpeg" || type == "audio/mp3" || type == "audio/mp4" || type == "audio/x-m4a" ||
                               type == "audio/m4a" || type == "audio/aac";
        if (candidate) {
            try {
                out = chaptersFromStream(job.url);
                from = "the stream's tags";
            } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
                throw;
            } catch (const std::exception& e) {
                ST_LOG_DEBUG("podcasts", "chapters from the stream's head: {}", e.what());
                failed = true;
            }
        }
    }
    finishChapters(out, job.durationMs);
    if (out.empty() && failed) throw std::runtime_error("chapters not reachable");
    if (!out.empty()) ST_LOG_INFO("podcasts", "{} chapters from {}", out.size(), from);
    return out;
}

const Episode* playingEpisode() {
    const auto* p = ctx().player;
    const auto* t = p ? p->current() : nullptr;
    if (!t || !catalog::isPodcastId(t->id)) return nullptr;
    return store().find(t->id);
}

// A new item started: the chapters of the episode (remembered, else loaded), or none.
void trackChanged() {
    auto& s = cs();
    const Episode* e = playingEpisode();
    const std::string id = e ? e->id() : std::string{};
    if (id == s.episode) return;
    s.life.renew();
    s.episode = id;
    s.chapters.clear();
    if (e) {
        if (auto it = std::find_if(s.recent.begin(), s.recent.end(), [&](const auto& r) { return r.first == id; }); it != s.recent.end()) {
            s.chapters = it->second;
        } else {
            ChapterJob job{id, e->chaptersUrl, e->url, e->mimeType, {}, e->durationMs};
            if (std::string file = store().downloadedFile(id); !file.empty()) {
                std::error_code ec;
                if (fs::exists(toWide(file), ec)) job.file = toWide(file);
            }
            async(Priority::Low, s.life.ref(), [job] { return loadChapters(job); },
                  [id](Result<std::vector<Chapter>> r) {
                      auto& st = cs();
                      std::vector<Chapter> list = r ? std::move(*r) : std::vector<Chapter>{};
                      if (r) {   // a failure (offline) is asked again next time
                          st.recent.emplace_back(id, list);
                          while (st.recent.size() > kRemembered) st.recent.pop_front();
                      }
                      if (st.episode != id) return;
                      st.chapters = std::move(list);
                      notify();
                  });
        }
    }
    notify();
}

// ---- transcripts -------------------------------------------------------------------------------------------------------

std::mutex g_transcriptMutex;
std::deque<std::pair<std::string, lyrics::Lyrics>> g_transcripts;   // by URL, newest last (a few)

} // namespace

// ---- chapters ----------------------------------------------------------------------------------------------------------

const std::vector<Chapter>& currentChapters() { return cs().chapters; }

std::vector<float> chapterMarks(int64_t durationMs) {
    std::vector<float> marks;
    if (durationMs <= 0) return marks;
    for (const auto& c : cs().chapters)
        if (c.startMs > 0 && c.startMs < durationMs) marks.push_back(static_cast<float>(static_cast<double>(c.startMs) / durationMs));
    return marks;
}

int currentChapterIndex() {
    const auto* p = ctx().player;
    if (!p || cs().chapters.empty()) return -1;
    return chapterAt(cs().chapters, p->positionMs());
}

void seekToChapter(int index) {
    auto* p = ctx().player;
    const auto& list = cs().chapters;
    if (!p || index < 0 || index >= static_cast<int>(list.size())) return;
    p->seek(list[index].startMs);
}

bool skipChapter(int delta) {
    auto* p = ctx().player;
    const auto& list = cs().chapters;
    if (!p || list.empty()) return false;
    const int64_t pos = p->positionMs();
    const int cur = chapterAt(list, pos);
    if (delta > 0) {
        if (cur + 1 >= static_cast<int>(list.size())) return false;
        p->seek(list[cur + 1].startMs);
        return true;
    }
    if (cur >= 0 && pos - list[cur].startMs > 3000) p->seek(list[cur].startMs);
    else p->seek(cur > 0 ? list[cur - 1].startMs : 0);
    return true;
}

uint64_t extrasRevision() { return cs().revision; }

void subscribeExtras(std::weak_ptr<const void> owner, std::function<void()> fn) { cs().listeners.emplace_back(std::move(owner), std::move(fn)); }

// ---- transcripts -------------------------------------------------------------------------------------------------------

std::vector<TranscriptLink> transcriptLinks(const std::string& episodeId) {
    const Episode* e = catalog::isPodcastId(episodeId) ? store().find(episodeId) : nullptr;
    return e ? e->transcripts : std::vector<TranscriptLink>{};
}


std::optional<lyrics::Lyrics> fetchTranscript(const std::vector<TranscriptLink>& links) {
    // The best format first; the others when it fails.
    std::vector<std::pair<int, const TranscriptLink*>> order;
    for (const auto& l : links)
        if (const int pref = transcriptPreference(transcriptFormat(l.type, l.url)); pref > 0) order.emplace_back(pref, &l);
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [pref, l] : order) {
        {
            std::lock_guard lock(g_transcriptMutex);
            for (const auto& [url, lyr] : g_transcripts)
                if (url == l->url) return lyr;
        }
        try {
            const std::string text = Client::shared().fetchText(l->url, kTranscriptMax);
            const auto cues = parseTranscript(text, transcriptFormat(l->type, l->url));
            if (cues.empty()) continue;
            lyrics::Lyrics lyr = transcriptToLyrics(cues);
            ST_LOG_INFO("podcasts", "transcript: {} lines ({}{})", lyr.lines.size(), l->type.empty() ? "?" : l->type, lyr.synced ? ", timed" : "");
            std::lock_guard lock(g_transcriptMutex);
            g_transcripts.emplace_back(l->url, lyr);
            while (g_transcripts.size() > 4) g_transcripts.pop_front();
            return lyr;
        } catch (const std::exception& e) {
            ST_LOG_WARN("podcasts", "transcript failed: {}", e.what());
        }
    }
    return std::nullopt;
}

// ---- speech --------------------------------------------------------------------------------------------------------------

audio::SpeechDsp speechForEpisode(const std::string& episodeId) {
    if (!catalog::isPodcastId(episodeId)) return {};
    const auto& s = Settings::get();
    audio::SpeechDsp d{s.podcastTrimSilence, s.podcastVoiceBoost};
    if (const Episode* e = store().find(episodeId)) {
        const auto prefs = store().showPrefs(e->feedUrl);
        if (prefs.trimSilence >= 0) d.trimSilence = prefs.trimSilence == 1;
        if (prefs.voiceBoost >= 0) d.voiceBoost = prefs.voiceBoost == 1;
    }
    return d;
}

void applySpeechSettings() {
    if (auto* p = ctx().player) p->refreshSpeech();
}

std::wstring formatSavedTime(int64_t ms) {
    if (ms < 60'000) return i18n::format(tr(L"{} sn"), std::max<int64_t>(0, ms / 1000));
    return totalDuration(ms);
}

void initPodcastExtras() {
    auto* p = ctx().player;
    if (!p) return;
    p->speechFor = [](const catalog::Track& t) { return speechForEpisode(t.id); };
    ctx().trackChangedHooks.push_back([](const catalog::Track&) { trackChanged(); });
    ctx().playerChangedHooks.push_back([] { trackChanged(); });
    // The time trimming saved goes to the show of the episode playing (sampled every ~2 s).
    ctx().housekeepingHooks.push_back([] {
        static int64_t last = -1;
        const auto* pl = ctx().player;
        if (!pl) return;
        const int64_t now = pl->silenceTrimmedMs();
        if (last < 0 || now < last) last = now;
        if (now == last) return;
        if (const Episode* e = playingEpisode()) store().addSavedTime(e->feedUrl, now - last);
        last = now;
    });
}

} // namespace st::app::podcast
