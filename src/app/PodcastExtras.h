#pragma once
// Podcast extras around the playing episode (UI thread unless noted):
//   - chapters (app/PodcastChapters parses): loaded when an episode starts, from the feed's JSON chapters, else from
//     the audio's own tags (the downloaded file, or one ranged request for the head of the stream: the ID3 tag / an
//     MP4's moov when it comes first). The last 16 episodes' results are kept in memory. Shown as Şimdi çalıyor's
//     "Kısımlar" tab and as marks on the seek bars;
//   - transcripts (<podcast:transcript>): fetched by Şimdi çalıyor's "Döküm" tab and shown like synced lyrics;
//   - speech processing (Sessizliği kısalt / Ses netleştirme): the show's own setting (podcasts.json), else the general
//     one (Settings), handed to the player for every episode it opens; the time trimming saves is added to the show.
#include "app/PodcastChapters.h"
#include "audio/SpeechDsp.h"
#include "lyrics/Lyrics.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace st::app::podcast {

struct TranscriptLink;

// The playing episode's chapters (finished: ordered, with ends), empty while loading or when it has none.
const std::vector<Chapter>& currentChapters();
// Chapter starts as fractions of `durationMs` (the first chapter's start left out), for Slider::setMarks.
std::vector<float> chapterMarks(int64_t durationMs);
int currentChapterIndex();          // at the player's position; -1 = none
void seekToChapter(int index);
// Next (+1) / previous (-1) chapter; "previous" more than 3 s into a chapter goes back to its start. False = no
// chapters (or no next one).
bool skipChapter(int delta);
uint64_t extrasRevision();          // bumps when the chapters change
void subscribeExtras(std::weak_ptr<const void> owner, std::function<void()> fn);

// Transcripts: the episode's links (from the store), and the best one fetched and turned into lyrics (worker thread;
// timed formats give synced lines, a speaker change starts its line with "Name: "). nullopt = none could be read.
std::vector<TranscriptLink> transcriptLinks(const std::string& episodeId);
std::optional<lyrics::Lyrics> fetchTranscript(const std::vector<TranscriptLink>& links);

// Speech processing of an episode: its show's setting, else the general one ({} for anything else).
audio::SpeechDsp speechForEpisode(const std::string& episodeId);
// A speech setting changed (general or a show's): the playing episode follows at once.
void applySpeechSettings();
// "1 sa 5 dk" / "12 dk" / "40 sn" (the time silence trimming saved).
std::wstring formatSavedTime(int64_t ms);

void initPodcastExtras();   // from initPodcasts(): the player's speech hook, chapter loading, saved-time accounting

} // namespace st::app::podcast
