#include "app/App.h"
#include "app/MaxCheck.h"
#include "app/MaxTracks.h"

#ifndef _WIN32
#include "app/WinCompat_linux.h"   // the Win32 names of the dev switches (GetEnvironmentVariableW...)

#include <gio/gio.h>
#include <gtk/gtk.h>   // Android: src/core/android/gtk/gtk.h
#ifdef __ANDROID__
#include "core/Android.h"
#endif
#include <malloc.h>
#include <cstring>
#endif

#include "app/Accounts.h"
#include "app/AudiobookUi.h"
#include "app/CommandPalette.h"
#include "app/Commands.h"
#include "app/Display.h"
#include "app/InternetRadio.h"
#include "app/JamInvite.h"
#include "app/LinkOpener.h"
#include "app/LyricsService.h"
#include "app/LoginWindow.h"
#include "app/MatchPicker.h"
#include "app/MemDemo.h"
#include "app/NowPlaying.h"
#include "app/OverlayDemo.h"
#include "app/PageWidgets.h"
#include "app/Pages.h"
#include "app/PodcastUi.h"
#include "app/Preview.h"
#include "app/HomeCustomize.h"
#include "app/PrivateSession.h"
#include "app/Router.h"
#include "app/RuleListsPage.h"
#include "app/Shell.h"
#include "app/SmartShuffle.h"
#include "app/Smtc.h"
#ifdef __APPLE__
#include "app/MacMenu.h"
#endif
#include "app/Social.h"
#include "app/Source.h"
#include "app/SongNotification.h"
#include "app/ThemeStudio.h"
#include "app/Together.h"
#include "catalog/TrackKind.h"
#include "core/CrashHandler.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/MemoryStats.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Settings.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"
#include "gfx/Device.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "player/AudioCache.h"
#include "ui/Micro.h"
#include "ui/Popups.h"
#include "ui/Window.h"
#include "ytmusic/YtMusic.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>

#ifndef _WIN32
#include "app/Installer.h"   // launch (restart)
#include "app/Instance.h"    // a second launch's activate / link / command (GtkApplication)

#include <unistd.h>
#endif

namespace st::app {

using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {
constexpr int kHotkeyPlay = 1, kHotkeyNext = 2, kHotkeyPrev = 3, kHotkeyStop = 4;

// A station as the media flyout and Discord show it: the song it announces (ICY "Artist - Title") with the station
// as the artist, else the station itself (its artist line is "Country · genres").
catalog::Track liveDisplay(const catalog::Track& station, const std::wstring& song) {
    if (song.empty()) return station;
    catalog::Track t = station;
    t.name = toUtf8(song);
    t.artists = {{"", station.name}};
    t.album.name = station.name;
    return t;
}

} // namespace

#ifdef _WIN32
bool systemUsesLightTheme() {
    DWORD value = 1, size = sizeof value;
    const LSTATUS st = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                                    L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size);
    return st != ERROR_SUCCESS || value != 0;   // no value: Windows' default app mode is light
}
#else
namespace {
// The desktop's interface settings (GNOME and the desktops that follow its schema): null when not installed.
GSettings* interfaceSettings() {
    static GSettings* settings = [] () -> GSettings* {
        GSettingsSchemaSource* source = g_settings_schema_source_get_default();
        GSettingsSchema* schema = source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : nullptr;
        if (!schema) return nullptr;
        const bool usable = g_settings_schema_has_key(schema, "color-scheme");
        g_settings_schema_unref(schema);
        return usable ? g_settings_new("org.gnome.desktop.interface") : nullptr;
    }();
    return settings;
}
} // namespace

// Linux: the desktop's color scheme ("prefer-dark" / "prefer-light"); its "default", or no such setting: GTK's own
// dark preference or a dark theme name; otherwise light (as Windows' default app mode).
bool systemUsesLightTheme() {
#ifdef __ANDROID__
    return !android::callBool("isNightMode", "()Z");   // Android: the system's dark theme (Configuration.uiMode)
#endif
    if (GSettings* s = interfaceSettings()) {
        gchar* scheme = g_settings_get_string(s, "color-scheme");
        const bool dark = scheme && std::strcmp(scheme, "prefer-dark") == 0;
        const bool light = scheme && std::strcmp(scheme, "prefer-light") == 0;
        g_free(scheme);
        if (dark || light) return light;
    }
    if (GtkSettings* gs = gtk_settings_get_default()) {
        gboolean preferDark = FALSE;
        gchar* name = nullptr;
        g_object_get(gs, "gtk-application-prefer-dark-theme", &preferDark, "gtk-theme-name", &name, nullptr);
        const bool darkName = name && std::strstr(name, "-dark") != nullptr;
        g_free(name);
        if (preferDark || darkName) return false;
    }
    return true;
}
#endif

bool resolveLightTheme(ThemeMode mode) {
    switch (mode) {
    case ThemeMode::Light: return true;
    case ThemeMode::System: return systemUsesLightTheme();
    case ThemeMode::Dark: break;
    }
    return false;
}

App::App(LaunchOptions options) : options_(std::move(options)) {
    startedAt_ = ui::frame::realNow();
    YoutubeExplode::YoutubeClientOptions yto;
    yto.httpClient = http::client();
    yto.language = i18n::code();
    yto.region = Settings::get().region;
    // Max quality (youtube/PremiumSession): manifests asked with the YouTube Music sign-in, their URL cipher solved by
    // QuickJS (youtube/JsEngine). Both stay idle unless Max is chosen and the sign-in is usable (syncPremium).
    premium_ = std::make_shared<youtube::PremiumSession>();
    jsEngine_ = std::make_shared<youtube::QuickJsEngine>();
    jsEngine_->gate = [p = premium_] { return p->active(); };
    yto.jsEngine = jsEngine_;
    yto.signedInHeaders = [p = premium_](const std::string& origin) { return p->headers(origin); };
    yto.onSignedInFallback = [p = premium_](const std::string& videoId, const std::string& why) {
        p->noteFallback(why);
        ST_LOG_WARN("youtube", "Max: the signed-in manifest of {} fell back to the anonymous one: {}", videoId, why);
    };
    matcher_ = std::make_unique<youtube::MatchService>(YoutubeExplode::YoutubeClient(yto));
    matcher_->setPremium(premium_);
    // Song cache: read on a worker right away (a play before that loads it on its own worker).
    audioCache_ = std::make_unique<player::AudioCache>(paths::cacheDir() / L"audio");
    audioCache_->setLimit(int64_t{Settings::get().audioCacheMb} << 20);
    background(Priority::Low, [cache = audioCache_.get()] { cache->load(); });
    player_ = std::make_unique<player::Player>(*matcher_);
    player_->setCache(audioCache_.get());
    // YouTube Music (the open catalog's other choice) talks through the same YouTube session as playback.
    ytm::setClient(matcher_->client());
    source::applyOpenCatalog();

    auto& c = ctx();
    c.matcher = matcher_.get();
    c.player = player_.get();
    c.audioCache = audioCache_.get();
    c.themeOverride = options_.theme;   // main.cpp already loaded the palette for it
    c.applyTheme = [this] { applyTheme(); };
    c.restartApp = [this] { restart(); };
    c.quitApp = [this] { quit(); };

    // Scrobbling (Last.fm / ListenBrainz) + Discord Rich Presence. Created before showShell(): restoreSession()
    // notifies the player there, which already syncs Discord; SettingsPage may also be the start route.
    scrobbler_ = std::make_unique<Scrobbler>();
    scrobbler_->load();
    scrobbler_->enabled = Settings::get().scrobbleEnabled;
    c.scrobbler = scrobbler_.get();
    // The YouTube Music history (issue #3): the same "really listened" moment as the scrobbles, for the song's YouTube
    // video. The scrobbler already leaves out radio, podcasts and private sessions (onStopped below).
    ytmHistory_ = std::make_unique<YtmHistory>();
    ytmHistory_->load();
    ytmHistory_->enabled = Settings::get().ytmHistoryEnabled;
    c.ytmHistory = ytmHistory_.get();
    c.applyQuality = [this] { syncPremium(); };
    syncPremium();
    // Songs that played with a Premium stream get the lists' MAX badge (app/MaxTracks).
    maxtracks::load();
    // A song played in Maksimum with its signed-in manifest says it: a Premium stream marks it (with its video), none
    // (after MatchService looked at its other candidates) takes a stale mark away.
    c.playerChangedHooks.push_back([this] {
        const auto* t = player_ ? player_->current() : nullptr;
        const auto match = player_ ? player_->currentMatch() : std::nullopt;
        if (!t || !match || match->videoId.empty()) return;
        const auto& s = player_->currentStream();
        if (youtube::isPremiumItag(s.itag)) {
            maxtracks::note(t->id, match->videoId);
        } else if (s.itag > 0 && s.source == "youtube" && premium_ && premium_->active() && !premium_->refused() &&
                   match->premiumChecked > 0 && maxtracks::has(t->id)) {
            maxtracks::noteNone(t->id, match->premiumChecked);
        }
    });
    c.housekeepingHooks.push_back([] { maxtracks::save(); });
    c.persistHooks.push_back([] { maxtracks::save(); });
    // A "Maksimum'u kontrol et" the last run left: kept at exit, continued shortly after startup (app/MaxCheck).
    c.persistHooks.push_back([] { maxcheck::persist(); });
    Dispatcher::postDelayed(std::chrono::seconds(5), [] { maxcheck::resume(); });
    scrobbler_->onListened = [this](const ScrobbleTrack& t, int64_t) { reportYtmHistory(t); };
    discord_ = std::make_unique<DiscordRpc>();
    c.discord = discord_.get();
    c.syncDiscord = [this] { syncDiscord(); };
#ifdef _WIN32
    c.applyTrayIcon = [this] {
        if (tray_) tray_->setMono(Settings::get().trayIconMono);
    };
#endif

    const auto& s = Settings::get();
    ui::WindowOptions wo;
    wo.title = L"ShadeTube";
    wo.width = s.window.width;
    wo.height = s.window.height;
    // -1, -1 = never saved (first start: centered). A monitor left of / above the primary one has negative
    // coordinates; ui::Window keeps any saved rect inside a monitor's work area (one that was unplugged, too).
    const bool savedPos = !(s.window.x == -1 && s.window.y == -1);
    wo.x = savedPos ? s.window.x : CW_USEDEFAULT;
    wo.y = savedPos ? s.window.y : CW_USEDEFAULT;
    wo.maximized = s.window.maximized;
    wo.zoom = static_cast<float>(display::snapZoom(s.uiZoom)) / 100.f;   // "Arayüz ölçeği" (app/Display)
    wo.backdrop = s.micaBackdrop;   // Ayarlar › Görünüm › Mica arka plan (Windows 11)
    // Its own corners follow Ayarlar › Görünüm › Köşe yuvarlaklığı (with the custom chrome Windows 11 would leave them
    // square otherwise).
    wo.themeCorners = true;
    // Dev: SHADETUBE_WINDOW_SIZE=412x914 opens the window at that size (DIPs), any size allowed: the phone layout
    // (Shell's compact mode) on a desktop.
    if (wchar_t v[32] = {}; GetEnvironmentVariableW(L"SHADETUBE_WINDOW_SIZE", v, 32) > 0) {
        int w = 0, h = 0;
        if (swscanf_s(v, L"%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            wo.width = w, wo.height = h, wo.minWidth = std::min(w, 320), wo.minHeight = std::min(h, 480);
            wo.maximized = false;
        }
    }
    window_ = std::make_unique<ui::Window>(wo);
    c.window = window_.get();
    // The phone layout from the first page on (Shell::layout switches it when the window's width crosses 600 DIPs).
#ifdef __ANDROID__
    gfx::metrics::setCompact(android::callBool("isPhone", "()Z"));
#else
    gfx::metrics::setCompact(window_->clientRect().w < 600);
#endif
#ifdef _WIN32
    // A second launch (main.cpp) posts this to bring the running instance back from the tray / mini player.
    activateMsg_ = RegisterWindowMessageW(kActivateMessage);
    if (activateMsg_) ChangeWindowMessageFilterEx(window_->hwnd(), activateMsg_, MSGFLT_ALLOW, nullptr);
    // Shell identity (AppUserModelID + pinning properties) before anything binds to the window (SMTC below), the
    // commands of jump-list tasks started while this instance runs, and the taskbar thumbnail buttons.
    winshell::setWindowIdentity(window_->hwnd());
    commandMsg_ = RegisterWindowMessageW(winshell::kCommandMessage);
    if (commandMsg_) ChangeWindowMessageFilterEx(window_->hwnd(), commandMsg_, MSGFLT_ALLOW, nullptr);
    // A shadetube: link a second launch hands over (main.cpp, jam::forwardOpenLink).
    ChangeWindowMessageFilterEx(window_->hwnd(), WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    thumbBar_ = std::make_unique<winshell::ThumbBar>(window_->hwnd());
    thumbBar_->onCommand = [this](winshell::Command cmd) {
        songnotify::noteMediaControl();   // the thumbnail above the button shows the song
        runCommand(cmd);
    };
    windowIcon_ = std::make_unique<winshell::WindowIcon>(window_->hwnd());
#else
    // Linux: a second launch arrives through the GtkApplication (app/Instance); the desktop file names the app and its
    // icon; no taskbar buttons.
#endif
    // Keyboard shortcut actions only App can carry out (its windows); the rest are app/Commands' own.
    commands::setHandler("now-playing", [this] {
        if (!shell_ || !ctx().toggleNowPlaying) return false;
        ctx().toggleNowPlaying(!shell_->nowPlaying());
        return true;
    });
    // "Birlikte dinle" side panel (app/Together): open / close; it takes the queue's slot.
    commands::setHandler("listen-together", [this] {
        if (!shell_) return false;
        const bool on = !shell_->jamOpen();
        if (on && shell_->nowPlaying()) shell_->setNowPlaying(false);
        shell_->setJamOpen(on);
        if (on && Settings::get().friendActivityOpen) {
            Settings::get().friendActivityOpen = false;
            Settings::get().markDirty();
        }
        window_->invalidate();
        return true;
    });
    // Ctrl+B: the sidebar's icon rail (saved; the edge drag does the same).
    commands::setHandler("toggle-sidebar", [this] {
        if (!shell_) return false;
        shell_->setSidebarCollapsed(!shell_->sidebarCollapsed());
        return true;
    });
    commands::setHandler("mini-player", [this] {
        if (mini_) closeMini();
        else openMini();
        return true;
    });
    // Mini player modes (Ctrl+1 / 2 / 3): the open mini player switches, otherwise it opens in that mode.
    auto miniMode = [this](mini::Mode m) {
        return [this, m] {
            if (mini_) {
                mini_->setMode(m);
                return true;
            }
            Settings::get().miniMode = mini::modeId(m);
            Settings::get().markDirty();
            openMini();
            return true;
        };
    };
    commands::setHandler("mini-strip", miniMode(mini::Mode::Strip));
    commands::setHandler("mini-square", miniMode(mini::Mode::Square));
    commands::setHandler("mini-wide", miniMode(mini::Mode::Wide));
    commands::setHandler("mini-on-top", [this] {   // Ctrl+T
#ifndef _WIN32
        return false;   // GTK 4 cannot keep a window above the others: nothing to switch
#else
        const bool on = !(mini_ ? mini_->onTop() : Settings::get().miniOnTop);
        if (mini_) {
            mini_->setOnTop(on);
        } else {
            Settings::get().miniOnTop = on;
            Settings::get().markDirty();
        }
        toast(on ? tr(L"Mini oynatıcı her zaman üstte") : tr(L"Mini oynatıcı artık üstte kalmıyor"));
        return true;
#endif
    });
    commands::setHandler("show-window", [this] {
        // Global hotkey: the main window in front -> away (tray when it works, else minimized); otherwise bring the
        // app back (the mini player while it is open).
#ifdef _WIN32
        const HWND h = window_->hwnd();
        const bool inFront = IsWindowVisible(h) && !IsIconic(h) && GetForegroundWindow() == h;
#else
        const bool inFront = window_->isShown() && !window_->isMinimized() && window_->isActive();
#endif
        if (!mini_ && inFront) {
            if (tray_ && tray_->added()) hideMainToTray();
            else window_->minimize();
        } else {
            activate();
        }
        return true;
    });
#ifdef _WIN32
    commands::initGlobalHotkeys(window_->hwnd());
#else
    commands::initGlobalHotkeys(window_.get());
#endif
    // Tooltips made with commands::keyTip name the action's current key (every window: the mini player's too).
    ui::Window::setTooltipHintResolver([](std::string_view id) { return commands::shortcutHint(id); });

    window_->onKey = [this](const ui::KeyEvent& e) { return handleKey(e); };
    window_->onCtrlWheel = [](float delta) { return display::onCtrlWheel(delta); };   // zoom
    display::scheduleKeysDemo();   // SHADETUBE_KEYS_DEMO (dev)
    overlaydemo::schedule();       // SHADETUBE_OVERLAY_DEMO (dev)
    accounts::scheduleDemo();      // SHADETUBE_ACCOUNT_DEMO (dev)
    // SHADETUBE_MEM_DEMO (dev): scripted memory measurements (app/MemDemo).
    memdemo::schedule({[this] { hideMainToTray(); }, [this] { mini_ ? closeMini() : showMain(); }, [this] { openMini(); },
                       [this] { closeMini(); }, [this] { trimMemory(); }, [this] { quit(); },
                       [this] { return mini_ ? mini_->window() : nullptr; }});
#ifndef _WIN32
    // Its frame times: GTK draws the frames (Windows' loop below times its own render() calls).
    window_->onFramePainted = [](double cpuMs) { memdemo::noteFrame(cpuMs); };
#endif
    window_->onNavButton = [this](ui::MouseButton b) {
        if (!ctx().router) return;
        if (b != ui::MouseButton::Back) {
            ctx().router->forward();
            return;
        }
#ifdef __ANDROID__
        // The back gesture: Now Playing, then an open panel, then the page history; on the first page the app goes to
        // the background (it keeps playing), as Android apps do.
        if (shell_ && shell_->nowPlaying()) return ctx().toggleNowPlaying(false);
        if (shell_ && shell_->jamOpen()) return shell_->setJamOpen(false);
        if (shell_ && shell_->friendsOpen()) return shell_->setFriendsOpen(false);
        if (shell_ && shell_->queueOpen()) return shell_->setQueueOpen(false);
        if (!ctx().router->canBack()) return window_->minimize();
#endif
        ctx().router->back();
    };
    window_->onMinimizeChanged = [this](bool minimized) {
        // Release GPU memory we can rebuild cheaply while nobody is looking.
        if (minimized) trimMemory();
    };
    window_->onCloseRequested = [this] {
        saveMainPlacement();
        // "Kapatınca sistem tepsisine küçült": keep playing in the background. Only with a working tray icon,
        // otherwise the hidden window could not be brought back.
        if (Settings::get().closeToTray && tray_ && tray_->added()) {
            hideMainToTray();
            return;
        }
        quit();
    };
#ifdef _WIN32
    window_->onMessage = [this](UINT msg, WPARAM wp, LPARAM lp) {
        if (thumbBar_ && thumbBar_->handleMessage(msg, wp, lp)) return;
        if (activateMsg_ && msg == activateMsg_) {
            postActivate();
            return;
        }
        if (commandMsg_ && msg == commandMsg_) {
            postCommand(static_cast<winshell::Command>(wp));
            return;
        }
        if (msg == WM_COPYDATA) {   // a link from a second launch: opened outside this message
            if (std::wstring link = jam::openLinkFromCopyData(reinterpret_cast<const void*>(lp)); !link.empty())
                Dispatcher::post([this, ref = life_.ref(), link = std::move(link)] {
                    if (ref.expired()) return;
                    activate();
                    openLink(links::parse(std::wstring_view(link)));
                });
            return;
        }
        if (msg == WM_ENDSESSION && wp) {   // logoff / shutdown: the process may end right after this message
            persist();
            return;
        }
        if (msg == WM_DPICHANGED) {   // the window icons at the new DPI's sizes (outside the message)
            Dispatcher::post([this, ref = life_.ref()] {
                if (!ref.expired() && windowIcon_) windowIcon_->apply(iconRgb_);
            });
            return;
        }
        // Windows' animation effects switched (Accessibility › Visual effects): the seek wave and the
        // micro-interactions follow at once (ui::motion::systemAnimations is cached).
        if (msg == WM_SETTINGCHANGE && wp == SPI_SETCLIENTAREAANIMATION) {
            ui::motion::refreshSystemAnimations();
            if (ctx().window) ctx().window->invalidate();
        }
        // Windows' light/dark app mode changed (also broadcast to hidden windows, so this works from the tray).
        // Windows sends a burst of these: applyTheme() is idempotent and runs outside the message.
        if (msg == WM_SETTINGCHANGE && lp && CompareStringOrdinal(reinterpret_cast<LPCWSTR>(lp), -1, L"ImmersiveColorSet", -1, TRUE) == CSTR_EQUAL) {
            winshell::refreshJumpList();   // task icons follow Windows' own mode, whatever the app theme is
            if (themeMode() == ThemeMode::System)
                Dispatcher::post([this, ref = life_.ref()] {
                    if (!ref.expired()) applyTheme();
                });
            return;
        }
        if (msg == WM_HOTKEY && commands::handleHotkey(wp)) return;   // a global shortcut (Ayarlar › KLAVYE)
        if (msg == WM_HOTKEY && ctx().player) {
            switch (static_cast<int>(wp)) {
            case kHotkeyPlay: ctx().player->togglePause(); break;
            case kHotkeyNext: ctx().player->next(); break;
            case kHotkeyPrev: ctx().player->previous(); break;
            case kHotkeyStop: ctx().player->pause(); break;
            default: break;
            }
        }
    };
#else
    // The desktop's animations switched (gtk-enable-animations): the seek wave and the micro-interactions follow at once.
    if (GtkSettings* gs = gtk_settings_get_default())
        g_signal_connect(gs, "notify::gtk-enable-animations", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer) {
                             ui::motion::refreshSystemAnimations();
                             if (ctx().window) ctx().window->invalidate();
                         }),
                         nullptr);
    // The desktop's light / dark switch while ShadeTube runs (Windows: WM_SETTINGCHANGE "ImmersiveColorSet").
    if (GSettings* s = interfaceSettings())
        g_signal_connect(s, "changed::color-scheme", G_CALLBACK(+[](GSettings*, gchar*, gpointer self) {
                             if (themeMode() == ThemeMode::System) static_cast<App*>(self)->applyTheme();
                         }),
                         this);
    if (GtkSettings* gs = gtk_settings_get_default())
        g_signal_connect(gs, "notify::gtk-application-prefer-dark-theme", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer self) {
                             if (themeMode() == ThemeMode::System) static_cast<App*>(self)->applyTheme();
                         }),
                         this);
#endif
    // System Media Transport Controls: the Windows media flyout, the lock screen and the hardware media keys.
    smtc_ = std::make_unique<Smtc>();
    smtc_->onButton = [this](Smtc::Button b) {
        if (!player_) return;
        songnotify::noteMediaControl();   // Windows' media overlay shows the song: no notification of ours
        switch (b) {
        case Smtc::Button::Play: player_->play(); break;
        case Smtc::Button::Pause:
        case Smtc::Button::Stop: player_->pause(); break;
        case Smtc::Button::Next: player_->next(); break;
        case Smtc::Button::Previous: player_->previous(); break;
        }
    };
    smtc_->onSeek = [this](int64_t ms) {
        if (player_) player_->seek(ms);
    };
    // MPRIS (Linux) also lets the desktop set these and asks to show / quit / open a link; SMTC has none of them, so on
    // Windows they never fire.
    smtc_->onVolume = [this](double v) {
        if (player_) player_->setVolume(static_cast<float>(v));
    };
    smtc_->onShuffle = [this](bool on) {
        if (player_ && on != player_->shuffle()) smartshuffle::setMode(on ? smartshuffle::Mode::Shuffle : smartshuffle::Mode::Off);
    };
    smtc_->onLoop = [this](Smtc::Loop l) {
        if (player_) player_->setRepeat(l == Smtc::Loop::Track ? RepeatMode::One : l == Smtc::Loop::Playlist ? RepeatMode::All : RepeatMode::Off);
    };
    smtc_->onRaise = [this] { activate(); };
    smtc_->onQuit = [this] { quit(); };
    smtc_->onOpenUri = [this](const std::string& uri) {
        activate();
        openLink(links::parse(std::wstring_view(toWide(uri))));
    };
    // With SMTC, Windows routes the media keys to the current media session. A RegisterHotKey on the same keys
    // would swallow them before SMTC sees them (and steal them from every other player), so the global hotkeys
    // are only a fallback when SMTC is unavailable.
#ifdef _WIN32
    if (!smtc_->init(window_->hwnd())) {
        mediaHotkeys_ = true;
        RegisterHotKey(window_->hwnd(), kHotkeyPlay, MOD_NOREPEAT, VK_MEDIA_PLAY_PAUSE);
        RegisterHotKey(window_->hwnd(), kHotkeyNext, MOD_NOREPEAT, VK_MEDIA_NEXT_TRACK);
        RegisterHotKey(window_->hwnd(), kHotkeyPrev, MOD_NOREPEAT, VK_MEDIA_PREV_TRACK);
        RegisterHotKey(window_->hwnd(), kHotkeyStop, MOD_NOREPEAT, VK_MEDIA_STOP);
    }
#else
    smtc_->init(nullptr);   // MPRIS on the session bus: the desktop's media keys and controls
#endif
#ifdef __APPLE__
    mac::installMenu();     // ⌘Q, ⌘, ⌘H, ⌘M (GTK sets up no menu bar without a registered application)
#endif

#ifndef _WIN32
    // Linux: a second launch reaches this one through the GtkApplication (app/Instance, main_linux.cpp) instead of
    // WM_COPYDATA / the registered messages: the window comes back, its link opens, its command runs.
    instance::setHandlers({[this] { activate(); },
                           [this](const std::wstring& link) {
                               activate();
                               openLink(links::parse(std::wstring_view(link)));
                           },
                           [this](const std::wstring& name) {
                               if (const auto cmd = winshell::parseCommand(name); cmd != winshell::Command::None) postCommand(cmd);
                           }});
#endif

    gfx::ImageCache::get().onLoaded = [this] {
        window_->invalidate();
        if (mini_) mini_->window()->invalidate();
    };
    c.showMatchPicker = [](const catalog::Track& t) { showMatchPicker(t); };
    c.openMiniPlayer = [this] { openMini(); };

    // Notification-area icon for the whole app lifetime (see Tray.h for why it is not only shown while hidden).
    tray_ = std::make_unique<Tray>(!gfx::Theme::get().isLight());
    tray_->onActivate = [this] { activate(); };
    tray_->menuState = [this] {
        Tray::MenuState ms;
        ms.hasTrack = player_ && player_->current();
        // Resolving counts as playing (same as SMTC): the menu then offers "Duraklat".
        ms.playing = player_ && (player_->isPlaying() || player_->status() == player::Status::Resolving);
        ms.privateSession = privsession::active();
        return ms;
    };
    tray_->onCommand = [this](Tray::Command cmd) {
        switch (cmd) {
        case Tray::Command::TogglePlay:
            if (player_) player_->togglePause();
            break;
        case Tray::Command::Next:
            if (player_) player_->next();
            break;
        case Tray::Command::Previous:
            if (player_) player_->previous();
            break;
        case Tray::Command::Show:
            if (mini_) closeMini();
            else showMain();
            break;
        case Tray::Command::Quit: quit(); break;
        case Tray::Command::PrivateSession: togglePrivateSession(); break;
        case Tray::Command::Support: home::openSupportPage(); break;
        }
    };
    syncAccentIcons();   // a fixed accent: the window and tray icons in it before the window shows

    // Spotify session (sp_dc cookie login). The local library lives on this PC and MusicBrainz is the
    // open-catalog fallback, so the app is fully usable logged out too.
    session_ = std::make_unique<spotify::Session>();
    c.session = session_.get();
    // The saved accounts first (a single-account profile migrates here): every feature reads its per-account files from
    // the active account's folder (app/Accounts).
    session_->loadAccounts(accounts::perAccountFiles());
    // (Copies: a hook may lead a feature to register its own hooks for the first time.)
    session_->onAccountLeaving = [] {
        const auto hooks = ctx().accountLeaveHooks;
        for (auto& hook : hooks) hook();
    };
    session_->onAccountEntered = [this] {
        const auto hooks = ctx().accountEnterHooks;
        for (auto& hook : hooks) hook();
        onAccountSwitched();
    };
    c.startSpotifyLogin = [this] { startLogin(); };
    // A cookie Spotify refused (signed out elsewhere, expired): say so, with the way back in.
    session_->onExpired = [this](const std::string& accountId) { spotifyExpired(accountId); };
    // The network coming back: a connect / token renewal waiting for its next try goes at once.
    netWatch_ = std::make_unique<NetworkWatch>([this] {
        http::networkChanged();   // Linux: drop pooled connections and cached names; Windows: nothing to do
        if (session_) session_->networkChanged();
    });
    c.showConnect = [this](bool on) {
        if (shell_) shell_->setConnect(on);
    };
    c.logoutSpotify = [this] {
        // With another signed-in account it takes over and the music plays on (switching keeps the queue). Signing out
        // of the last one stops the music (the queue came from that account), leaves Now Playing and shows the connect
        // screen over everything.
        const std::string active = session_->activeAccountId();
        const auto others = session_->signedInAccounts();
        const bool fallback = std::any_of(others.begin(), others.end(), [&](const spotify::Account& a) { return a.id != active; });
        if (!fallback) {
            if (player_ && player_->isPlaying()) player_->pause();
            if (shell_) shell_->setNowPlaying(false);
        }
        session_->logout();
        if (!fallback && shell_) shell_->setConnect(true);
    };

    c.library.load();
    c.downloads.load();
    showShell();
    // Started by Windows at sign-in with "Tepside başlat": no window, only the tray icon (it is added as soon as the
    // taskbar exists; see housekeeping() for the fallback). Dev captures always show the window.
    startHidden_ = options_.autostart && Settings::get().startInTray && options_.screenshotAfterMs <= 0 && !options_.mini &&
                   options_.command != winshell::Command::Mini;
    if (startHidden_) {
        ST_LOG_INFO("app", "autostart: starting hidden in the tray");
    } else {
        window_->show();
        everShown_ = true;
    }
    syncTray();
    syncThumbBar();
    // Toast routing for when the main window is not on screen (see toast()): the mini player's compact toast, else a
    // tray notification. Wired only now so startup toasts still land in the main window.
    c.miniToast = [this](const std::wstring& message, bool error) { return mini_ && mini_->showToast(message, error); };
    c.trayBalloon = [this](const std::wstring& title, const std::wstring& text, bool error) {
        if (tray_) tray_->balloon(title, text, error);
    };
    if (options_.mini || options_.command == winshell::Command::Mini)
        Dispatcher::post([this, ref = life_.ref()] {
            if (!ref.expired()) openMini();
        });
    background(Priority::Low, [] { gfx::ImageCache::pruneDisk(400ull * 1024 * 1024); });
}

void App::startLogin() {
    // A fresh WebView2 profile for this login (its own cookie jar): the accounts already here stay signed in, and the
    // login never just picks up one of their cookies again.
    const auto slot = session_->beginLogin();
    if (slot.id.empty()) {
        toast(tr(L"Spotify girişi tamamlanmadı."), true);
        return;
    }
#ifdef _WIN32
    void* const parent = window_->hwnd();
#else
    void* const parent = window_->gtkWindow();
#endif
    LoginWindow::open(parent, slot.webViewDir.wstring(), [this, slot](std::string spDc) {
        if (spDc.empty()) {
            session_->finishLogin(slot, {});
            // Closed, or a window that never reached Spotify (a country or network it doesn't open in): the cookie
            // pasted from a browser is the other way in.
            if (window_ && window_->isShown())
                ui::Toasts::show(window_.get(), tr(L"Spotify girişi tamamlanmadı."), ui::ToastKind::Info,
                                 tr(L"Çerezle giriş yap"), [] { accounts::openCookieLogin(); });
            else
                toast(tr(L"Spotify girişi tamamlanmadı."));
            return;
        }
        session_->finishLogin(slot, std::move(spDc), [](bool ok) {
            if (!ok) toast(tr(L"Spotify'a bağlanılamadı. Biraz sonra yeniden dene."), true);
        });
        toast(tr(L"Spotify'a bağlanılıyor…"));
    });
}

// A play qualified (Scrobbler::onListened): into the YouTube Music history when it is on, for the YouTube video the song
// played from. Only songs with a video: the user's own local files and the backup server's stand-in (no video id) stay
// out, and so does anything during a private session (radio and podcasts never get here: the scrobbler ignores them).
void App::reportYtmHistory(const ScrobbleTrack& t) {
    if (!ytmHistory_ || !ytmHistory_->enabled || !ytmHistory_->connected()) return;
    if (!privsession::records(privsession::Recorder::Scrobble)) return;
    const catalog::Track* cur = player_ ? player_->current() : nullptr;
    if (!cur || cur->id != t.id) return;
    std::string videoId;
    if (const auto m = player_->currentMatch(); m && !m->videoId.empty())
        videoId = m->videoId;           // streamed, or from the song cache
    else if (!cur->videoId.empty())
        videoId = cur->videoId;         // a YouTube Music song (always its own video)
    else if (matcher_)
        if (const auto cm = matcher_->cachedMatch(t.id); cm && !cm->videoId.empty())
            videoId = cm->videoId;      // a download: the video it was matched to
    if (videoId.empty()) return;
    ytmHistory_->report(std::move(videoId), t.artist.empty() ? t.title : t.artist + " - " + t.title);
}

// Spotify refused an account's cookie (spotify/Session::onExpired): a prompt that stays out of the way, with the login
// as its action (signing in as the same Spotify user brings that account back with its data). The title bar chip, the
// account menu and Ayarlar keep saying it until then.
void App::spotifyExpired(const std::string& accountId) {
    std::wstring message = tr(L"Spotify oturumu sona erdi");
    if (const auto* a = session_->accounts().find(accountId); a && session_->signedInAccounts().size() > 1)
        message += L" (" + toWide(a->label()) + L")";
    if (window_ && window_->isShown())
        ui::Toasts::show(window_.get(), message, ui::ToastKind::Warning, tr(L"Tekrar bağlan"), [] {
            if (ctx().startSpotifyLogin) ctx().startSpotifyLogin();
        });
    else
        toast(message, false, true);   // the mini player's toast / a tray notification
}

// The active Spotify account changed (a switch, a login of another account, a sign out with another account taking
// over): the features already reloaded their per-account files (accountEnterHooks). The page on screen is rebuilt when it
// shows account data (a playlist of the other account may not exist for this one: its page says so); Settings,
// Downloads, local files, podcasts and radio stay as they are (the ones that show the account follow its notification).
void App::onAccountSwitched() {
    if (!shell_) return;
    shell_->sidebar()->refresh();
    shell_->playerBar()->sync();
    if (auto* r = ctx().router) {
        switch (r->current().kind) {
        case RouteKind::Settings:
        case RouteKind::Downloads:
        case RouteKind::LocalFiles:
        case RouteKind::Radio:
        case RouteKind::Podcasts:
        case RouteKind::Audiobooks:
        case RouteKind::Stats: break;   // Stats follows the listening history it shows
        default: r->navigate(r->current(), true); break;
        }
    }
    window_->invalidate();
}

void App::wireSession() {
    wasLoggedIn_ = session_->loggedIn();
    session_->subscribe(life_.ref(), [this] {
        const bool now = session_->loggedIn();
        if (shell_) {
            shell_->sidebar()->refresh();   // playlists come from the session when logged in
            shell_->requestLayout();        // the friend activity panel needs a session
        }
        if (now != wasLoggedIn_) {
            wasLoggedIn_ = now;
            // (--route connect keeps the connect screen up for a dev capture even though the session logs in.)
            if (now && shell_ && shell_->connectMode() && options_.route != "connect") shell_->setConnect(false);
            // Re-apply the initial route now that the source has flipped: pages built while logged out (or a
            // detail page like Liked that needs the Api) rebuild against Spotify.
            if (ctx().router) ctx().router->navigate(startRoute_, true);
        }
        if (window_) window_->invalidate();
    });
}

namespace {
bool g_servicesKept = false;
} // namespace

bool App::servicesKept() { return g_servicesKept; }

App::~App() {
#ifdef _WIN32
    if (window_) SetPropW(window_->hwnd(), kExitingProp, reinterpret_cast<HANDLE>(1));   // a launch now waits for us
#else
    instance::beginExit();   // the same on Linux (quit() did it already unless another way ended the loop)
#endif
    smtc_.reset();   // while its window still exists; drops any queued button callbacks
    commands::shutdownGlobalHotkeys();
    commands::clearHandlers();   // they capture this
#ifndef _WIN32
    instance::clearHandlers();   // they capture this too
#endif
    persist();       // also stores the mini player position while it is still on screen; the persist hooks stop the
                     // features' long pool work (a sync listing, imports, scans, podcast downloads, video lookups)
    ctx().downloads.shutdown();   // the active download stops (its record was saved queued just now)
    auto& c = ctx();
    c.openMiniPlayer = nullptr;
    c.miniToast = nullptr;
    c.trayBalloon = nullptr;
    c.applyTheme = nullptr;
    c.restartApp = nullptr;
    c.quitApp = nullptr;
    gfx::ImageCache::get().onLoaded = nullptr;
#ifdef _WIN32
    if (mini_) winshell::clearWindowIdentity(mini_->hwnd());
#endif
    mini_.reset();
    tray_.reset();   // NIM_DELETE: no ghost icon left in the notification area
#ifdef _WIN32
    if (lowMemory_) CloseHandle(lowMemory_);
    if (mediaHotkeys_)
        for (int id : {kHotkeyPlay, kHotkeyNext, kHotkeyPrev, kHotkeyStop}) UnregisterHotKey(window_->hwnd(), id);
#endif
    c.router = nullptr;
#ifdef _WIN32
    thumbBar_.reset();
    windowIcon_.reset();   // the class icon back while the window still exists
    winshell::clearWindowIdentity(window_->hwnd());
    RemovePropW(window_->hwnd(), kExitingProp);
#else
    if (GSettings* s = interfaceSettings()) g_signal_handlers_disconnect_by_data(s, this);
    if (GtkSettings* gs = gtk_settings_get_default()) g_signal_handlers_disconnect_by_data(gs, this);
#endif
    window_.reset();
    c.window = nullptr;
    player_.reset();
    c.player = nullptr;
    c.syncDiscord = nullptr;
    c.applyTrayIcon = nullptr;
    c.scrobbler = nullptr;
    c.ytmHistory = nullptr;
    c.discord = nullptr;
    if (scrobbler_) scrobbler_->onListened = nullptr;
    scrobbler_.reset();
    ytmHistory_.reset();
    discord_.reset();   // joins the RPC thread promptly; closing the pipe removes the presence
    // Pool tasks still running may use the services freed below through raw pointers (MatchService, AudioCache, the
    // Spotify Api): wait for them. The pages are gone (their queued work is skipped) and the long jobs were cancelled
    // above, so what is left are single requests. One still running after a few seconds keeps the services alive
    // rather than having them freed under it; main then ends the process.
    // Reads still under way (covers, lookups) are of no use any more: they stop now (core/Http) instead of keeping the
    // exit waiting for a slow DNS server. Requests that send something are left to finish.
    http::cancelAll();
    const auto waitStart = std::chrono::steady_clock::now();
    if (!ThreadPool::shared().waitIdle(std::chrono::seconds(4))) {
        g_servicesKept = true;
        ST_LOG_WARN("app", "exit: {} pool task(s) still running after 4 s ({} queued); the services stay until the end",
                    ThreadPool::shared().running(), ThreadPool::shared().pending());
        c.matcher = nullptr;
        c.audioCache = nullptr;
        c.session = nullptr;
        (void)matcher_.release();
        (void)audioCache_.release();
        (void)session_.release();
        return;
    }
    if (const auto waited = std::chrono::steady_clock::now() - waitStart; waited > std::chrono::milliseconds(100))
        ST_LOG_INFO("app", "exit: waited {} ms for the pool", std::chrono::duration_cast<std::chrono::milliseconds>(waited).count());
    matcher_.reset();
    c.matcher = nullptr;
    audioCache_.reset();   // after the player: its download threads are joined (flushes the index)
    c.audioCache = nullptr;
    session_.reset();
    c.session = nullptr;
}


void App::showShell() {
    auto& c = ctx();
    auto shell = std::make_unique<Shell>();
    shell_ = shell.get();
    router_ = std::make_unique<Router>([](const Route& r) { return createPage(r); });
    c.router = router_.get();
    router_->onShow = [this](std::unique_ptr<Page> p) {
        // Going to a page (a link in Now Playing, the track menu, a shortcut) leaves Now Playing to show it.
        if (shell_->nowPlaying()) shell_->setNowPlaying(false);
        gfx::ImageCache::get().beginScope();   // covers of pages two steps back may expire (manageMemory)
        shell_->pageHost()->show(std::move(p));
    };
    router_->currentPage = [this]() -> Page* { return shell_ ? shell_->pageHost()->page() : nullptr; };
    router_->onChanged = [this] {
        if (shell_) shell_->sidebar()->syncActive();
    };
    c.toggleNowPlaying = [this](bool on) {
        if (!shell_) return;
        if (on && !ctx().player->current()) return;
        shell_->setNowPlaying(on);
    };
    c.toggleQueue = [this](bool) {
        if (!shell_) return;
        if (shell_->nowPlaying()) {   // Now Playing has the queue as a tab
            shell_->nowPlayingView()->toggleQueueTab();
            return;
        }
        shell_->setQueueOpen(!shell_->queueOpen());
        shell_->queuePanel()->sync();
        if (shell_->queueOpen() && Settings::get().friendActivityOpen) {   // it took the friend activity's place
            Settings::get().friendActivityOpen = false;
            Settings::get().markDirty();
        }
    };
    // Arkadaş etkinliği (Spotify): open / close; the choice is remembered for the next start.
    c.toggleFriendActivity = [this] {
        if (!shell_) return;
        const bool on = !shell_->friendsOpen() || !shell_->friendPanel()->visible();
        if (on && !socialAvailable()) return;
        if (on && shell_->nowPlaying()) shell_->setNowPlaying(false);
        shell_->setFriendsOpen(on);
        Settings::get().friendActivityOpen = on;
        Settings::get().markDirty();
        window_->invalidate();
    };
    window_->setRoot(std::move(shell));

    c.library.subscribe(life_.ref(), [this] {
        if (!shell_) return;
        shell_->sidebar()->refresh();
        shell_->playerBar()->sync();
        window_->invalidate();
    });
    rulelists::subscribe(life_.ref(), [this] {   // the rule lists' rows (names, counts, covers)
        if (shell_) shell_->sidebar()->refresh();
    });
    if (player_) wirePlayer();
    initFeatures();
    ui::startScrollDemo(*window_);   // dev: SHADETUBE_SCROLL_DEMO (docs/DEVELOPMENT.md 5.4)
    commands::initSystemFeatures();   // key bindings cleanup + the "Windows ile başlat" Run value
    // Lyrics are timed to the song: the parts of a music video SponsorBlock skips (intro skits, sponsor spots) aren't
    // in it, so they come out of the lyrics' clock.
    setLyricsExtraProvider([this] {
        lyrics::Ranges extra;
        const auto m = player_ ? player_->currentMatch() : std::nullopt;
        if (!m || m->videoId != sponsor_.videoId() || !Settings::get().sponsorBlockEnabled) return extra;
        for (const auto& s : sponsor_.segments()) extra.emplace_back(s.startMs, s.endMs);
        return extra;
    });
    wireSession();
    // Restore a saved sp_dc (starts a background token + library fetch). With no session and not in preview,
    // greet the user with the connect screen; they can still choose "Spotify olmadan keşfet".
    session_->restore();
    if ((!options_.preview && !session_->loggedIn() && session_->state() != spotify::SessionState::Connecting) ||
        options_.route == "connect")
        shell_->setConnect(true);
    shell_->sidebar()->refresh();
    // The friend activity panel as it was left (it shows once a Spotify session is there).
    if (Settings::get().friendActivityOpen || options_.route == "friends") shell_->setFriendsOpen(true);
    if (options_.route == "jam") shell_->setJamOpen(true);   // dev: the "Birlikte dinle" panel
    if (options_.route == "queue") shell_->setQueueOpen(true);   // dev: the queue panel
    Route start{RouteKind::Home};
    if (options_.route == "search") start = {RouteKind::Search};
    else if (options_.route.rfind("search:", 0) == 0) start = {RouteKind::Search, options_.route.substr(7)};
    else if (options_.route.rfind("artist:", 0) == 0) start = {RouteKind::Artist, options_.route.substr(7)};
    else if (options_.route.rfind("album:", 0) == 0) start = {RouteKind::Album, options_.route.substr(6)};
    else if (options_.route.rfind("playlist:", 0) == 0) start = {RouteKind::Playlist, options_.route.substr(9)};
    else if (options_.route == "liked") start = {RouteKind::Liked};
    else if (options_.route == "library") start = {RouteKind::Library};
    else if (options_.route.rfind("library:", 0) == 0) start = {RouteKind::Library, options_.route.substr(8)};
    else if (options_.route == "downloads") start = {RouteKind::Downloads};
    else if (options_.route == "stats") start = {RouteKind::Stats};
    else if (options_.route == "local") start = {RouteKind::LocalFiles};
    else if (options_.route.rfind("local:", 0) == 0) start = {RouteKind::LocalFiles, options_.route.substr(6)};
    else if (options_.route == "radio") start = {RouteKind::Radio};
    else if (options_.route.rfind("radio:", 0) == 0) start = {RouteKind::Radio, options_.route.substr(6)};
    else if (options_.route == "podcasts") start = {RouteKind::Podcasts};
    else if (options_.route.rfind("podcasts:", 0) == 0) start = {RouteKind::Podcasts, options_.route.substr(9)};
    else if (options_.route == "audiobooks") start = {RouteKind::Audiobooks};
    else if (options_.route.rfind("audiobooks:", 0) == 0) start = {RouteKind::Audiobooks, options_.route.substr(11)};
    else if (options_.route.rfind("smart:", 0) == 0) start = {RouteKind::SmartList, options_.route.substr(6)};
    else if (options_.route == "releases") start = {RouteKind::NewReleases};
    else if (options_.route.rfind("profile:", 0) == 0) start = {RouteKind::Profile, options_.route.substr(8)};
    else if (options_.route == "settings") start = {RouteKind::Settings};
    else if (options_.route.rfind("settings:", 0) == 0) start = {RouteKind::Settings, options_.route.substr(9)};
    startRoute_ = start;
    router_->navigate(start, true);
    if (player_) player_->restoreSession();
    if (player_ && !options_.previewPlay.empty()) {
        // Dev: "Artist - Title" -> a synthetic catalog track through the real match + stream pipeline.
        catalog::Track t;
        const auto dash = options_.previewPlay.find(" - ");
        t.artists.push_back({"", dash == std::string::npos ? "" : options_.previewPlay.substr(0, dash)});
        t.name = dash == std::string::npos ? options_.previewPlay : options_.previewPlay.substr(dash + 3);
        t.id = "preview:" + options_.previewPlay;
        player_->playContext({t}, 0, {"preview", tr(L"Önizleme")});
    }
    if (player_ && !options_.playEpisode.empty()) devPlayEpisode(options_.playEpisode);
    if (options_.route == "nowplaying" || options_.route == "lyrics")
        Dispatcher::post([this] { ctx().toggleNowPlaying(true); });
    if (options_.route == "lyrics")   // dev: the full-screen lyrics over Now Playing
        Dispatcher::post([] {
            if (ctx().toggleLyricsFullscreen) ctx().toggleLyricsFullscreen();
        });
    if (options_.palette) Dispatcher::post([q = *options_.palette] { openCommandPalette(q); });
    // A jump-list task started this instance (no ShadeTube was running): carry it out on the restored queue. (The mini
    // player command opens it from the constructor, like --mini.)
    if (options_.command != winshell::Command::None && options_.command != winshell::Command::Mini)
        postCommand(options_.command);
    // The previous run crashed: say so once (a dev capture leaves the marker for the next real launch).
    if (options_.screenshotAfterMs <= 0) {
        if (auto dump = crash::takeUnreportedCrash()) {
            ST_LOG_WARN("app", "previous run crashed, dump {}", toUtf8(dump->filename().wstring()));
            Dispatcher::post([] {
                toast(tr(L"ShadeTube geçen sefer beklenmedik şekilde kapandı. Çökme raporu kaydedildi (Ayarlar › "
                         L"Kitaplık ve depolama)."),
                      true, true);
            });
        }
    }
    if (options_.login) Dispatcher::post([this] { startLogin(); });
    if (!options_.download.empty()) {
        catalog::Track t;
        const auto dash = options_.download.find(" - ");
        t.artists.push_back({"", dash == std::string::npos ? "" : options_.download.substr(0, dash)});
        t.name = dash == std::string::npos ? options_.download : options_.download.substr(dash + 3);
        t.id = "dl:" + options_.download;
        Dispatcher::post([this, t] { ctx().downloads.enqueue(t); });
    }
}

void App::wirePlayer() {
    player_->onChanged = [this] {
        // SponsorBlock follows the YouTube video that is actually playing ("" while resolving or for an offline
        // file). Same id = no-op. `enabled` is synced first so a user who turned it off never triggers a lookup.
        {
            sponsor_.enabled = Settings::get().sponsorBlockEnabled;
            const auto m = player_->currentMatch();
            sponsor_.setVideo(m ? m->videoId : std::string{}, m ? m->durationSec * 1000LL : 0);
        }
        syncSmtc();
        syncThumbBar();
        // End of the queue is Status::Idle (current() is kept), so treat Idle as "stopped" for scrobbling.
        if (scrobbler_ && (!player_->current() || player_->status() == player::Status::Idle)) scrobbler_->onStopped();
        syncDiscord();   // pause / resume / stop / error -> presence follows playback
        for (auto& hook : ctx().playerChangedHooks) hook();
        if (mini_) mini_->sync();
        syncTray();
        if (!shell_) return;
        shell_->playerBar()->sync();
        shell_->queuePanel()->sync();
        shell_->sidebar()->syncActive();
        if (auto* np = shell_->nowPlayingView(); np && np->visible()) np->onTrackChanged();
        window_->invalidate();
    };
    player_->onTrackChanged = [this](const catalog::Track& t) {
        // "Parça bitince" sleep timer: the previous track just finished -> pause the new one at its start.
        if (ctx().sleepAtTrackEnd) {
            ctx().sleepAtTrackEnd = false;
            Dispatcher::post([this] {
                if (player_) player_->pause();
                toast(tr(L"Uyku zamanlayıcı: çalma durduruldu"), false, true);
                if (player_ && player_->onChanged) player_->onChanged();
            });
        }
        syncAccent(t);
        syncSmtc();
        syncThumbBar();
        if (mini_) mini_->sync();
        syncTray();
        // A radio station is no song: it stays out of the play history (the Radyo page keeps its own recently played)
        // and is never scrobbled (hours of a station would count as one play of "the station by its country").
        const bool station = radio::isStationId(t.id);
        // A podcast episode is no song either: not in the play history, never scrobbled.
        const bool episode = catalog::isPodcastId(t.id);
        // Gizli oturum (app/PrivateSession): nothing of it goes into the history, nor to Last.fm / ListenBrainz or the
        // YouTube Music history.
        const bool unrecorded = !privsession::records(privsession::Recorder::History);
        if (!station && !episode && !unrecorded) ctx().library.recordPlay(t);
        if (shell_) {
            if (auto* np = shell_->nowPlayingView(); np && np->visible()) np->onTrackChanged();
        }
        player_->saveSession();
        if (scrobbler_) {
            if (station || episode || !privsession::records(privsession::Recorder::Scrobble)) scrobbler_->onStopped();
            else scrobbler_->onTrackStarted(scrobbleTrackFrom(t));
        }
        syncDiscord();
        for (auto& hook : ctx().trackChangedHooks) hook(t);
    };
    player_->onError = [](const std::wstring& msg) { toast(msg, true); };
    // A private session started: the song playing now stops counting for Last.fm / ListenBrainz and the YouTube Music
    // history, and leaves Discord.
    privsession::onChanged([this] {
        if (privsession::active() && scrobbler_) scrobbler_->onStopped();
        syncDiscord();
        syncTray();
        if (window_) window_->invalidate();
    });
    // A song in the song cache keeps its video's SponsorBlock segments: an offline play skips the same parts.
    sponsor_.stored = [this](const std::string& videoId, const std::string& key) {
        return audioCache_ ? audioCache_->sponsor(videoId, key) : std::nullopt;
    };
    sponsor_.onFetched = [this](const std::string& videoId, const std::string& key, const std::string& json) {
        if (audioCache_) audioCache_->setSponsor(videoId, key, json);
    };
    // Song preview (app/Preview): about 35 % in, past a SponsorBlock segment this session already knows of the video.
    player_->previewStartFor = [this](const catalog::Track&, const youtube::Match* m, int64_t durationMs) {
        std::vector<std::pair<int64_t, int64_t>> skip;
        if (m && Settings::get().sponsorBlockEnabled)
            for (const auto& s : sponsor_.knownSegments(m->videoId, m->durationSec * 1000LL)) skip.emplace_back(s.startMs, s.endMs);
        return preview::startPoint(durationMs, skip);
    };
    // Offline: play a downloaded track from its file instead of resolving YouTube.
    player_->localFileFor = [](const std::string& id) -> std::wstring {
        const auto* it = ctx().downloads.item(id);
        if (it && it->state == DlState::Done && !it->filePath.empty()) return toWide(it->filePath);
        for (auto& resolve : ctx().localFileResolvers)
            if (std::wstring path = resolve(id); !path.empty()) return path;
        return {};
    };
}

// Pushes the player state to the Windows media controls. Every Smtc setter drops unchanged values, so this is
// cheap enough for each player notification plus a 1 s tick while playing (timeline).
void App::syncSmtc() {
    if (!smtc_ || !smtc_->ready() || !player_) return;
    const auto* t = player_->current();
    if (!t) {
        smtc_->clear();
        return;
    }
    smtc_->setTrack(player_->isLive() ? liveDisplay(*t, player_->liveTitle()) : *t);
    // Resolving is reported as Playing on purpose: the flyout then offers Pause (Play while resolving would
    // restart the resolve).
    smtc_->setPlaying(player_->isPlaying() || player_->status() == player::Status::Resolving);
    smtc_->setNavigation(true, player_->order().size() > 1);   // previous() always restarts or steps back
    const int64_t duration = player_->durationMs() > 0 ? player_->durationMs() : t->durationMs;
    smtc_->setTimeline(player_->positionMs(), duration);
    // MPRIS (Linux) shows these too; no-ops on Windows.
    smtc_->setVolume(player_->volume());
    smtc_->setShuffle(player_->shuffle());
    const RepeatMode r = player_->repeat();
    smtc_->setLoop(r == RepeatMode::One ? Smtc::Loop::Track : r == RepeatMode::All ? Smtc::Loop::Playlist : Smtc::Loop::None);
}

void App::syncDiscord() {
    if (!discord_) return;
    const auto& s = Settings::get();
    discord_->setAppId(s.discordEnabled ? s.discordAppId : std::string{});
    const catalog::Track* t = player_ ? player_->current() : nullptr;
    const auto st = player_ ? player_->status() : player::Status::Idle;
    const bool active = t && (st == player::Status::Playing || st == player::Status::Buffering || st == player::Status::Resolving);
    // Paused / stopped / error / nothing queued; or a private session (app/PrivateSession): nothing is shown. Nor for a
    // book's section (app/AudiobooksPage): an audiobook is not a song to show as "listening to".
    if (!active || !privsession::records(privsession::Recorder::Discord) || !audiobookOf(t->id).empty()) {
        discord_->clear();
        return;
    }
    const int64_t nowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t start = nowMs - std::max<int64_t>(0, player_->positionMs());
    const int64_t dur = player_->durationMs() > 0 ? player_->durationMs() : t->durationMs;
    // A station: its song (or its name) with the elapsed listening time, no end.
    const catalog::Track shown = player_->isLive() ? liveDisplay(*t, player_->liveTitle()) : *t;
    const auto* img = catalog::pickImage(shown.album.images, 300);
    discord_->setActivity(shown.name, shown.artistLine(), shown.album.name, img ? img->url : std::string{}, start,
                          dur > 0 ? start + dur : 0);
}

bool App::sponsorActive() const {
    return player_ && player_->status() == player::Status::Playing && Settings::get().sponsorBlockEnabled &&
           sponsor_.segmentCount() > 0;
}

void App::sponsorTick() {
    sponsor_.enabled = Settings::get().sponsorBlockEnabled;   // toggle takes effect immediately
    if (!player_ || player_->status() != player::Status::Playing) return;
    if (together::guest()) return;   // listen together: the host's skips arrive as its position
    const auto m = player_->currentMatch();
    if (!m || m->videoId != sponsor_.videoId()) return;       // offline file / resolving / not synced yet
    const int64_t pos = player_->positionMs();
    const auto target = sponsor_.check(pos);
    if (!target) return;
    // Player::seek clamps to durationMs()-250. Never seek backwards: landing before the segment would re-arm it
    // and replay the same stretch forever (engine duration may still be the shorter catalog hint).
    if (std::min<int64_t>(*target + 50, player_->durationMs() - 250) <= pos) return;
    const auto* seg = sponsor_.lastSkipped();                  // read before seek(): seek() fires onChanged
    const std::string cat = seg ? seg->category : std::string{};
    player_->seek(*target + 50);
    toast(cat == "music_offtopic" ? tr(L"Müzik dışı bölüm atlandı")
          : cat == "sponsor"      ? tr(L"Sponsor bölümü atlandı")
          : cat == "selfpromo"    ? tr(L"Tanıtım bölümü atlandı")
          : cat == "interaction"  ? tr(L"Abone ol hatırlatması atlandı")
                                  : tr(L"Konu dışı bölüm atlandı"));
}

void App::syncAccent(const catalog::Track& t) {
    const auto& s = Settings::get();
    if (s.accentMode == AccentMode::Fixed) {
        gfx::Theme::get().setAccent(gfx::parseColor(s.fixedAccent.c_str()));
        return;
    }
    if (s.accentMode == AccentMode::Theme) {   // "Temadan": the theme's own accent, whatever plays
        gfx::Theme::get().resetAccent();
        return;
    }
    const auto* img = catalog::pickImage(t.album.images, 128);
    if (!img) return;
    const std::string id = t.id;
    gfx::ImageCache::get().fetchAccent(img->url, [this, id](std::optional<gfx::Color> c) {
        const auto* cur = ctx().player ? ctx().player->current() : nullptr;
        if (!cur || cur->id != id) return;   // track changed meanwhile
        // No vivid color in the art: the theme's default accent (follows later theme switches).
        if (c) gfx::Theme::get().setAccent(*c);
        else gfx::Theme::get().resetAccent();
        window_->invalidate();
        if (mini_) mini_->window()->invalidate();
    });
}

bool App::handleKey(const ui::KeyEvent& e) {
    auto* p = ctx().player;
    if (!p || !shell_) return false;
    // Text input keeps its keys: only the actions meant for it (the command palette) run while a field has focus.
    const auto* f = window_->focusedWidget();
    const bool inText = f && dynamic_cast<const ui::TextBox*>(f);
    if (!inText) {
        switch (e.vk) {
        case VK_ESCAPE:
            if (preview::handleEscape()) return true;   // a song preview (menu / key) stops first
            if (shell_->nowPlaying()) {
                shell_->setNowPlaying(false);
                return true;
            }
            return false;
        case VK_BROWSER_BACK: ctx().router->back(); return true;
        case VK_BROWSER_FORWARD: ctx().router->forward(); return true;
        case 'V':   // a Spotify / YouTube / MusicBrainz link on the clipboard (app/LinkOpener)
            if (e.ctrl && !e.alt && !e.shift && openClipboardLink()) return true;
            break;
        default: break;
        }
    }
    // Everything else is a bindable action (app/Shortcuts, Ayarlar › KLAVYE).
    return commands::dispatchKey(e, commands::Scope::Main, inText);
}

// Dev: SHADETUBE_MEMLOG=1 logs where the memory is every housekeeping tick (see core/MemoryStats).
void App::logMemory() {
    static const bool enabled = [] {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"SHADETUBE_MEMLOG", v, 8) > 0 && v[0] != L'0';
    }();
    if (!enabled) return;
    const auto gpu = gfx::Device::get().gpuMemory();
    auto mb = [](uint64_t b) { return static_cast<double>(b) / (1024.0 * 1024.0); };
    ST_LOG_INFO("mem", "{} | gpu {:.1f} + {:.1f} MB | images {:.1f} MB, icons {:.1f} MB, streams {:.1f} MB",
                mem::describe(mem::take()), mb(gpu.local), mb(gpu.nonLocal), mb(gfx::ImageCache::get().memoryBytes()),
                mb(gfx::Icons::memoryBytes()), mb(player_ ? player_->bufferedBytes() : 0));
}

// Memory at rest. Nothing of ours on screen (tray, minimized, the main window hidden while the mini player was closed)
// for kGraphicsIdleMs: release the whole graphics stack (device, swap chains, artwork and icon bitmaps, Direct2D and
// driver caches), which is most of what the process holds while it only plays music. The first frame after a restore
// rebuilds it (tens of ms; covers come back from the disk cache). Windows reporting low memory: hand back what can be
// rebuilt right away, whatever is on screen.
void App::manageMemory() {
    constexpr double kGraphicsIdleMs = 30'000;
    const double now = ui::frame::realNow();
    bool onScreen = window_->isShown() || (mini_ && mini_->window()->isShown());
    for (auto& extra : ctx().extraWindows)
        if (ui::Window* w = extra(); w && w->isShown()) onScreen = true;
    if (onScreen) {
        offScreenSince_ = -1;
        idleReleased_ = false;
    } else if (offScreenSince_ < 0) {
        offScreenSince_ = now;
    }

#ifdef _WIN32
    if (!lowMemory_) lowMemory_ = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    BOOL low = FALSE;
    if (lowMemory_ && !QueryMemoryResourceNotification(lowMemory_, &low)) low = FALSE;
#else
    const bool low = false;   // Linux: no system low-memory signal to follow (the kernel reclaims the page cache)
#endif
    const bool respondToLow = low && !lowMemoryHandled_;
    lowMemoryHandled_ = low;

    auto& device = gfx::Device::get();
    // Once per stretch off screen: Windows' device is gone after its release (ready() turns false), but the cairo
    // device (Linux, macOS, Android) is always ready, which released and trimmed the heap on every housekeeping tick,
    // every 2 s for as long as no window was on screen.
    if (device.ready() && offScreenSince_ >= 0 && (!idleReleased_ || respondToLow) &&
        (now - offScreenSince_ >= kGraphicsIdleMs || respondToLow)) {
        idleReleased_ = true;
        const uint64_t before = mem::take().privateCommit;
        device.release();
#ifdef _WIN32
        HeapCompact(GetProcessHeap(), 0);
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
#else
        malloc_trim(0);   // freed heap pages back to the system
#endif
        ST_LOG_INFO("mem", "graphics released{}: commit {} -> {} MB", respondToLow ? " (low memory)" : "", before >> 20,
                    mem::take().privateCommit >> 20);
    } else if (respondToLow) {
        gfx::ImageCache::get().trim(0.f, true);   // keeps what is on screen
        device.trim();
#ifdef _WIN32
        HeapCompact(GetProcessHeap(), 0);
#else
        malloc_trim(0);
#endif
        ST_LOG_INFO("mem", "low memory: caches trimmed");
    } else if (onScreen && device.ready()) {
        // On screen. Covers of pages left two steps back (and of a closed Now Playing) go once unpainted for a while;
        // then, every kPoolTrimMs, the driver hands back what it keeps of released objects (its pools stay at the peak
        // otherwise: +10-20 MB after browsing or a while of playback on Intel UHD). Neither touches what is painted:
        // the frame after a trim measured the same as any other (2-6 ms), also in the middle of a page transition.
        constexpr uint64_t kImageIdleMs = 20'000;
        constexpr double kPoolTrimMs = 10'000;
        gfx::ImageCache::get().expire(kImageIdleMs);
        if (now - poolTrimmedAt_ >= kPoolTrimMs) {
            device.trimPool();
            poolTrimmedAt_ = now;
        }
    }
}

void App::housekeeping() {
    logMemory();
    manageMemory();
    // Once the first screens are up, hand back the driver's startup scratch memory (shader compiler etc.) and what
    // Direct2D cached while building them (7 MB of commit and 5 MB of GPU memory on Home; the periodic trimPool() alone
    // keeps those). The only on-screen ClearResources: later ones would re-rasterize a full page of glyphs mid-use.
    if (!startupTrimmed_ && ui::frame::realNow() > startedAt_ + 6000) {
        startupTrimmed_ = true;
        gfx::Device::get().trim();
#ifdef _WIN32
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
#else
        malloc_trim(0);
#endif
    }
    reportDamagedFiles();
    auto& s = Settings::get();
    if (s.consumeDirty()) s.save();
    ctx().library.saveIfDirty();
    ctx().downloads.tick();          // pump the download queue
    ctx().downloads.saveIfDirty();
    // Sleep timer (2 s resolution is plenty).
    if (auto& c = ctx(); c.sleepDeadlineMs > 0 && steadyMs() >= c.sleepDeadlineMs) {
        c.sleepDeadlineMs = 0;
        if (player_ && player_->isPlaying()) player_->pause();
        toast(tr(L"Uyku zamanlayıcı: çalma durduruldu"), false, true);
        if (player_ && player_->onChanged) player_->onChanged();
    }
    if (matcher_) matcher_->flush();
    // The song cache's index: plays and SponsorBlock data only mark it (written on a worker).
    if (audioCache_ && audioCache_->dirty()) background(Priority::Low, [cache = audioCache_.get()] { cache->flush(); });
    if (session_) session_->maybeRefresh();
    // Dev: --open-link, once a saved Spotify session has finished connecting (its login re-applies the start route) or
    // waits offline for its next try.
    if (!options_.openLink.empty() && session_ && (session_->state() != spotify::SessionState::Connecting || session_->offline()))
        openLink(links::parse(std::wstring_view(std::exchange(options_.openLink, {}))));

    // Started hidden in the tray but the icon never made it (no taskbar after 30 s): show the window minimized, so the
    // app can be reached from the taskbar.
    if (startHidden_ && !everShown_ && !mini_ && tray_ && !tray_->added() && ui::frame::realNow() > startedAt_ + 30000) {
        window_->show(SW_SHOWMINNOACTIVE);
        everShown_ = true;
        ST_LOG_WARN("app", "autostart: no tray icon, main window shown minimized");
    }
    // Scrobbling: the listened-time rule tolerates the 2 s cadence.
    if (scrobbler_ && player_ && player_->current())
        scrobbler_->onProgress(player_->positionMs(), player_->status() == player::Status::Playing, player_->durationMs());
    syncDiscord();   // keeps Discord's timestamps right after seeks; unchanged state is coalesced by DiscordRpc
    for (auto& hook : ctx().housekeepingHooks) hook();
    syncPremium();   // a sign-in, sign-out or refreshed session of YouTube Music
    if (jsEngine_) jsEngine_->trim();
}

void App::syncPremium() {
    if (!premium_) return;
    const bool want = Settings::get().quality == AudioQuality::Max && ytmHistory_ && ytmHistory_->connected() &&
                      !ytmHistory_->needsSignIn();
    ytmh::Cookies jar = want ? ytmHistory_->sessionCookies() : ytmh::Cookies{};
    std::string joined = ytmh::joinCookies(jar);
    const size_t hash = joined.empty() ? 0 : std::hash<std::string>{}(joined) | 1;
    std::fill(joined.begin(), joined.end(), char{});
    if (hash == premiumHash_) return;
    const bool was = premiumHash_ != 0;
    premiumHash_ = hash;
    if (!hash) {
        premium_->set({});
        if (was) ST_LOG_INFO("youtube", "Max: manifests are anonymous again");
        return;
    }
    premium_->set([jar = std::move(jar)](const std::string& origin) {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        return youtube::PremiumSession::Headers{{"Cookie", ytmh::joinCookies(jar)},
                                                {"Authorization", ytmh::sapisidHash(ytmh::sapisidOf(jar), origin, now)}};
    });
    if (maxtracks::count() > 0) premium_->setKnownPremium();   // songs with a MAX mark: this account has Premium
    ST_LOG_INFO("youtube", "Max: manifests are asked with the YouTube Music sign-in{}", was ? " (session refreshed)" : "");
}

void App::captureScreenshot() {
    // With --mini the (visible) mini player is the window under test.
    const bool mini = mini_ && mini_->window()->isShown();
    ui::Window* w = mini ? mini_->window() : window_.get();
    if (w->renderToPng(options_.screenshotPath)) ST_LOG_INFO("app", "screenshot saved ({})", mini ? "mini player" : "main window");
    else ST_LOG_ERROR("app", "screenshot failed");
    running_ = false;   // dev capture: leave the saved window placements alone
}

// ---------------------------------------------------------------------------------------------------
// Mini player, tray and window lifecycle

void App::openMini() {
    // Runs inside a button click (player bar / Ayarlar): a failing swap chain (gfx::check throws) must not unwind
    // through the window procedure. The main window stays as it is.
    try {
        if (!mini_) {
#ifdef _WIN32
            mini_ = std::make_unique<MiniPlayer>(window_->hwnd());
#else
            mini_ = std::make_unique<MiniPlayer>(window_.get());
#endif
            mini_->onExpand = [this] { closeMini(); };
            mini_->onClose = [this] { closeMini(); };
#ifdef _WIN32
            mini_->onMessage = [this](UINT msg, WPARAM wp, LPARAM) {
                if (activateMsg_ && msg == activateMsg_) postActivate();
                if (commandMsg_ && msg == commandMsg_) postCommand(static_cast<winshell::Command>(wp));
            };
            if (activateMsg_) ChangeWindowMessageFilterEx(mini_->hwnd(), activateMsg_, MSGFLT_ALLOW, nullptr);
            if (commandMsg_) ChangeWindowMessageFilterEx(mini_->hwnd(), commandMsg_, MSGFLT_ALLOW, nullptr);
            winshell::setWindowIdentity(mini_->hwnd());   // the same app for the shell (grouping, pinning)
#endif
        }
        mini_->sync();
        mini_->show();   // first, so activation moves straight to the mini player instead of another app
    } catch (const std::exception& e) {
        ST_LOG_ERROR("mini", "mini player could not be opened: {}", e.what());
        mini_.reset();
        toast(tr(L"Mini oynatıcı açılamadı."), true);
        return;
    }
    if (window_->isShown()) {
        window_->show(SW_HIDE);
        trimMemory();
    }
    ST_LOG_INFO("mini", "mini player opened");
}

void App::closeMini() {
    if (!mini_) return;
    showMain();      // first, so activation goes back to the main window rather than another app
    mini_->hide();   // stores the position
#ifdef _WIN32
    winshell::clearWindowIdentity(mini_->hwnd());
#endif
    // This usually runs inside the mini window's own message handler (button click / WM_CLOSE): destroy it once
    // that handler has returned. The closure owns it until the dispatcher has run.
    std::shared_ptr<MiniPlayer> dying(std::move(mini_));
    Dispatcher::post([dying]() mutable { dying.reset(); });
    ST_LOG_INFO("mini", "mini player closed");
}

void App::showMain() {
#ifndef _WIN32
    // GTK: present() shows, restores a minimized window and asks the desktop for the focus; maximized stays.
    if (!everShown_) everShown_ = true;
    window_->show(SW_SHOW);
    window_->invalidate();
    return;
#else
    const HWND h = window_->hwnd();
    if (!everShown_) {   // hidden since an autostart into the tray: the first show applies the saved placement
        everShown_ = true;
        window_->show();
        SetForegroundWindow(h);
        window_->invalidate();
        return;
    }
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    else if (!IsWindowVisible(h)) ShowWindow(h, SW_SHOW);   // keeps the maximized state
    SetForegroundWindow(h);
    window_->invalidate();
#endif
}

void App::hideMainToTray() {
    if (mini_) return;   // the main window is already hidden while the mini player is open
    window_->show(SW_HIDE);
    trimMemory();
    ST_LOG_INFO("tray", "main window hidden to the tray");
    // Explain it once (a marker file next to settings.json remembers that the hint was shown).
    std::error_code ec;
    const auto marker = paths::appData() / L"tray-hint.flag";
    if (!std::filesystem::exists(marker, ec)) {
        tray_->balloon(tr(L"ShadeTube arka planda çalışıyor"),
                       tr(L"Müzik çalmaya devam ediyor. Geri dönmek için tepsi simgesine tıkla; tamamen kapatmak "
                          L"için sağ tıklayıp Çıkış'ı seç."));
        std::ofstream(marker) << "1";
    }
}

void App::activate() {
    if (mini_) {
        mini_->show();
        return;
    }
    showMain();
}

void App::postActivate() {
    Dispatcher::post([this, ref = life_.ref()] {
        if (!ref.expired()) activate();
    });
}

void App::runCommand(winshell::Command c) {
    switch (c) {
    case winshell::Command::PlayPause:
        // The rule the button shows (and SMTC uses): resolving counts as playing, so this pauses instead of
        // restarting the resolve.
        if (!player_) break;
        if (player_->isPlaying() || player_->status() == player::Status::Resolving) player_->pause();
        else player_->play();
        break;
    case winshell::Command::Next:
        if (player_) player_->next();
        break;
    case winshell::Command::Previous:
        if (player_) player_->previous();
        break;
    case winshell::Command::Mini:
        if (mini_) mini_->show();
        else openMini();
        break;
    case winshell::Command::None: break;
    }
}

void App::postCommand(winshell::Command c) {
    // Outside the current window message (the mini player command creates and shows a window).
    Dispatcher::post([this, ref = life_.ref(), c] {
        if (!ref.expired()) runCommand(c);
    });
}

void App::quit() {
    if (mini_) mini_->savePosition();
    saveMainPlacement();
    running_ = false;
#ifndef _WIN32
    instance::beginExit();   // a launch from now on starts a new ShadeTube (after this one) instead of forwarding to it
#endif
}

void App::restart() {
#ifndef _WIN32
    // Linux: the new process waits for this one to exit (main_linux.cpp: --restart-after, then the instance lock). An
    // AppImage restarts from its own file (commands::autostartExe), not from the mount that goes away with us.
    const std::filesystem::path exe = commands::autostartExe();
    if (exe.empty() || !installer::launch(exe, L"--restart-after " + std::to_wstring(static_cast<long>(getpid())))) {
        toast(tr(L"ShadeTube yeniden başlatılamadı"), true);
        return;
    }
    quit();
#else
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --restart-after " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        toast(tr(L"ShadeTube yeniden başlatılamadı"), true);
        return;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    quit();
#endif
}

void App::saveMainPlacement() {
    window_->setFullscreen(false);   // the visualizer's full screen: the placement to keep is the one before it
    auto& st = Settings::get();
#ifndef _WIN32
    // Linux: the size only (the desktop places windows); a maximized window keeps its last restored size.
    st.window.maximized = window_->isMaximized();
    if (!st.window.maximized && !window_->isMinimized() && window_->isShown()) {
        const auto c = window_->clientRect();
        st.window.width = static_cast<int>(std::lround(c.w * window_->zoom()));   // logical pixels (GTK's DIPs)
        st.window.height = static_cast<int>(std::lround(c.h * window_->zoom()));
    }
    st.markDirty();
    return;
#else
    WINDOWPLACEMENT wp{sizeof wp};
    if (!GetWindowPlacement(window_->hwnd(), &wp)) return;   // works while hidden too (tray / mini player)
    const float sc = window_->dpiScale();   // DIPs of the monitor: the zoom (Arayüz ölçeği) never resizes the window
    st.window.maximized = window_->isMaximized();
    st.window.x = wp.rcNormalPosition.left;
    st.window.y = wp.rcNormalPosition.top;
    st.window.width = static_cast<int>((wp.rcNormalPosition.right - wp.rcNormalPosition.left) / sc);
    st.window.height = static_cast<int>((wp.rcNormalPosition.bottom - wp.rcNormalPosition.top) / sc);
    st.markDirty();
#endif
}

void App::trimMemory() {
    gfx::ImageCache::get().trim(0.25f);
    gfx::Icons::clear();
    gfx::Device::get().trim();
#ifdef _WIN32
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
#else
    malloc_trim(0);   // freed heap pages back to the system
#endif
}

void App::applyTheme() {
    const bool light = resolveLightTheme(themeMode());
    auto& theme = gfx::Theme::get();
    static uint64_t applied = 0;   // Theme::generation() the windows were last refreshed for
    try {
        // The mode's theme (Ayarlar › Görünüm: a preset, a custom theme, a live edit; app/ThemeStudio) with the
        // requested accent (album art / fixed color / default) re-derived for it. Nothing changed (e.g. an
        // ImmersiveColorSet broadcast for an accent-color change, the same theme again): nothing to do.
        themes::applyFor(light);
        if (theme.generation() == applied) return;
        applied = theme.generation();
        // Every window: native frame (dark title-bar attribute, border), relayout (the UI font / corners may have
        // changed too), repaint. Palette colors are read at paint time everywhere; the few caches that bake them
        // compare Theme::generation().
        applyWindowTheme(window_.get());
        window_->relayoutAll();
        if (mini_) {
            mini_->applyTheme();
            mini_->window()->relayoutAll();
        }
        if (tray_) tray_->setDarkMenus(!theme.isLight());
        if (shell_) shell_->playerBar()->sync();
        ST_LOG_INFO("theme", "{} theme {} applied live", theme.isLight() ? "light" : "dark", theme.themeId());
    } catch (const std::exception& e) {
        ST_LOG_ERROR("theme", "theme switch failed: {}", e.what());
    }
}

void App::syncThumbBar() {
#ifndef _WIN32
    // Linux: no taskbar buttons or progress (MPRIS carries the controls).
    (void)playErrorAt_;
#else
    if (!thumbBar_) return;
    winshell::ThumbBar::State st;
    st.hasTrack = player_ && player_->current();
    // Resolving counts as playing (same as SMTC and the tray menu): the button then offers "Duraklat".
    st.playing = player_ && (player_->isPlaying() || player_->status() == player::Status::Resolving);
    st.canNext = player_ && player_->order().size() > 1;   // previous() always restarts or steps back
    thumbBar_->setState(st);

    // Progress on the taskbar button; also called by the 1 s tick (position, the error turning back to nothing).
    winshell::ProgressInput in;
    in.enabled = Settings::get().taskbarProgress;
    in.hasTrack = st.hasTrack;
    if (player_ && st.hasTrack) {
        in.live = player_->isLive();
        static_assert(static_cast<int>(winshell::PlayStatus::Error) == static_cast<int>(player::Status::Error) &&
                      static_cast<int>(winshell::PlayStatus::Paused) == static_cast<int>(player::Status::Paused) &&
                      static_cast<int>(winshell::PlayStatus::Resolving) == static_cast<int>(player::Status::Resolving));
        in.status = static_cast<winshell::PlayStatus>(player_->status());
        in.positionMs = player_->positionMs();
        in.durationMs = player_->durationMs() > 0 ? player_->durationMs() : player_->current()->durationMs;
        const double now = ui::frame::realNow();
        if (in.status != winshell::PlayStatus::Error) playErrorAt_ = -1;
        else if (playErrorAt_ < 0) playErrorAt_ = now;
        in.recentError = playErrorAt_ >= 0 && now - playErrorAt_ < 4000;
    }
    thumbBar_->setProgress(winshell::progressFor(in));
#endif
}

double App::syncAccentIcons() {
    constexpr double kMinInterval = 400;
    const auto requested = gfx::Theme::get().requestedAccent();
    const auto byte = [](float v) { return static_cast<uint32_t>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
    const uint32_t rgb = requested ? (byte(requested->r) << 16) | (byte(requested->g) << 8) | byte(requested->b)
                                   : winshell::kLogoAccent;
    if (rgb == iconRgb_) return 1e300;
    const double now = ui::frame::realNow();
    if (now < iconsAt_ + kMinInterval) return iconsAt_ + kMinInterval;
    iconsAt_ = now;
    iconRgb_ = rgb;
#ifdef _WIN32
    if (windowIcon_) windowIcon_->apply(rgb);
#endif
    if (tray_) tray_->setAccent(rgb);
    ST_LOG_DEBUG("app", "icons in accent #{:06X}", rgb);
    return 1e300;
}

void App::syncTray() {
    if (!tray_) return;
    std::wstring tip = L"ShadeTube";
    if (const auto* t = player_ ? player_->current() : nullptr) {
        tip += L"\n" + toWide(t->name);
        if (const std::string artists = t->artistLine(); !artists.empty()) tip += L" · " + toWide(artists);
    }
    if (privsession::active()) tip += L"\n" + std::wstring(tr(L"Gizli oturum"));
    tray_->setTooltip(tip);
}

void App::reportDamagedFiles() {
    // Files read since the last tick (startup, an account switch) that were damaged: set aside as <name>.corrupt and
    // the previous copy loaded where there was one (core/SafeFile). Said once, in one toast.
    const auto incidents = safefile::takeIncidents();
    if (incidents.empty()) return;
    std::wstring names;
    bool restored = true;
    for (const auto& i : incidents) {
        const std::wstring name = i.file.filename().wstring();
        if (names.find(name) == std::wstring::npos) names += (names.empty() ? L"" : L", ") + name;
        restored = restored && i.restored;
        ST_LOG_WARN("app", "damaged user file {}: {}{}", toUtf8(i.file.wstring()),
                    i.keptAs.empty() ? "left in place (not saved over this session)" : "kept as " + toUtf8(i.keptAs.filename().wstring()),
                    i.restored ? ", the previous copy loaded" : ", no earlier copy");
    }
    toast(restored ? i18n::format(tr(L"Bozuk bir kayıt dosyası bulundu ({}); son sağlam kopyası yüklendi."), {names})
                   : i18n::format(tr(L"Bir kayıt dosyası okunamadı ({}). Bozuk dosya silinmedi, yanında saklandı."), {names}),
          !restored, true);
}

void App::persist() {
    // A dev capture (--mini --screenshot) leaves the saved placements alone, like captureScreenshot() promises.
    if (mini_ && options_.screenshotAfterMs <= 0) mini_->savePosition();
    if (player_) player_->saveSession();
    ctx().library.saveIfDirty(/*now=*/true);
    ctx().downloads.saveIfDirty(/*now=*/true);
    if (matcher_) matcher_->flush();
    if (audioCache_) audioCache_->flush();
    for (auto& hook : ctx().persistHooks) hook();
    Settings::get().save();
}

int App::run() {
    const double start = ui::frame::realNow();
    double nextHousekeeping = start + 2000;
    double nextSmtc = start + 1000;   // SMTC timeline refresh while playing
    double nextSponsor = start;       // SponsorBlock check, 4x per second while playing
    bool shot = false;
    bool themeSwitched = options_.themeSwitchAtMs <= 0;
    bool toasted = options_.toastAtMs <= 0 || options_.toastText.empty();
    // Dev: SHADETUBE_HOVER_AT=x,y[@ms] - the window acts as if the pointer rested at window DIPs x,y after ms (default
    // 2000): hover looks and tooltips for --screenshot.
    std::optional<std::pair<gfx::Point, double>> hoverAt;
    if (wchar_t v[64] = {}; GetEnvironmentVariableW(L"SHADETUBE_HOVER_AT", v, 64) > 0) {
        float x = 0, y = 0, ms = 2000;
        if (swscanf_s(v, L"%f,%f@%f", &x, &y, &ms) >= 2) hoverAt.emplace(gfx::Point{x, y}, ms);
    }
#ifdef _WIN32
    MSG msg;
#endif
    while (running_) {
#ifdef _WIN32
        // Pump everything that's queued.
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running_ = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
#else
        // GLib's main context runs everything: GTK input, ui::Window's frame pump (each window that needs a frame is
        // drawn at its frame clock's tick), Dispatcher posts and timers. Whatever is ready (bounded: sources that are
        // always ready must not starve the app's clock), then the app's own clock.
        for (int i = 0; i < 64 && g_main_context_iteration(nullptr, FALSE); ++i) {
        }
#endif
        if (!running_) break;
        const double now = ui::frame::realNow();
        if (now >= nextHousekeeping) {
            housekeeping();
            nextHousekeeping = now + 2000;
        }
        if (now >= nextSmtc) {
            if (player_ && player_->isPlaying()) syncSmtc();
            syncThumbBar();   // taskbar progress (unchanged values cost nothing)
            nextSmtc = now + 1000;
        }
        if (now >= nextSponsor) {
            sponsorTick();
            nextSponsor = now + 250;
        }
        const double iconsWake = syncAccentIcons();
        if (hoverAt && now - start >= hoverAt->second) {   // dev: SHADETUBE_HOVER_AT
            window_->simulateHover(hoverAt->first);
            hoverAt.reset();
        }
        if (!toasted && now - start >= options_.toastAtMs) {
            toasted = true;
            std::wstring text = options_.toastText;
            const bool hidden = text[0] == L'~';
            if (hidden) {
                text.erase(0, 1);
                if (mini_) mini_->window()->show(SW_HIDE);
                window_->show(SW_HIDE);
            }
            const bool error = !text.empty() && text[0] == L'!';
            if (error) text.erase(0, 1);
            for (int i = 0; i < (hidden ? 3 : 1); ++i) toast(text, error);
            continue;
        }
        if (!themeSwitched && now - start >= options_.themeSwitchAtMs) {
            // Dev: live switch exactly as Ayarlar does it, but as an override (settings.json keeps its theme).
            themeSwitched = true;
            ctx().themeOverride = options_.themeSwitchTo;
            applyTheme();
            continue;
        }
        if (options_.screenshotAfterMs > 0 && !shot && now - start >= options_.screenshotAfterMs) {
            shot = true;
            captureScreenshot();
            continue;
        }
#ifdef _WIN32
        // Render every shown window that needs a frame: the main window and, while open, the mini player. Hidden
        // windows (tray, main window behind the mini player) never need one and never schedule a wake-up.
        bool drew = false;
        ui::Window* windows[8] = {window_.get(), mini_ ? mini_->window() : nullptr};
        size_t windowCount = 2;
        for (auto& extra : ctx().extraWindows)   // feature windows (the video window)
            if (ui::Window* w = extra(); w && windowCount < std::size(windows)) windows[windowCount++] = w;
        for (size_t i = 0; i < windowCount; ++i) {
            ui::Window* w = windows[i];
            if (!w || !w->needsFrame()) continue;
            // Frame pacing: wait for the swap chain (vsync-aligned, 1 frame latency) then draw.
            if (HANDLE h = w->frameWaitable()) WaitForSingleObjectEx(h, 50, TRUE);
            // Dev timing: SHADETUBE_FRAME_CYCLES=1 reports the UI thread's CPU cycles of each frame (millions) instead of
            // its wall time: comparable between runs while other work shares the machine.
            static const bool cycles = GetEnvironmentVariableW(L"SHADETUBE_FRAME_CYCLES", nullptr, 0) > 0;
            ULONG64 cyc0 = 0, cyc1 = 0;
            if (cycles) QueryThreadCycleTime(GetCurrentThread(), &cyc0);
            w->render();
            if (cycles) QueryThreadCycleTime(GetCurrentThread(), &cyc1);
            if (w == window_.get())
                memdemo::noteFrame(cycles ? static_cast<double>(cyc1 - cyc0) / 1e6 : ui::frame::realNow() - ui::frame::begunAt());
            drew = true;
        }
        if (drew) continue;
        // Idle: sleep until input, a dispatcher post, or the next scheduled repaint / housekeeping.
        double wake = std::min(window_->nextWakeMs(), nextHousekeeping);
        if (mini_) wake = std::min(wake, mini_->window()->nextWakeMs());
        for (size_t i = 2; i < windowCount; ++i) wake = std::min(wake, windows[i]->nextWakeMs());
        if (player_ && player_->isPlaying()) wake = std::min(wake, nextSmtc);   // paused: idle stays 0% CPU
        if (sponsorActive()) wake = std::min(wake, nextSponsor);
        wake = std::min(wake, iconsWake);
        if (hoverAt) wake = std::min(wake, start + hoverAt->second);
        if (options_.screenshotAfterMs > 0 && !shot) wake = std::min(wake, start + options_.screenshotAfterMs);
        if (!themeSwitched) wake = std::min(wake, start + options_.themeSwitchAtMs);
        if (!toasted) wake = std::min(wake, start + options_.toastAtMs);
        const DWORD timeout = static_cast<DWORD>(std::clamp(wake - ui::frame::realNow(), 0.0, 60000.0));
        MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
#else
        // Idle: sleep in the main context until input, a post, a window's frame (the frame pump wakes it) or the
        // app's next scheduled work.
        double wake = nextHousekeeping;
        if (player_ && player_->isPlaying()) wake = std::min(wake, nextSmtc);   // paused: idle stays 0% CPU
        if (sponsorActive()) wake = std::min(wake, nextSponsor);
        wake = std::min(wake, iconsWake);
        if (hoverAt) wake = std::min(wake, start + hoverAt->second);
        if (options_.screenshotAfterMs > 0 && !shot) wake = std::min(wake, start + options_.screenshotAfterMs);
        if (!themeSwitched) wake = std::min(wake, start + options_.themeSwitchAtMs);
        if (!toasted) wake = std::min(wake, start + options_.toastAtMs);
        const auto timeout = static_cast<guint>(std::clamp(std::ceil(wake - ui::frame::realNow()), 0.0, 60000.0));
        GSource* timer = g_timeout_source_new(timeout);
        g_source_set_callback(timer, [](gpointer) -> gboolean { return G_SOURCE_REMOVE; }, nullptr, nullptr);
        g_source_attach(timer, nullptr);
        g_main_context_iteration(nullptr, TRUE);
        g_source_destroy(timer);
        g_source_unref(timer);
#endif
    }
    housekeeping();
    return 0;
}

} // namespace st::app
