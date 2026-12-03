// Developer test for the Home controls and their neighbours (offline, no network, no audio device needed):
//   1. Customize Home (app/HomeLayout.cpp, compiled in): arrange() keeps the user's order and puts shelves it has never
//      seen (a new feature's shelf, a Spotify section with a new id) right after their natural predecessor; move() with
//      saved ids that are not on the page (they keep their neighbours), the order cap; hide / show; pins (newest first,
//      kinds, duplicates, Liked Songs without an id, the cap); reset() keeps the pins; the JSON round trip, wrong-typed
//      fields and a damaged file (kept as .bad); the store: update() saves, bumps revision(), tells subscribers while
//      their owner lives; setStoreFile() (another account) reads that file.
//   2. Snoozed songs (app/Snooze.cpp): snooze / isSnoozed by id and for another release of the same recording (title +
//      first artist, durations within 3 s, or another catalog when one is unknown), daysLeft(), expiry with the clock
//      (no badge, no skip, prune() drops it from the file), a second snooze starts a fresh period, unsnooze / remove,
//      the file round trip, a damaged file, the skip predicate the player uses with the kara liste.
//   3. Private session (app/PrivateSession.cpp): every recorder stops while it runs and records again after; six hours
//      end by themselves (tick()), a timed session survives a restart until its end, "until the app quits" does not,
//      a saved end too far ahead is not trusted; listeners.
//   4. Headphones, Bluetooth and calls (app/AudioFocus.cpp, Rules with fake device events): headphones -> speakers
//      pauses, speakers -> headphones and headphones -> headphones play on, the device in use disappearing pauses (also
//      reported after the default moved), a picked device that is not in use is ignored, resume only when asked, in
//      time, still paused and not touched by the user meanwhile; calls: nothing / duck once and unduck / pause and
//      resume only what the call paused.
//   homecontrols_test
// Runs in a temporary profile (SHADETUBE_DATA_DIR); nothing outside it is touched.
#include "app/AudioFocus.h"
#include "app/HomeLayout.h"
#include "app/PrivateSession.h"
#include "app/Snooze.h"

#include "../TestEnv.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace hl = st::app::homelayout;
namespace sz = st::app::snooze;
namespace ps = st::app::privsession;
namespace af = st::app::audiofocus;
using st::catalog::ArtistRef;
using st::catalog::Track;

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

using Ids = std::vector<std::string>;

void writeText(const fs::path& file, const std::string& text) {
    std::ofstream f(file, std::ios::trunc | std::ios::binary);
    f << text;
}

std::string readText(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ---- 1. Customize Home ------------------------------------------------------------------------------------------------

hl::Pin pinOf(std::string kind, std::string id, std::string name = "x") {
    hl::Pin p;
    p.kind = std::move(kind);
    p.id = std::move(id);
    p.name = std::move(name);
    return p;
}

void testLayout(const fs::path& dir) {
    std::printf("customize home: arrange / move\n");
    // A logged-in Home's natural order (the support card after the first shelf with something in it).
    const Ids natural = {"pinned", "new-releases", "spotify:section:madeforyou", "support", "smart", "recent", "playlists",
                         "albums", "artists"};
    hl::Layout l;
    CHECK(hl::arrange(natural, l) == natural);   // never arranged: the natural order
    CHECK(!l.customized());

    // The user moves "recent" to the top: the saved order is the whole arranged list.
    CHECK(hl::move(l, hl::arrange(natural, l), "recent", 0));
    CHECK((l.order == Ids{"recent", "pinned", "new-releases", "spotify:section:madeforyou", "support", "smart", "playlists",
                          "albums", "artists"}));
    CHECK(l.customized());
    CHECK(!hl::move(l, hl::arrange(natural, l), "recent", 0));   // lands where it is
    CHECK(!hl::move(l, hl::arrange(natural, l), "unknown", 2));

    // A shelf the layout has never seen (Spotify's new section, a new feature's shelf): right after its natural
    // predecessor; one with no predecessor on the page goes first.
    const Ids withNew = {"pinned", "new-releases", "spotify:section:madeforyou", "spotify:section:0JQ5DAnM3wGh0gz1MXnu3B",
                         "support", "smart", "recent", "playlists", "albums", "artists", "concerts"};
    CHECK((hl::arrange(withNew, l) ==
           Ids{"recent", "pinned", "new-releases", "spotify:section:madeforyou", "spotify:section:0JQ5DAnM3wGh0gz1MXnu3B",
               "support", "smart", "playlists", "albums", "artists", "concerts"}));
    CHECK((hl::arrange({"brand-new", "recent", "artists"}, l) == Ids{"brand-new", "recent", "artists"}));

    // A shelf that is not on the page now (Yeni çıkanlar comes and goes): the others still move, it keeps its
    // neighbours in the saved order and comes back there.
    const Ids without = {"pinned", "spotify:section:madeforyou", "support", "smart", "recent", "playlists", "albums", "artists"};
    const Ids shown = hl::arrange(without, l);
    CHECK((shown == Ids{"recent", "pinned", "spotify:section:madeforyou", "support", "smart", "playlists", "albums", "artists"}));
    CHECK(hl::move(l, shown, "artists", 1));   // to the second place
    CHECK((l.order == Ids{"recent", "artists", "pinned", "new-releases", "spotify:section:madeforyou", "support", "smart",
                          "playlists", "albums"}));
    CHECK((hl::arrange(natural, l) == l.order));
    CHECK(hl::move(l, hl::arrange(without, l), "pinned", 0));
    CHECK((l.order == Ids{"pinned", "new-releases", "recent", "artists", "spotify:section:madeforyou", "support", "smart",
                          "playlists", "albums"}));

    // Duplicates in the saved order are placed once; ids moved past the end are clamped.
    hl::Layout dup;
    dup.order = {"a", "b", "a"};
    CHECK((hl::arrange({"a", "b", "c"}, dup) == Ids{"a", "b", "c"}));
    CHECK(hl::move(dup, {"a", "b", "c"}, "a", 99));
    CHECK((dup.order == Ids{"b", "c", "a"}));

    // The cap: saved ids that are not on the page are dropped first, the arranged ones always stay.
    hl::Layout big;
    for (size_t i = 0; i < hl::kMaxOrder; ++i) big.order.push_back("old:" + std::to_string(i));
    CHECK(hl::move(big, {"x", "y", "z"}, "z", 0));
    CHECK(big.order.size() == hl::kMaxOrder);
    CHECK(std::find(big.order.begin(), big.order.end(), "x") != big.order.end());
    CHECK(std::find(big.order.begin(), big.order.end(), "z") != big.order.end());

    std::printf("customize home: hide / pins / reset\n");
    CHECK(hl::setHidden(l, "smart", true));
    CHECK(!hl::setHidden(l, "smart", true));
    CHECK(l.isHidden("smart"));
    CHECK(hl::setHidden(l, "mb:albums", true));
    CHECK(hl::setHidden(l, "mb:albums", false));
    CHECK(!l.isHidden("mb:albums"));
    CHECK(!hl::setHidden(l, "", true));
    CHECK(hl::pin(l, pinOf("album", "spotify:album:1")));
    CHECK(hl::pin(l, pinOf("liked", "")));                       // Liked Songs: no id
    CHECK(!hl::pin(l, pinOf("playlist", "")));                   // others need one
    CHECK(!hl::pin(l, pinOf("song", "spotify:track:1")));        // not a kind that has a page to pin
    CHECK(!hl::pin(l, pinOf("album", "spotify:album:1")));       // already pinned
    CHECK(hl::pin(l, pinOf("artist", "spotify:artist:1", "Artist")));
    CHECK(l.pins.size() == 3 && l.pins[0].kind == "artist" && l.pins[2].kind == "album");   // the newest first
    CHECK(l.isPinned("liked", "") && l.isPinned("album", "spotify:album:1") && !l.isPinned("album", "spotify:album:2"));
    CHECK(hl::unpin(l, "album", "spotify:album:1"));
    CHECK(!hl::unpin(l, "album", "spotify:album:1"));
    hl::Layout full;
    for (size_t i = 0; i < hl::kMaxPins; ++i) hl::pin(full, pinOf("playlist", "p" + std::to_string(i)));
    CHECK(full.pins.size() == hl::kMaxPins);
    CHECK(!hl::pin(full, pinOf("playlist", "one-more")));
    hl::Layout r = l;
    hl::reset(r);
    CHECK(r.order.empty() && r.hidden.empty() && r.pins.size() == 2);   // "Varsayılana dön" keeps the pins

    std::printf("customize home: home-layout.json\n");
    l.pins[0].subtitle = "Sanatçı";
    l.pins[0].image = "https://i.scdn.co/image/ab";
    l.pins[0].at = 1764600000;
    bool damaged = true;
    const hl::Layout back = hl::fromJson(hl::toJson(l), &damaged);
    CHECK(!damaged);
    CHECK(back.order == l.order && back.hidden == l.hidden && back.pins.size() == l.pins.size());
    CHECK(back.pins[0].kind == "artist" && back.pins[0].id == "spotify:artist:1" && back.pins[0].name == "Artist" &&
          back.pins[0].subtitle == "Sanatçı" && back.pins[0].image == "https://i.scdn.co/image/ab" && back.pins[0].at == 1764600000);
    const hl::Layout odd = hl::fromJson(R"({"order":["a",1,"b",""],"hidden":"x","pins":[{"k":"album","id":"1"},{"k":"bogus","id":"2"},5]})", &damaged);
    CHECK(damaged);
    CHECK((odd.order == Ids{"a", "b"}));
    CHECK(odd.hidden.empty());
    CHECK(odd.pins.size() == 1 && odd.pins[0].kind == "album");
    CHECK(hl::fromJson("{}", &damaged).pins.empty() && !damaged);
    CHECK(hl::fromJson("not json", &damaged).order.empty() && damaged);

    const fs::path file = dir / L"home-layout.json";
    CHECK(hl::save(l, file));
    CHECK(hl::load(file).order == l.order);
    CHECK(hl::load(dir / L"missing.json").order.empty());
    writeText(dir / L"broken.json", "{\"order\": [");
    CHECK(hl::load(dir / L"broken.json").order.empty());
    CHECK(fs::exists(dir / L"broken.json.bad"));

    std::printf("customize home: the store\n");
    hl::setStoreFile(file);
    CHECK(hl::current().order == l.order);
    int told = 0;
    auto owner = std::make_shared<int>(0);
    hl::subscribe(owner, [&] { ++told; });
    const uint64_t rev = hl::revision();
    hl::update([](hl::Layout& x) { hl::setHidden(x, "recent", true); });
    CHECK(told == 1 && hl::revision() > rev);
    CHECK(hl::load(file).isHidden("recent"));   // saved at once
    // Another account: its own file (empty here); subscribers hear about it.
    hl::setStoreFile(dir / L"other-account.json");
    CHECK(told == 2);
    CHECK(!hl::current().customized() && hl::current().pins.empty());
    owner.reset();   // the page is gone: no more calls
    hl::update([](hl::Layout& x) { hl::setHidden(x, "albums", true); });
    CHECK(told == 2);
    hl::setStoreFile(file);
    CHECK(hl::current().isHidden("recent") && !hl::current().isHidden("albums"));
}

// ---- 2. Snoozed songs -------------------------------------------------------------------------------------------------

int64_t g_now = 1'764'600'000;   // 2025-12-01 (unix seconds); moved by the tests

Track track(std::string id, std::string name, std::vector<ArtistRef> artists, int durationMs = 0) {
    Track t;
    t.id = std::move(id);
    t.name = std::move(name);
    t.artists = std::move(artists);
    t.durationMs = durationMs;
    return t;
}

const ArtistRef kArtist{"spotify:artist:0OdUWJ0sBjDrqHygGUXeCF", "Band of Horses"};
const ArtistRef kArtistMb{"8d2a5a1c-0000-0000-0000-000000000000", "Band of Horses"};

void testSnooze(const fs::path& dir) {
    std::printf("snoozed songs\n");
    sz::setClock([] { return g_now; });
    const fs::path file = dir / L"snoozed.json";
    sz::setStoreFile(file);
    CHECK(sz::empty());
    static int told = 0;   // static: the listener stays registered after this function returns
    sz::onChanged([] { ++told; });
    const uint64_t rev0 = sz::revision();

    const Track funeral = track("spotify:track:4i8wHq3rPMpXnUBDzkClA4", "The Funeral", {kArtist}, 322000);
    CHECK(!sz::isSnoozed(funeral));
    sz::snooze(funeral);
    CHECK(told == 1 && sz::revision() > rev0);
    CHECK(sz::isSnoozed(funeral));
    CHECK(sz::snoozedUntil(funeral) == g_now + 30 * 86'400);
    CHECK(sz::daysLeft(sz::snoozedUntil(funeral), g_now) == 30);
    CHECK(sz::entries().size() == 1 && sz::entries()[0].artists == "Band of Horses" && sz::entries()[0].durationMs == 322000);
    // Another release of the same recording: the same title + first artist (folded) with the duration within 3 s, or
    // from another catalog when a duration is unknown. A live version (another length) is not snoozed.
    CHECK(sz::isSnoozed(track("spotify:track:0000000000000000000001", "THE FUNERAL ", {{"", "band of horses"}}, 323500)));
    CHECK(!sz::isSnoozed(track("spotify:track:0000000000000000000002", "The Funeral", {kArtist}, 401000)));
    CHECK(!sz::isSnoozed(track("spotify:track:0000000000000000000003", "The Funeral", {kArtist}, 0)));   // same catalog
    CHECK(sz::isSnoozed(track("5f1a9d42-0000-0000-0000-000000000000", "The Funeral", {kArtistMb}, 0)));  // MusicBrainz
    CHECK(sz::isSnoozed(track("local:abc", "The Funeral", {{"", "Band of Horses"}}, 0)));                 // a local file
    CHECK(!sz::isSnoozed(track("spotify:track:0000000000000000000004", "The General Specific", {kArtist}, 322000)));
    CHECK(!sz::isSnoozed(track("", "", {})));

    // The skip rule the player gets (app/Radio.cpp: kara liste || snoozed) passes over it; a row picked directly still
    // plays (the player only consults shouldSkip when it picks by itself, covered by playback_test).
    const auto shouldSkip = [](const Track& t) { return sz::isSnoozed(t); };
    CHECK(shouldSkip(funeral));

    // The days left round up: the last hours still say "1 gün".
    g_now += 29 * 86'400 + 3600;
    CHECK(sz::daysLeft(sz::snoozedUntil(funeral), g_now) == 1);
    CHECK(sz::isSnoozed(funeral));
    // Snoozed again before it ends: a fresh 30 days, one entry.
    const int before = told;
    sz::snooze(funeral);
    CHECK(told == before + 1);
    CHECK(sz::entries().size() == 1);
    CHECK(sz::daysLeft(sz::snoozedUntil(funeral), g_now) == 30);

    // The file round trip (another account and back).
    const Track second = track("ytm:track:abcdefghijk", "Is There a Ghost", {{"", "Band of Horses"}}, 180000);
    sz::snooze(second, 7);
    CHECK(sz::daysLeft(sz::snoozedUntil(second), g_now) == 7);
    sz::switchStoreFile(dir / L"other-snoozed.json");
    CHECK(!sz::isSnoozed(funeral) && sz::entries().empty());
    sz::switchStoreFile(file);
    CHECK(sz::isSnoozed(funeral) && sz::isSnoozed(second));
    CHECK(sz::entries().size() == 2 && sz::entries()[0].id == second.id);   // the newest first

    // Expiry: nothing to do while it runs out; prune() drops it from the file and tells the lists.
    g_now += 8 * 86'400;
    CHECK(!sz::isSnoozed(second));
    CHECK(sz::snoozedUntil(second) == 0);
    CHECK(!shouldSkip(second));
    const int beforePrune = told;
    CHECK(sz::prune());
    CHECK(told == beforePrune + 1);
    CHECK(!sz::prune());
    CHECK(readText(file).find("Is There a Ghost") == std::string::npos);
    CHECK(sz::entries().size() == 1);

    // Unsnooze through another release; remove(entry) is exact.
    sz::unsnooze(track("local:xyz", "The Funeral", {{"", "Band of Horses"}}, 0));
    CHECK(!sz::isSnoozed(funeral));
    CHECK(sz::empty());
    sz::snooze(funeral);
    const sz::Entry e = sz::entries()[0];
    sz::remove(e);
    CHECK(sz::empty());

    // Expired entries are not read back; a damaged file is kept as .bad and read as empty.
    sz::snooze(funeral, 1);
    g_now += 2 * 86'400;
    sz::setStoreFile(file);
    CHECK(sz::entries().empty());
    writeText(file, "{\"songs\": {\"oops\": 1}}");
    sz::setStoreFile(file);
    CHECK(sz::empty());
    CHECK(fs::exists(fs::path(file).concat(L".bad")));
    sz::snooze(funeral);   // the next save replaces the damaged file
    sz::setStoreFile(file);
    CHECK(sz::isSnoozed(funeral));
}

// ---- 3. Private session -----------------------------------------------------------------------------------------------

constexpr ps::Recorder kRecorders[] = {ps::Recorder::History,       ps::Recorder::Stats,    ps::Recorder::LibraryRecents,
                                       ps::Recorder::RadioRecents,  ps::Recorder::Scrobble, ps::Recorder::Discord};

bool allRecord() {
    for (const auto r : kRecorders)
        if (!ps::records(r)) return false;
    return true;
}

bool noneRecord() {
    for (const auto r : kRecorders)
        if (ps::records(r)) return false;
    return true;
}

void testPrivate() {
    std::printf("private session\n");
    int64_t now = 1'764'600'000;
    ps::setClock([&] { return now; });
    ps::init(0);
    CHECK(!ps::active());
    CHECK(allRecord());
    static int told = 0;   // static: the listener stays registered after this function returns
    ps::onChanged([] { ++told; });

    // Six hours: every recorder stops, the end time is what Settings keeps.
    ps::start(ps::Ends::AfterHours);
    CHECK(ps::active() && told == 1);
    CHECK(noneRecord());
    CHECK(ps::state().endsAt == now + 6 * 3600);
    CHECK(ps::persistValue() == now + 6 * 3600);
    ps::start(ps::Ends::AfterHours);   // already on: nothing
    CHECK(told == 1);
    // A restart three hours in: it goes on until the same end.
    now += 3 * 3600;
    const int64_t saved = ps::persistValue();
    ps::init(saved);
    CHECK(ps::active() && ps::state().endsAt == saved);
    CHECK(noneRecord());
    // The time is up: recorders record again by themselves; tick() ends it once and tells the listeners.
    now += 3 * 3600;
    CHECK(!ps::active());
    CHECK(allRecord());
    CHECK(ps::tick());
    CHECK(told == 2);
    CHECK(!ps::tick());
    CHECK(ps::persistValue() == 0);

    // "Until the app quits": nothing is kept for the next start.
    ps::toggle(ps::Ends::AtRestart);
    CHECK(ps::active() && ps::state().endsAt == 0 && told == 3);
    now += 48 * 3600;   // it never ends by itself
    CHECK(ps::active() && !ps::tick());
    CHECK(ps::persistValue() == 0);
    ps::init(ps::persistValue());
    CHECK(!ps::active());
    ps::start(ps::Ends::AtRestart);
    ps::toggle(ps::Ends::AtRestart);   // off again
    CHECK(!ps::active() && allRecord());

    // The pure rules: a saved end in the past or more than six hours ahead (a clock that jumped) is not trusted.
    CHECK(!ps::restore(now - 1, now).on);
    CHECK(!ps::restore(now + 6 * 3600 + 60, now).on);
    CHECK(ps::restore(now + 60, now).on);
    const ps::State s = ps::begin(now, ps::Ends::AfterHours);
    for (const auto r : kRecorders) {
        CHECK(!ps::recordsWith(s, r, now + 10));
        CHECK(ps::recordsWith(s, r, now + 6 * 3600));
        CHECK(ps::recordsWith(ps::State{}, r, now));
    }
    CHECK(ps::endsFromSetting("restart") == ps::Ends::AtRestart && ps::endsFromSetting("6h") == ps::Ends::AfterHours &&
          ps::endsFromSetting("") == ps::Ends::AfterHours);
    CHECK(std::string(ps::settingValue(ps::Ends::AtRestart)) == "restart");
    ps::setClock({});
}

// ---- 4. Headphones, Bluetooth and calls -------------------------------------------------------------------------------

const af::Device kSpeakers{L"{0.0.0.00000000}.{speakers}", false};
const af::Device kHeadphones{L"{0.0.0.00000000}.{headphones}", true};
const af::Device kBluetooth{L"{0.0.0.00000000}.{bt-buds}", true};
const af::Device kUsbDac{L"{0.0.0.00000000}.{usb-dac}", false};

void testAudioFocus() {
    std::printf("headphones, bluetooth and calls\n");
    using A = af::Action;
    int64_t t = 1'000'000;
    {
        // Following the default: headphones -> speakers while playing pauses ("becoming noisy").
        af::Rules r;
        r.init(kHeadphones, L"", false);
        CHECK(r.inUse() == kHeadphones.id && r.followsDefault());
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::Pause);
        CHECK(r.pausedFor() == kHeadphones.id);
        // The unplugged device is reported gone right after: already paused, nothing more.
        CHECK(r.deviceState(kHeadphones, false, false, true, t + 200) == A::None);
        // Back, but resuming was not asked for: nothing, and nothing pending any more.
        CHECK(r.defaultChanged(kHeadphones, false, true, t + 60'000) == A::None);
        CHECK(r.pausedFor().empty());
        // Speakers -> headphones, headphones -> Bluetooth buds: plays on.
        r.init(kSpeakers, L"", false);
        CHECK(r.defaultChanged(kHeadphones, true, false, t) == A::None);
        CHECK(r.defaultChanged(kBluetooth, true, false, t) == A::None);
        // Not playing: nothing to pause.
        CHECK(r.defaultChanged(kSpeakers, false, true, t) == A::None);
        // The setting off: plays on through the speakers.
        r.options.pauseOnLoss = false;
        r.init(kBluetooth, L"", false);
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::None);
    }
    {
        // "Yeniden bağlanınca devam et": the same device back within 30 minutes while still paused.
        af::Rules r;
        r.options.resumeOnReturn = true;
        r.init(kBluetooth, L"", false);
        CHECK(r.deviceState(kBluetooth, false, true, false, t) == A::Pause);   // out of range: the device itself went away
        CHECK(r.defaultChanged(kSpeakers, false, true, t + 100) == A::None);   // Windows moves the default after it
        CHECK(r.defaultChanged(kBluetooth, false, true, t + 10 * 60'000) == A::Resume);
        CHECK(r.pausedFor().empty());
        // Too late.
        r.init(kHeadphones, L"", false);
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::Pause);
        CHECK(r.defaultChanged(kHeadphones, false, true, t + 31 * 60'000) == A::None);
        // The user started something else meanwhile: never resumed on our behalf.
        r.init(kHeadphones, L"", false);
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::Pause);
        r.userChangedPlayback();
        CHECK(r.defaultChanged(kHeadphones, false, true, t + 60'000) == A::None);
        // No longer paused (playing again, or stopped): nothing to resume.
        r.init(kHeadphones, L"", false);
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::Pause);
        CHECK(r.defaultChanged(kHeadphones, true, false, t + 60'000) == A::None);
        // Another device coming back does not resume.
        r.init(kHeadphones, L"", false);
        CHECK(r.defaultChanged(kSpeakers, true, false, t) == A::Pause);
        CHECK(r.defaultChanged(kBluetooth, false, true, t + 1000) == A::None);
        CHECK(r.pausedFor() == kHeadphones.id);
    }
    {
        // A device picked in Ayarlar › Ses: the default moving is moot while it is present; it going away pauses (the
        // engine would fall back to the default), it coming back resumes when asked.
        af::Rules r;
        r.options.resumeOnReturn = true;
        r.init(kSpeakers, kHeadphones.id, true);
        CHECK(r.inUse() == kHeadphones.id && !r.followsDefault());
        CHECK(r.defaultChanged(kUsbDac, true, false, t) == A::None);
        CHECK(r.deviceState(kSpeakers, false, true, false, t) == A::None);     // not ours
        CHECK(r.deviceState(kHeadphones, false, true, false, t) == A::Pause);  // ours
        CHECK(r.followsDefault() && r.inUse() == kUsbDac.id);
        CHECK(r.deviceState(kHeadphones, true, false, true, t + 5000) == A::Resume);
        CHECK(r.inUse() == kHeadphones.id);
        // A picked device that is not personal (a USB DAC) unplugged still pauses: the music would move to the speakers.
        r.setPreferred(kUsbDac.id, true);
        CHECK(r.deviceState(kUsbDac, false, true, false, t) == A::Pause);
    }
    {
        // Calls.
        af::Rules r;
        r.init(kSpeakers, L"", false);
        CHECK(r.callStarted(true) == A::None);   // "Hiçbir şey yapma"
        CHECK(r.callEnded(false) == A::None);
        r.options.calls = af::CallMode::Duck;
        CHECK(r.callStarted(true) == A::Duck);
        CHECK(r.callStarted(true) == A::None);   // a second notification: once
        CHECK(r.ducked());
        r.options.calls = af::CallMode::Nothing;   // the setting changed during the call: still undone
        CHECK(r.callEnded(false) == A::Unduck);
        CHECK(r.callEnded(false) == A::None);
        r.options.calls = af::CallMode::Pause;
        CHECK(r.callStarted(false) == A::None);   // not playing: nothing paused, nothing resumed
        CHECK(r.callEnded(true) == A::None);
        CHECK(r.callStarted(true) == A::Pause);
        CHECK(r.pausedForCall());
        CHECK(r.callEnded(true) == A::Resume);
        CHECK(r.callStarted(true) == A::Pause);
        r.userChangedPlayback();                  // the user pressed play during the call
        CHECK(r.callEnded(false) == A::None);
        CHECK(r.callStarted(true) == A::Pause);
        CHECK(r.callEnded(false) == A::None);    // playing again by then: nothing
        CHECK(af::callModeFromSetting("duck") == af::CallMode::Duck && af::callModeFromSetting("pause") == af::CallMode::Pause &&
              af::callModeFromSetting("none") == af::CallMode::Nothing && af::callModeFromSetting("?") == af::CallMode::Nothing);
        CHECK(std::string(af::settingValue(af::CallMode::Duck)) == "duck");
    }
}

} // namespace

#ifdef _WIN32
int wmain() {
#else
int main() {
#endif
    // Per process: parallel runs (several checkouts) must not delete each other's files.
    const fs::path tmp = fs::temp_directory_path() / (L"shadetube_homecontrols_test_" + std::to_wstring(st::testenv::pid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp / L"profile");
    st::testenv::setEnv("SHADETUBE_DATA_DIR", tmp / L"profile");   // never the user's profile
    testLayout(tmp);
    testSnooze(tmp);
    testPrivate();
    testAudioFocus();
    fs::remove_all(tmp, ec);
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
