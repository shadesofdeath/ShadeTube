#pragma once
// Composition root: creates services, windows and wires them together; owns the message loop.
#include "app/AppContext.h"
#include "app/DiscordRpc.h"
#include "app/MiniPlayer.h"
#include "app/NetworkWatch.h"
#include "app/Router.h"
#include "app/Scrobbler.h"
#include "app/YtmHistory.h"
#include "app/SponsorBlock.h"
#include "app/Tray.h"
#include "app/WinShell.h"
#include "ui/Widget.h"
#include "youtube/JsEngine.h"
#include "youtube/PremiumSession.h"

#include <memory>
#include <optional>
#include <string>

namespace st::ui {
class Window;
}

namespace st::app {

class Shell;
class Router;
class Smtc;

struct LaunchOptions {
    bool preview = false;          // --preview: open the shell without a Spotify session (UI checks)
    bool login = false;            // --login: open the Spotify WebView2 login window immediately (dev check)
    std::string previewPlay;       // --play "Artist - Title": resolve + play through the real pipeline
    std::string download;          // --download "Artist - Title": queue a real download (dev check)
    std::wstring openLink;         // --open-link <url>: open a pasted link after startup (app/LinkOpener, dev check)
    std::string playEpisode;       // --play-episode <feed URL>[#n][@sec]: podcast episode n (0 = newest), seek to sec
    int screenshotAfterMs = 0;     // --screenshot <ms> <file.png>: capture the window and exit
    std::wstring screenshotPath;
    std::string route;             // --route search|library|settings|nowplaying
    bool mini = false;             // --mini: open the mini player right after startup (dev check; with --screenshot
                                   // the mini player window is captured)
    std::optional<ThemeMode> theme;  // --theme dark|light|system: overrides Settings::theme for this run (not saved)
    int themeSwitchAtMs = 0;         // --theme-at <ms> <mode>: live-switch to <mode> after <ms> (dev check, not saved)
    ThemeMode themeSwitchTo = ThemeMode::Dark;
    // --toast-at <ms> <text>: toast() after <ms> (dev check of the routing). "!" prefix = error; "~" prefix = first
    // hide every app window (tray state) and send the toast three times (tray-notification throttle).
    int toastAtMs = 0;
    std::wstring toastText;
    bool crashTest = false;        // --crash-test: crash right after startup (checks the crash report path)
#ifdef _WIN32
    DWORD restartAfterPid = 0;     // --restart-after <pid>: App::restart() — wait for the old instance to exit
#else
    uint32_t restartAfterPid = 0;
#endif
    // --command <name> (jump-list task) when no ShadeTube was running: carried out once the app is up.
    winshell::Command command = winshell::Command::None;
    // --autostart: Windows started us at sign-in (the Run value of "Windows ile başlat"). With Settings::startInTray the
    // main window stays hidden (tray icon only); a second autostart launch while one runs just exits.
    bool autostart = false;
    std::optional<std::wstring> palette;   // --palette [query]: open the command palette at startup (dev check)
};

// Windows' app mode (HKCU\...\Themes\Personalize AppsUseLightTheme; missing = light, the Windows default).
bool systemUsesLightTheme();
// Dark / light for a mode (System = systemUsesLightTheme()).
bool resolveLightTheme(ThemeMode mode);

// Registered window message a second launch posts to the running instance (main.cpp): restore the app from the
// tray / mini player. Both the main window and the mini player answer it.
inline constexpr wchar_t kActivateMessage[] = L"ShadeTube.Activate";
// Window property the main window gets when the app starts exiting: a second launch then waits for the mutex (and
// starts once this instance has ended) instead of activating a window that is about to go.
inline constexpr wchar_t kExitingProp[] = L"ShadeTube.Exiting";

class App {
public:
    explicit App(LaunchOptions options);
    // Exit: saves everything, stops the long pool work (the active download, a sync listing, imports...), waits for the
    // pool's tasks in flight, then frees the services they use. A task still running after a few seconds keeps them
    // alive instead (servicesKept()): main then ends the process once the rest is closed.
    ~App();
    int run();
    static bool servicesKept();

private:
    void showShell();
    void wirePlayer();
    void wireSession();
    void startLogin();
    void reportYtmHistory(const ScrobbleTrack& t);   // Scrobbler::onListened -> app/YtmHistory
    // Max quality: hands the YouTube Music sign-in to youtube/PremiumSession while Max is chosen and the session is
    // usable, clears it otherwise. Cheap when nothing changed (startup, a quality change, housekeeping).
    void syncPremium();
    void onAccountSwitched();    // the active Spotify account changed (app/Accounts)
    void spotifyExpired(const std::string& accountId);   // Spotify refused the account's cookie: "Tekrar bağlan" prompt
    void syncAccent(const catalog::Track& t);
    bool handleKey(const ui::KeyEvent& e);
    void housekeeping();
    void captureScreenshot();
    void syncSmtc();             // player state -> Windows media flyout / lock screen
    void syncDiscord();          // player state -> Discord Rich Presence
    void sponsorTick();          // SponsorBlock: skip marked segments of the playing video
    bool sponsorActive() const;
    // Mini player / tray / window lifecycle.
    void openMini();             // shows the mini player and hides the main window
    void closeMini();            // "Büyüt" / close: back to the full window
    void showMain();             // shows / restores / focuses the main window
    void hideMainToTray();       // close with Settings::closeToTray
    void activate();             // tray click / second launch: the mini player if open, else the main window
    void postActivate();         // activate() outside the current window message
    void quit();                 // "Çıkış": really exits (saves window placements)
    void restart();              // quit + start a new instance (it waits for this process: --restart-after <pid>)
    void saveMainPlacement();
    void trimMemory();           // nobody sees the main window: hand back rebuildable GPU / working-set memory
    void manageMemory();         // housekeeping: idle graphics release, low-memory response
    void logMemory();            // SHADETUBE_MEMLOG=1: where the memory is, every housekeeping tick
    void syncTray();             // tooltip = "ShadeTube" + current track
    void syncThumbBar();         // player state -> taskbar thumbnail buttons + progress
    // The window icons and the tray icon in the accent (Theme::requestedAccent; none = the logo's own color): when it
    // changed, at most every 400 ms (skipping songs fast). Every loop pass; returns when it wants to run again.
    double syncAccentIcons();
    void runCommand(winshell::Command c);   // thumbnail button / jump-list task / --command
    void postCommand(winshell::Command c);  // runCommand() outside the current window message
    void applyTheme();           // live theme switch: palette, accent, every window, tray menus
    void persist();              // flush everything to disk (exit / Windows session end)
    void reportDamagedFiles();   // core/SafeFile found a damaged user file: one toast (housekeeping)

    LaunchOptions options_;
    std::shared_ptr<youtube::PremiumSession> premium_;   // Max quality's signed-in manifests (the client calls it)
    std::shared_ptr<youtube::QuickJsEngine> jsEngine_;    // their URL cipher
    size_t premiumHash_ = 0;                            // the session syncPremium() handed over (0 = none)
    std::unique_ptr<youtube::MatchService> matcher_;
    std::unique_ptr<player::AudioCache> audioCache_;   // outlives player_ (its download threads store into it)
    std::unique_ptr<player::Player> player_;
    SponsorBlock sponsor_;               // UI thread; follows player_->currentMatch()
    std::unique_ptr<spotify::Session> session_;
    std::unique_ptr<NetworkWatch> netWatch_;   // the network coming back: the session's waiting retry goes at once
    std::unique_ptr<ui::Window> window_;
    std::unique_ptr<Router> router_;
    std::unique_ptr<Smtc> smtc_;         // Windows media flyout / lock screen / media keys
    bool mediaHotkeys_ = false;          // RegisterHotKey fallback, only when SMTC is unavailable
    std::unique_ptr<Scrobbler> scrobbler_;
    std::unique_ptr<YtmHistory> ytmHistory_;   // after scrobbler_: its onListened reports here
    std::unique_ptr<DiscordRpc> discord_;
    std::unique_ptr<MiniPlayer> mini_;   // only while the mini player is open
    std::unique_ptr<Tray> tray_;         // notification-area icon, for the whole app lifetime
#ifdef _WIN32
    std::unique_ptr<winshell::ThumbBar> thumbBar_;   // Önceki / Oynat / Sonraki under the taskbar thumbnail
    std::unique_ptr<winshell::WindowIcon> windowIcon_;   // the main window's icon in the accent
#endif
    uint32_t iconRgb_ = winshell::kLogoAccent;   // the icons' color (syncAccentIcons)
    double iconsAt_ = -1e9;                      // when they last changed
    double playErrorAt_ = -1;            // when the player last went to Status::Error (red taskbar progress)
    UINT activateMsg_ = 0;               // kActivateMessage
    UINT commandMsg_ = 0;                // winshell::kCommandMessage (a jump-list task of a second launch)
    Shell* shell_ = nullptr;
    Route startRoute_{};                 // initial route; re-applied once the Spotify session logs in
    Lifetime life_;
    bool running_ = true;
    bool startupTrimmed_ = false;
    double offScreenSince_ = -1;         // ui::frame::realNow() since no window of ours is on screen (-1: one is)
    bool idleReleased_ = false;          // the idle release ran for this stretch off screen (once, not every tick)
    double poolTrimmedAt_ = 0;           // last Device::trimPool() while on screen (manageMemory)
#ifdef _WIN32
    HANDLE lowMemory_ = nullptr;         // CreateMemoryResourceNotification(LowMemoryResourceNotification)
#endif
    bool lowMemoryHandled_ = false;      // responded to the current low-memory period
    bool wasLoggedIn_ = false;
    double startedAt_ = 0;
    bool startHidden_ = false;           // --autostart into the tray: the main window was never shown yet
    bool everShown_ = false;             // the main window has been shown once (Window::show applies maximized)
};

} // namespace st::app
