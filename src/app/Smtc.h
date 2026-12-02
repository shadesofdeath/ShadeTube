#pragma once
// Smtc - the system's media controls for the app.
//   Windows (Smtc.cpp): System Media Transport Controls for the main window: the Windows media flyout (volume / quick
//   settings), the lock screen card and the hardware media key overlay.
//   Linux (Smtc_linux.cpp): an MPRIS player (org.mpris.MediaPlayer2 + .Player on the session bus, GDBus): GNOME's media
//   controls in the top bar and on the lock screen, the media keys (gsd-media-keys), KDE's and other desktops' players.
//
// Standalone module: depends only on catalog/Models.h, core/* and the platform SDK (C++/WinRT / GIO). The platform
// types live behind a pimpl, so including this header pulls in no WinRT / GLib headers.
//
// Threading: create, call and destroy on the UI thread (Windows: an STA; COM must already be initialized there).
// Button presses arrive from the system (a Windows thread / the GLib main context) and are marshalled with
// st::Dispatcher::post, so the callbacks always run on the UI thread, and never after this object is destroyed.
// Every method is a no-op until init() succeeded, and none of them throws.
#include "catalog/Models.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace st::app {

class Smtc {
public:
    enum class Button { Play, Pause, Next, Previous, Stop };
    enum class Loop { None, Track, Playlist };   // MPRIS LoopStatus (Linux); Windows has no such control

    Smtc();
    ~Smtc();
    Smtc(const Smtc&) = delete;
    Smtc& operator=(const Smtc&) = delete;

    // Windows: binds the controls to `window` (the HWND of a top-level window; it may be hidden). Linux: `window` is
    // not needed (may be null); the player is exported on the session bus. Returns false (and logs why) when the
    // controls are unavailable; the object then stays inert. Calling it again after success is a no-op.
    bool init(void* window);
    bool ready() const;

    // Title / artists / album and the album art (an http(s) cover, ~500 px, fetched lazily by Windows).
    // Re-sending the same track is cheap (ignored), so this may be called from any change notification.
    void setTrack(const catalog::Track& t);
    void setPlaying(bool playing);
    // Position and length in ms; call about once per second while playing and after seeks. Unchanged values
    // are dropped. durationMs <= 0 hides the timeline.
    void setTimeline(int64_t positionMs, int64_t durationMs);
    void setNavigation(bool canPrevious, bool canNext);
    // Nothing to play: clears the metadata and hides the session from the flyout (setTrack re-shows it).
    void clear();
    // Linux (MPRIS) only, no-ops on Windows (SMTC has no such controls): the volume (0..1), shuffle and repeat the
    // desktop shows and may change.
    void setVolume(double volume);
    void setShuffle(bool on);
    void setLoop(Loop loop);

    std::function<void(Button)> onButton;          // UI thread
    std::function<void(int64_t positionMs)> onSeek;  // UI thread; the flyout's seek bar (Windows 11), MPRIS Seek / SetPosition
    // Linux (MPRIS) only, UI thread: the desktop changed the volume / shuffle / repeat, asked to show the app (Raise),
    // to quit it (Quit) or to open a URI (OpenUri: a shadetube: / Spotify link).
    std::function<void(double volume)> onVolume;
    std::function<void(bool on)> onShuffle;
    std::function<void(Loop loop)> onLoop;
    std::function<void()> onRaise;
    std::function<void()> onQuit;
    std::function<void(const std::string& uri)> onOpenUri;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace st::app
