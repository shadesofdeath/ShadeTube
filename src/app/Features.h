#pragma once
// What the platform offers, for the settings and controls that only make sense with it. All of it on Windows, Linux
// and macOS; a phone (Android) has no windows of its own, routes the sound itself and has no file dialogs yet.
namespace st::app::features {

#ifdef __ANDROID__
inline constexpr bool kDesktop = false;
#else
inline constexpr bool kDesktop = true;
#endif

inline constexpr bool windows = kDesktop;        // the mini player, the tray, start at login, global shortcuts
inline constexpr bool updater = kDesktop;        // the app updates itself (Android: the store / the package installer)
inline constexpr bool fileDialogs = kDesktop;    // open / save dialogs, and opening a folder in a file manager
inline constexpr bool outputDevice = kDesktop;   // a choice of output device and of what calls do (Android routes both)
inline constexpr bool appVolume = kDesktop;      // the app's own volume (Android: the system's media volume)
inline constexpr bool cast = kDesktop;           // casting (Android: needs the multicast lock)
inline constexpr bool videoWindow = kDesktop;    // video mode, a window of its own
inline constexpr bool notifications = kDesktop;  // desktop notifications (Android: the media notification only)
inline constexpr bool discord = kDesktop;        // Discord Rich Presence (the desktop client's local socket)
inline constexpr bool phoneRemote = kDesktop;    // "Telefondan kumanda" (the app is on the phone already)
inline constexpr bool systemAudio = kDesktop;    // song recognition from the system's output, not only the microphone

} // namespace st::app::features
