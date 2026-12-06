#pragma once
// Cast to device: the songs play on a Chromecast / Google or Nest speaker / Android TV (CASTV2), a DLNA media renderer
// (smart TVs, AV receivers, network speakers) or a Sonos speaker (UPnP), while ShadeTube stays the controller: the
// queue, next / previous, seeking, the volume (the device's own), likes, lyrics and Now Playing follow the device's
// position. The standalone core is app/Cast* (discovery, protocols, the renderers, the media server); this is the app
// side: the device list and the picker (player bar, Now Playing, the command palette), the connection, the
// player::RemoteOutput the player plays through while connected, and the media the device fetches from this PC.
//
// Media: the device fetches every item from a small HTTP server on this PC's LAN address that reaches it (a random
// token in each path, byte ranges; it runs only while a device is connected). What it gets: the stream as YouTube /
// the podcast / the file has it when the device plays that format (Cast: AAC, Opus / WebM, MP3, FLAC, Ogg, WAV; DLNA /
// Sonos: the types the renderer lists in its ConnectionManager sink), otherwise the track decoded to 16-bit PCM (WAV,
// or DLNA's audio/L16) — also as a second try when the device refuses the original. Stations are handed over by their
// own URL. The equalizer, loudness normalisation, the limiter, crossfade and playback speed don't apply on a device.
//
// Discovery is read-only (SSDP M-SEARCH, one mDNS question); nothing connects by itself at startup: the last device
// is remembered and listed first. A device that stops answering (or another app taking it over) hands playback back
// to this PC, paused where it was, with a toast. Leaving the app stops the device.
//
// Dev: SHADETUBE_CAST_DEVICES="dlna:<description URL>;cast:<ip>[:port][=Name]" replaces discovery with those devices
// (mock renderers in tests: nothing real on the network is touched); SHADETUBE_CAST_BIND=<ip> is the address the media
// server listens on and announces (127.0.0.1: no firewall prompt); SHADETUBE_CAST_DEMO="<step>@<ms>[=<arg>];..." runs
// steps at times after startup: picker, scan, connect=<index or name>, local, play, pause, next, seek=<ms>,
// volume=<0..100>, status (logs the player's state), quit.
#include "core/Async.h"
#include "gfx/Types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace st::ui {
class Window;
}

namespace st::app {

// App startup (through initFeatures()): the player hooks, the exit hook (stops the device), the dev variables.
void initCast();

namespace cast {

enum class Link { Off, Connecting, Connected };
Link link();
bool active();                    // a device is connected (or being connected to)
std::wstring deviceName();        // the device in use ("" when none)
std::string deviceIcon();         // "tv" / "speaker" for the device in use, "cast" when none
// Player bar / Now Playing pill: "Salon TV" / "Bağlanıyor…"; tooltip: "Salon TV'de çalıyor".
std::wstring pillLabel();
std::wstring tooltip();

// The device picker: this PC, the devices found (a search starts when the list is older than 30 s), "Yeniden ara".
void showPicker(ui::Window* window, gfx::Point anchor);
void scan();
// Back to this PC, at the same position, playing on if it played.
void playHere();

// Fired (UI thread) when the link, the device or the device list changes; dies with `owner`.
void subscribe(Lifetime::Ref owner, std::function<void()> fn);

// ---- the web player (issue #42) ----
// The phone remote page plays the songs itself ("Bu tarayıcıda çal"): the browser tab is a device like a Chromecast,
// reached through the remote's event stream (cast::browser in CastRenderer.h), its audio served from the remote's
// own /media/... route. Everything here is UI thread, except webPlayerMedia (any thread).
//
// The page's tab `tab` of the paired remote device `remoteDevice` becomes the output (the same tab again: it gets
// what plays now, after a reload). `accepts`: the audio types its <audio> element plays (canPlayType).
void useWebPlayer(const std::string& remoteDevice, const std::string& tab, const std::string& name, std::vector<std::string> accepts);
// The page turned it off: back to this PC, paused.
void leaveWebPlayer(const std::string& remoteDevice, const std::string& tab);
struct WebPlayerReport {
    std::string state;   // "loading", "playing", "paused", "idle", "ended", "error"
    uint64_t tag = 0;
    int64_t positionMs = 0, durationMs = 0;
    int volume = -1;     // 0..100
    std::string message;
    bool format = false;
};
void webPlayerReport(const std::string& remoteDevice, const std::string& tab, const WebPlayerReport& r);
// The remote device's event stream stayed closed: its web player (if it is the output) is lost.
void webPlayerGone(const std::string& remoteDevice);
// The tab id of the web player in use ("" when none).
std::string webPlayerTab();
class Resource;
// An item of the web player's media ("/<token>/<n>.<ext>"); null = unknown.
std::shared_ptr<Resource> webPlayerMedia(const std::string& path);

struct PaletteCommand {
    std::string key;
    std::wstring title;
    std::string icon;
    std::function<void()> run;
};
std::vector<PaletteCommand> paletteCommands();

} // namespace cast
} // namespace st::app
