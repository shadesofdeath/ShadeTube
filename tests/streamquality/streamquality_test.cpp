// Developer test for the player bar's quality badge (app/StreamQuality), offline:
//   labels      codec names and the badge ("OPUS · 160 kbps", "AAC · 128 kbps", "MP3 · 128 kbps"), nothing for an unknown stream
//   sources     YouTube, the cache, a backup server (its host), SoundCloud
//   shortfall   Yüksek flags a low-bitrate song and the SoundCloud stand-in; Veri tasarrufu never does
//   tooltip     describe() + the shortfall, in Turkish and through a translation
//   max         Maksimum: the Premium itags, why a stream is not one (no sign-in, refused, backup, no Max version)
//   maxtracks   the lists' MAX store: note / has, read back from its file, the oldest dropped past kMax
//   streamquality_test
#include "app/MaxTracks.h"
#include "app/StreamQuality.h"

#include "core/I18n.h"

#include "../TestEnv.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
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

streamquality::Stream stream(std::string codec, int kbps, std::string source, int itag = 0) {
    return {std::move(codec), kbps, std::move(source), itag};
}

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

void testMax() {
    std::printf("max\n");
    i18n::init("tr");
    using S = streamquality::Session;
    const auto max = AudioQuality::Max;
    const auto premiumOpus = stream("opus", 277, "youtube", 774), premiumAac = stream("mp4a.40.2", 252, "cache", 141);
    const auto opus = stream("opus", 143, "youtube", 251);
    CHECK(streamquality::isPremium(premiumOpus) && streamquality::isPremium(premiumAac) && !streamquality::isPremium(opus));
    CHECK(streamquality::shortfall(premiumOpus, max, S::Active).empty());
    CHECK(streamquality::shortfall(premiumAac, max, S::Active).empty());
    CHECK(streamquality::shortfall(opus, max, S::Active) == L"Bu şarkının Maksimum sürümü yok");
    CHECK(streamquality::shortfall(opus, max, S::None) == L"Maksimum için YouTube Music'e giriş yap (Ayarlar › Bağlantılar)");
    CHECK(streamquality::shortfall(opus, max, S::Refused) == L"YouTube Music oturumu kabul edilmedi: yeniden giriş yap");
    CHECK(streamquality::shortfall(opus, max, S::NoPremium) == L"Bu hesapta YouTube Premium görünmüyor");
    CHECK(streamquality::shortfall(premiumOpus, max, S::NoPremium).empty());
    CHECK(streamquality::shortfall(stream("opus", 143, "piped a.example", 251), max, S::Active) ==
          L"Yedek kaynaktan çalıyor: Maksimum kalite yok");
    CHECK(!streamquality::shortfall(stream("mp3", 128, "soundcloud"), max, S::Active).empty());
    CHECK(streamquality::shortfall(opus, AudioQuality::High, S::None).empty());   // only Maksimum asks for Premium
    CHECK(streamquality::describe(premiumOpus) == L"Maksimum · Opus 277 kbps · YouTube");
    CHECK(streamquality::badgeLabel(premiumOpus) == L"OPUS · 277 kbps");   // the MAX pill is the player bar's
    CHECK(streamquality::badgeLabel(premiumAac) == L"AAC · 252 kbps");
    CHECK(streamquality::badgeLabel(opus) == L"OPUS · 143 kbps");
    CHECK(streamquality::levelName(max) == L"Maksimum");
    CHECK(streamquality::levelHint(max) == L"AAC / Opus 256");
    i18n::init("de");
    CHECK(streamquality::levelName(max) == L"Max");
    CHECK(streamquality::tooltip(opus, max, S::Active) == L"Opus 143 kbps · YouTube · Für diesen Titel gibt es keine Max-Version");
    CHECK(streamquality::shortfall(opus, max, S::NoPremium) == L"Auf diesem Konto ist kein YouTube Premium zu sehen");
    i18n::init("tr");
}

void testMaxTracks() {
    std::printf("maxtracks\n");
    const auto file = std::filesystem::temp_directory_path() / L"st-maxtracks-test.json";
    std::error_code ec;
    std::filesystem::remove(file, ec);
    maxtracks::load(file);
    const uint64_t rev = maxtracks::revision();
    CHECK(maxtracks::count() == 0 && !maxtracks::has("sp:1"));
    maxtracks::note("sp:1", "vidA");
    maxtracks::note("sp:1", "vidA");   // known already: no change
    maxtracks::note("", "vidX");
    CHECK(maxtracks::has("sp:1") && maxtracks::count() == 1 && maxtracks::revision() == rev + 1);
    // The badge follows the video: matched to another one (a lyric video), the song has none.
    CHECK(maxtracks::has("sp:1", "vidA") && !maxtracks::has("sp:1", "lyricVid") && maxtracks::has("sp:1", ""));
    maxtracks::save();
    maxtracks::load(file);   // read back
    CHECK(maxtracks::has("sp:1", "vidA") && !maxtracks::has("sp:1", "other") && !maxtracks::has("sp:2") && maxtracks::count() == 1);
    // A check without Max: known as "none" for kNoneDays, read back from the file, replaced when a Max stream shows up.
    constexpr int64_t day = 86400, t0 = 1'800'000'000;
    maxtracks::noteNone("sp:2", t0);
    CHECK(maxtracks::known("sp:2", t0 + 29 * day) == std::optional<bool>(false));
    CHECK(!maxtracks::known("sp:2", t0 + 31 * day).has_value());
    CHECK(maxtracks::known("sp:1", t0) == std::optional<bool>(true) && !maxtracks::known("sp:3", t0).has_value());
    maxtracks::save();
    maxtracks::load(file);
    CHECK(maxtracks::known("sp:2", t0 + day) == std::optional<bool>(false) && maxtracks::count() == 1);
    maxtracks::note("sp:2", "vidB");
    CHECK(maxtracks::known("sp:2", t0 + day) == std::optional<bool>(true) && maxtracks::count() == 2);
    // A play that finds none (after the other candidates) takes the mark away.
    const uint64_t before = maxtracks::revision();
    maxtracks::noteNone("sp:2", t0 + 2 * day);
    CHECK(!maxtracks::has("sp:2") && maxtracks::known("sp:2", t0 + 3 * day) == std::optional<bool>(false) &&
          maxtracks::count() == 1 && maxtracks::revision() == before + 1);
    // Another video found with it: the entry follows.
    maxtracks::note("sp:1", "vidC");
    CHECK(maxtracks::has("sp:1", "vidC") && !maxtracks::has("sp:1", "vidA"));
    for (size_t i = 0; i < maxtracks::kMax + 5; ++i) maxtracks::note("x" + std::to_string(i), "v");
    CHECK(maxtracks::count() == maxtracks::kMax && !maxtracks::has("sp:1") && !maxtracks::has("x4") && maxtracks::has("x5") &&
          maxtracks::has("x" + std::to_string(maxtracks::kMax + 4)));   // the oldest go first
    // A v2 file (songs only): shown with any video, but a check asks them again.
    {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({"v":2,"ids":["sp:old"],"none":[]})";
    }
    maxtracks::load(file);
    CHECK(maxtracks::has("sp:old", "anyVideo") && !maxtracks::known("sp:old", t0).has_value());
    std::filesystem::remove(file, ec);
    std::filesystem::remove(file.wstring() + L".old", ec);
}

void testTooltip() {
    std::printf("tooltip\n");
    i18n::init("tr");
    CHECK(streamquality::describe(stream("opus", 160, "youtube")) == L"Opus 160 kbps · YouTube");
    CHECK(streamquality::tooltip(stream("opus", 160, "youtube"), AudioQuality::High) == L"Opus 160 kbps · YouTube");
    CHECK(streamquality::tooltip(stream("mp4a.40.5", 48, "youtube"), AudioQuality::High) ==
          L"AAC 48 kbps · YouTube · Bu şarkının daha yüksek kalitesi yok");
    CHECK(streamquality::levelName(AudioQuality::High) == L"Yüksek");
    CHECK(streamquality::tierTag(stream("opus", 160, "youtube", 251), AudioQuality::High) == L"YÜKSEK" &&
          streamquality::tierTag(stream("mp4a.40.2", 128, "youtube", 140), AudioQuality::Normal) == L"TASARRUF" &&
          streamquality::tierTag(stream("opus", 277, "youtube", 774), AudioQuality::Max) == L"MAKS");
    i18n::init("de");
    CHECK(streamquality::levelName(AudioQuality::Normal) == L"Datensparmodus");
    CHECK(streamquality::tierTag(stream("opus", 160, "youtube", 251), AudioQuality::Max) == L"HIGH" &&
          streamquality::tierTag(stream("mp4a.40.2", 128, "youtube", 140), AudioQuality::Normal) == L"SAVER" &&
          streamquality::tierTag(stream("opus", 277, "youtube", 774), AudioQuality::Max) == L"MAX");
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
    testMax();
    testMaxTracks();
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall streamquality checks passed\n");
    return 0;
}
