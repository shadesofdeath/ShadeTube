#pragma once
// Podcast chapters and transcripts: the parsers (pure, standalone: tests compile this file directly). The app service
// that finds and fetches them for the playing episode is app/PodcastExtras.
//
// Chapters come from, in this order:
//   - the feed's <podcast:chapters url type="application/json+chapters"> (Podcasting 2.0 JSON chapters);
//   - ID3v2.3 / 2.4 CHAP frames in an MP3's tag (with their TIT2 title and WXXX link), in the order of the top-level
//     ordered CTOC when there is one;
//   - Nero chapters ("chpl" under moov/udta) in an M4A / MP4 (QuickTime chapter text tracks are not read).
// Transcripts are the feed's <podcast:transcript> files: SRT, WebVTT (<v Speaker> voices, inline word times), the
// Podcasting 2.0 JSON (word- or sentence-level segments) and HTML (<cite>speaker</cite><time>m:ss</time><p>text</p>);
// plain text is shown unsynced.
#include "lyrics/Lyrics.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace st::app::podcast {

struct Chapter {
    int64_t startMs = 0;
    int64_t endMs = -1;     // after finishChapters(): the next chapter's start, or the episode's end (-1 = unknown)
    std::string title;      // UTF-8; may be empty
    std::string url;        // a link the chapter points to (http(s) only), "" = none
    std::string image;      // an image URL (JSON chapters; http(s) only), "" = none
    bool operator==(const Chapter&) const = default;
};

// {"version":"1.2.0","chapters":[{"startTime":12.5,"title":"...","img":"...","url":"...","toc":false,"endTime":...}]}
// Entries with "toc": false are not part of the table of contents (e.g. a picture change) and are left out. Junk -> {}.
std::vector<Chapter> parseChaptersJson(std::string_view json);

// The size of the ID3v2 tag at the start of `head` (header + frames + footer), 0 = no tag. 10 bytes are enough.
size_t id3TagSize(std::string_view head);
// The chapters of a whole ID3v2.3 / 2.4 tag (starting at "ID3"). Tag- and frame-level unsynchronisation, extended
// headers and UTF-16 / UTF-8 / Latin-1 titles are handled; compressed / encrypted frames are skipped.
std::vector<Chapter> parseId3Chapters(std::string_view tag);
// Nero chapters of an MP4 / M4A, given its "moov" box (or the start of the file when moov comes first).
std::vector<Chapter> parseMp4Chapters(std::string_view data);

// Sorted by start, duplicates (same start) and negative starts dropped, each chapter's end set to the next one's start
// (the last: `durationMs`, or -1 when unknown); a list of one chapter covering everything is no list at all.
void finishChapters(std::vector<Chapter>& chapters, int64_t durationMs);
// The chapter playing at `posMs`, -1 before the first.
int chapterAt(const std::vector<Chapter>& chapters, int64_t posMs);

// ---- transcripts -----------------------------------------------------------------------------------------------------

enum class TranscriptFormat { None, Srt, Vtt, Json, Html, Text };
// From the type attribute ("application/x-subrip", "application/srt", "text/vtt", "application/json", "text/html",
// "text/plain"), else from the URL's extension.
TranscriptFormat transcriptFormat(std::string_view mimeType, std::string_view url);
// Which of several to fetch: higher is better (timed formats first; JSON only after VTT / SRT, it is the largest).
int transcriptPreference(TranscriptFormat f);

struct Cue {
    int64_t startMs = -1;   // -1 = untimed (plain text, HTML without times)
    int64_t endMs = -1;
    std::string speaker;    // "" = not named
    std::string text;       // UTF-8, one line
    struct Word {
        int64_t startMs = 0;
        std::string text;
    };
    std::vector<Word> words;   // word timings when the source has them (JSON word segments, VTT <00:00:01.000>)
};
// The cues in time order. JSON word segments are grouped into sentences (a new cue at a speaker change, after . ? !,
// at a pause over 1.5 s or after 30 words). Junk -> {}.
std::vector<Cue> parseTranscript(std::string_view text, TranscriptFormat format);
// Cues as lyrics for the lyrics views: timed formats give synced lines (a long cue cut into lines of about 90
// characters, timed by its word timings or its share of the cue), a speaker change starts its line with "Name: ".
lyrics::Lyrics transcriptToLyrics(const std::vector<Cue>& cues);

} // namespace st::app::podcast
