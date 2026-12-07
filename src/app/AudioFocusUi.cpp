// Headphones, Bluetooth and calls in the app (see AudioFocus.h): the watcher's events on the UI thread, what they do to
// the player, and the rows in Ayarlar › Oynatma.
#include "app/AppContext.h"
#include "app/AudioFocus.h"
#include "app/Features.h"
#include "app/SettingsWidgets.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "player/Player.h"

#include <cmath>
#include <memory>
#ifndef _WIN32
#include <chrono>
#include <cstdlib>
#endif

namespace st::app {

namespace {

using namespace audiofocus;

constexpr float kDuckTo = 0.3f;   // a call lowers the volume to 30 % of what it was

struct FocusState {
    Rules rules;
    std::unique_ptr<Watcher> watcher;
    std::string preferred;     // Settings::outputDeviceId as the watcher knows it
    float duckedFrom = -1;     // the volume before a call lowered it (-1 = not lowered)
    float duckedTo = -1;
    bool acting = false;       // our own pause / play is running (not the user's)
};
FocusState& fs() {
    static FocusState s;
    return s;
}

bool playing() {
    auto* p = ctx().player;
    return p && p->current() && (p->isPlaying() || p->status() == player::Status::Resolving);
}

bool paused() {
    auto* p = ctx().player;
    return p && p->current() && p->status() == player::Status::Paused;
}

// A cast device plays (app/Casting): headphones, the default output and calls concern this PC's sound, so the rules see
// nothing playing or paused here and the device is left alone (not paused, its volume not lowered).
bool casting() {
    auto* p = ctx().player;
    return p && p->remoteOutput();
}
bool playingHere() { return !casting() && playing(); }
bool pausedHere() { return !casting() && paused(); }

void applyOptions() {
    auto& o = fs().rules.options;
    const auto& s = Settings::get();
    o.pauseOnLoss = s.pauseOnDeviceLoss;
    o.resumeOnReturn = s.resumeOnDeviceReturn;
    o.calls = callModeFromSetting(s.callAction);
    if (fs().watcher) fs().watcher->setOptOut(o.calls != CallMode::Nothing);
}

void unduck() {
    auto& f = fs();
    if (f.duckedFrom < 0) return;
    if (casting()) return;   // setVolume() would be the device's: this PC's volume comes back once it plays here again
    // Only when nobody touched the volume during the call (a change of the user's own wins).
    if (auto* p = ctx().player; p && std::abs(Settings::get().volume - f.duckedTo) < 0.005f) p->setVolume(f.duckedFrom);
    f.duckedFrom = f.duckedTo = -1;
}

void act(Action a, bool call) {
    auto* p = ctx().player;
    if (!p || a == Action::None) return;
    ST_LOG_INFO("audiofocus", "{} ({})", actionName(a), call ? "call" : "output device");
    auto& f = fs();
    switch (a) {
    case Action::Pause:
        f.acting = true;
        p->pause();
        f.acting = false;
        toast(call ? tr(L"Arama başladı: çalma duraklatıldı") : tr(L"Ses aygıtı ayrıldı: çalma duraklatıldı"));
        break;
    case Action::Resume:
        // A moment later: the engine first moves its stream to the device that came back (audio/WasapiOutput), so
        // nothing plays on the speakers on the way.
#ifdef _WIN32
        SetTimer(nullptr, 0, call ? 600 : 1500, [](HWND, UINT, UINT_PTR id, DWORD) {
            KillTimer(nullptr, id);
            if (!pausedHere()) return;
            fs().acting = true;
            ctx().player->play();
            fs().acting = false;
        });
#else
        Dispatcher::postDelayed(std::chrono::milliseconds(call ? 600 : 1500), [] {
            if (!pausedHere()) return;
            fs().acting = true;
            ctx().player->play();
            fs().acting = false;
        });
#endif
        break;
    case Action::Duck:
        if (f.duckedFrom < 0 && !casting()) {
            f.duckedFrom = Settings::get().volume;
            f.duckedTo = f.duckedFrom * kDuckTo;
            p->setVolume(f.duckedTo);
        }
        break;
    case Action::Unduck: unduck(); break;
    default: break;
    }
}

void handle(const Watcher::Event& e) {
    auto& r = fs().rules;
    applyOptions();
    const int64_t now = steadyMs();
    switch (e.kind) {
    case Watcher::Event::Kind::Init: r.init(e.device, toWide(fs().preferred), e.active); break;
    case Watcher::Event::Kind::DefaultChanged: act(r.defaultChanged(e.device, playingHere(), pausedHere(), now), false); break;
    case Watcher::Event::Kind::StateChanged: act(r.deviceState(e.device, e.active, playingHere(), pausedHere(), now), false); break;
    case Watcher::Event::Kind::CallStarted: act(r.callStarted(playingHere()), true); break;
    case Watcher::Event::Kind::CallEnded: act(r.callEnded(pausedHere()), true); break;
    }
}

// Dev (SHADETUBE_AUDIOFOCUS_DEMO, docs 5.4): fake events a few seconds after start, through the same path as the real
// ones: "unplug" = headphones in use, then the default moves to speakers; "call" = a call starts (and ends 6 s later).
#ifdef _WIN32
void startDemo() {
    wchar_t buf[32] = {};
    if (GetEnvironmentVariableW(L"SHADETUBE_AUDIOFOCUS_DEMO", buf, 32) == 0) return;
    SetTimer(nullptr, 0, 4000, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        wchar_t what[32] = {};
        GetEnvironmentVariableW(L"SHADETUBE_AUDIOFOCUS_DEMO", what, 32);
        if (std::wstring(what) == L"call") {
            handle({Watcher::Event::Kind::CallStarted, {}, false});
            SetTimer(nullptr, 0, 6000, [](HWND, UINT, UINT_PTR id2, DWORD) {
                KillTimer(nullptr, id2);
                handle({Watcher::Event::Kind::CallEnded, {}, false});
            });
            return;
        }
        fs().preferred.clear();
        handle({Watcher::Event::Kind::Init, {L"demo:headphones", true}, false});
        handle({Watcher::Event::Kind::DefaultChanged, {L"demo:speakers", false}, true});
    });
}
#else
void startDemo() {
    const char* demo = std::getenv("SHADETUBE_AUDIOFOCUS_DEMO");
    if (!demo || !*demo) return;
    const bool call = std::string(demo) == "call";
    Dispatcher::postDelayed(std::chrono::seconds(4), [call] {
        if (call) {
            handle({Watcher::Event::Kind::CallStarted, {}, false});
            Dispatcher::postDelayed(std::chrono::seconds(6), [] { handle({Watcher::Event::Kind::CallEnded, {}, false}); });
            return;
        }
        fs().preferred.clear();
        handle({Watcher::Event::Kind::Init, {L"demo:headphones", true}, false});
        handle({Watcher::Event::Kind::DefaultChanged, {L"demo:speakers", false}, true});
    });
}
#endif

} // namespace

void initAudioFocus() {
    auto& f = fs();
    applyOptions();
    f.preferred = Settings::get().outputDeviceId;
    f.watcher = std::make_unique<Watcher>([](const Watcher::Event& e) { Dispatcher::post([e] { handle(e); }); }, toWide(f.preferred),
                                          f.rules.options.calls != CallMode::Nothing);
    // Started or paused by someone else (a click, the keyboard, a remote): nothing is resumed on our behalf any more.
    ctx().playerChangedHooks.push_back([] {
        if (!fs().acting && playing()) fs().rules.userChangedPlayback();
        // Back from a cast device: a call that ended meanwhile gives this PC its volume back; one still going lowers it.
        auto& f = fs();
        if (casting()) return;
        if (f.duckedFrom >= 0 && !f.rules.ducked()) unduck();
        else if (f.duckedFrom < 0 && f.rules.ducked()) act(Action::Duck, true);
    });
    // Ayarlar › Ses picked another output device: the watcher follows it (checked with the other housekeeping).
    ctx().housekeepingHooks.push_back([] {
        auto& s = fs();
        if (s.preferred != Settings::get().outputDeviceId && s.watcher) {
            s.preferred = Settings::get().outputDeviceId;
            s.watcher->setPreferred(toWide(s.preferred));
        }
    });
    // Exit: a call's lowered volume is not what gets saved; the watcher thread ends while COM is up.
    ctx().persistHooks.push_back([] {
        auto& s = fs();
        if (s.duckedFrom >= 0 && std::abs(Settings::get().volume - s.duckedTo) < 0.005f) Settings::get().volume = s.duckedFrom;
        s.watcher.reset();
    });
    startDemo();
}

void buildAudioFocusRows(ui::Column* c, const std::function<void()>&) {
    settingsSubheading(c, tr(L"Kulaklık ve aramalar"));
    settingsToggle(c, tr(L"Kulaklık çıkınca duraklat"),
                   tr(L"Kulaklık çıkarılınca, Bluetooth aygıtının bağlantısı kopunca ya da çalan ses aygıtı kaybolunca müzik "
                      L"hoparlörden sürmez, duraklar."),
                   Settings::get().pauseOnDeviceLoss, [](bool v) { Settings::get().pauseOnDeviceLoss = v; });
    settingsToggle(c, tr(L"Yeniden bağlanınca devam et"),
                   tr(L"Aynı aygıt 30 dakika içinde geri gelirse çalma kaldığı yerden sürer (bu arada başka bir şey "
                      L"çalmadıysan)."),
                   Settings::get().resumeOnDeviceReturn, [](bool v) { Settings::get().resumeOnDeviceReturn = v; });
#ifdef __APPLE__
    return;   // AudioFocus_mac: macOS tells apps of no calls, so there is nothing to choose
#endif
    if (!features::outputDevice) return;   // Android: calls take its audio focus (Media.java), the music pauses
#ifdef _WIN32
    auto* row = c->add<SettingRow>(tr(L"Aramalarda"),
                                   tr(L"Teams, Zoom ya da Discord'da bir arama başlayınca. Windows aramaları yalnızca Ses › "
                                      L"İletişim ayarı \"Hiçbir şey yapma\" değilken bildirir."));
#else   // AudioFocus_linux: a stream with the "phone" role is a call
    auto* row = c->add<SettingRow>(tr(L"Aramalarda"),
                                   tr(L"Bir arama başlayınca. Yalnızca sesini arama olarak işaretleyen uygulamalar fark edilir "
                                      L"(PulseAudio / PipeWire'da \"phone\" rolü)."));
#endif
    const auto mode = callModeFromSetting(Settings::get().callAction);
    auto* seg = row->control<Segmented>(300.f, std::vector<std::wstring>{tr(L"Hiçbir şey yapma"), tr(L"Sesi kıs"), tr(L"Duraklat")},
                                        mode == CallMode::Duck ? 1 : mode == CallMode::Pause ? 2 : 0);
    seg->onChange = [](int i) {
        Settings::get().callAction = settingValue(i == 1 ? CallMode::Duck : i == 2 ? CallMode::Pause : CallMode::Nothing);
        Settings::get().markDirty();
        applyOptions();
    };
}

} // namespace st::app
