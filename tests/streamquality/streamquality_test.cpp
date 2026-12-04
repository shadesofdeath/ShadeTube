// Developer test for the player bar's quality badge (app/StreamQuality), offline:
//   labels      codec names and the badge ("OPUS · 160 kbps", "AAC · 128 kbps", "MP3 · 128 kbps"), nothing for an unknown stream
//   sources     YouTube, the cache, a backup server (its host), SoundCloud
//   shortfall   Yüksek flags a low-bitrate song and the SoundCloud stand-in; Veri tasarrufu never does
//   tooltip     describe() + the shortfall, in Turkish and through a translation
//   streamquality_test
#include "app/StreamQuality.h"

#include "core/I18n.h"

#include "../TestEnv.h"

#include <cstdio>
#include <string>

using namespace st;
using namespace st::app;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

streamquality::Stream stream(std::string codec, int kbps, std::string source) { return {std::move(codec), kbps, std::move(source)}; }

void testLabels() {
    std::printf("labels\n");
    CHECK(streamquality::codecName("opus") == L"OPUS");
    CHECK(streamquality::codecName("mp4a.40.2") == L"AAC");
    CHECK(streamquality::codecName("mp4a.40.5") == L"AAC");
    CHECK(streamquality::codecName("mp3") == L"MP3");
    CHECK(streamquality::codecName("mp4a.6b") == L"MP3");
    CHECK(streamquality::codecName("vorbis") == L"VORBIS");
    CHECK(streamquality::codecName("flac") == L"FLAC");
    CHECK(streamquality::codecName("").empty());
    CHECK(streamquality::badgeLabel(stream("opus", 160, "youtube")) == L"OPUS · 160 kbps");
    CHECK(streamquality::badgeLabel(stream("mp4a.40.2", 128, "cache")) == L"AAC · 128 kbps");
    CHECK(streamquality::badgeLabel(stream("mp3", 128, "soundcloud")) == L"MP3 · 128 kbps");
    CHECK(streamquality::badgeLabel(stream("opus", 0, "youtube")) == L"OPUS");
    CHECK(streamquality::badgeLabel(stream("", 0, "")).empty());   // a local file, nothing playing
}

void testSources() {
    std::printf("sources\n");
    i18n::init("tr");
    CHECK(streamquality::sourceName("youtube") == L"YouTube");
    CHECK(streamquality::sourceName("soundcloud") == L"SoundCloud");
    CHECK(streamquality::sourceName("cache") == L"Önbellek");
    CHECK(streamquality::sourceName("piped pipedapi.example.org") == L"Yedek kaynak · pipedapi.example.org");
    CHECK(streamquality::sourceName("invidious inv.example.net") == L"Yedek kaynak · inv.example.net");
}

void testShortfall() {
    std::printf("shortfall\n");
    i18n::init("tr");
    const auto high = AudioQuality::High, saver = AudioQuality::Normal;
    CHECK(streamquality::shortfall(stream("opus", 160, "youtube"), high).empty());
    CHECK(streamquality::shortfall(stream("mp4a.40.2", 128, "youtube"), high).empty());
    CHECK(streamquality::shortfall(stream("opus", 160, "piped a.example"), high).empty());
    CHECK(streamquality::shortfall(stream("mp4a.40.5", 48, "youtube"), high) == L"Bu şarkının daha yüksek kalitesi yok");
    CHECK(streamquality::shortfall(stream("opus", 70, "cache"), high) == L"Bu şarkının daha yüksek kalitesi yok");
    CHECK(!streamquality::shortfall(stream("mp3", 128, "soundcloud"), high).empty());
    CHECK(streamquality::shortfall(stream("mp4a.40.5", 48, "youtube"), saver).empty());   // its cap is the point
    CHECK(streamquality::shortfall(stream("mp3", 128, "soundcloud"), saver).empty());
}

void testTooltip() {
    std::printf("tooltip\n");
    i18n::init("tr");
    CHECK(streamquality::describe(stream("opus", 160, "youtube")) == L"Opus 160 kbps · YouTube");
    CHECK(streamquality::tooltip(stream("opus", 160, "youtube"), AudioQuality::High) == L"Opus 160 kbps · YouTube");
    CHECK(streamquality::tooltip(stream("mp4a.40.5", 48, "youtube"), AudioQuality::High) ==
          L"AAC 48 kbps · YouTube · Bu şarkının daha yüksek kalitesi yok");
    CHECK(streamquality::levelName(AudioQuality::High) == L"Yüksek");
    CHECK(streamquality::tierTag(AudioQuality::High) == L"YÜKSEK" && streamquality::tierTag(AudioQuality::Normal) == L"TASARRUF");
    i18n::init("de");
    CHECK(streamquality::levelName(AudioQuality::Normal) == L"Datensparmodus");
    CHECK(streamquality::tierTag(AudioQuality::High) == L"HIGH" && streamquality::tierTag(AudioQuality::Normal) == L"SAVER");
    CHECK(streamquality::tooltip(stream("opus", 64, "cache"), AudioQuality::High) ==
          L"Opus 64 kbps · Cache · Für diesen Titel gibt es keine höhere Qualität");
    i18n::init("tr");
}

} // namespace

int main() {
    st::testenv::utf8Console();
    testLabels();
    testSources();
    testShortfall();
    testTooltip();
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall streamquality checks passed\n");
    return 0;
}
