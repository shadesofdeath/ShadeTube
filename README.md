<div align="center">

<img src="assets/logo/logo-mark.svg" width="96" alt="ShadeTube logo" />

# ShadeTube

**The YouTube Music catalog and your own library — in a fast, native app for Windows, Linux, macOS and Android.**<br/>
No Electron, no telemetry. One ~20 MB exe, written from scratch in C++.

[![Release](https://img.shields.io/github/v/release/shadesofdeath/ShadeTube?style=flat-square&color=DDFF47&labelColor=0F0D0B)](https://github.com/shadesofdeath/ShadeTube/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/shadesofdeath/ShadeTube/total?style=flat-square&color=DDFF47&labelColor=0F0D0B)](https://github.com/shadesofdeath/ShadeTube/releases)
[![Platform](https://img.shields.io/badge/Windows-10%20%7C%2011-DDFF47?style=flat-square&labelColor=0F0D0B)](#-download)
[![Linux](https://img.shields.io/badge/Linux-x86__64-DDFF47?style=flat-square&labelColor=0F0D0B)](#linux)
[![macOS](https://img.shields.io/badge/macOS-Apple%20Silicon-DDFF47?style=flat-square&labelColor=0F0D0B)](#macos)
[![Android](https://img.shields.io/badge/Android-arm64-DDFF47?style=flat-square&labelColor=0F0D0B)](#android)
[![License](https://img.shields.io/badge/license-BSD--4--Clause-DDFF47?style=flat-square&labelColor=0F0D0B)](LICENSE)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-support-DDFF47?style=flat-square&logo=buymeacoffee&logoColor=DDFF47&labelColor=0F0D0B)](https://buymeacoffee.com/berkayay)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-DDFF47?style=flat-square&labelColor=0F0D0B)](docs/DEVELOPMENT.md)

[**Website**](https://shadesofdeath.github.io/ShadeTube/) ·
[**Download**](https://github.com/shadesofdeath/ShadeTube/releases/latest) ·
[Features](#-features) ·
[Screenshots](#-screenshots) ·
[FAQ](#-faq) ·
[Build from source](docs/DEVELOPMENT.md) ·
[Türkçe](README.tr.md)

<img src="site/img/artist.webp" alt="ShadeTube: an artist page" />

</div>

---

ShadeTube is a music player for Windows. Browse YouTube Music or the open MusicBrainz catalog without an account,
keep your library on your own PC and bring your Spotify library along from Spotify's data export; every song plays
from its matching YouTube recording. It is not a web page in a window: the whole UI is drawn with Direct2D, so it
starts instantly and stays light.

## ✨ Features

- 🎵 **An open catalog** — YouTube Music by default: search, albums, artists with their whole discography,
  playlists, moods and a home feed, with every song pinned to its exact recording. Or the open MusicBrainz catalog.
  No account needed; pick one on the welcome screen and switch any time in Settings › Catalog.
- 🎧 **Your library, on your PC** — playlists, Liked Songs, saved albums and followed artists, kept on your
  computer. The Library has a grid or list view, sorting (recents, recently added, alphabetical, creator) and a
  quick filter.
- 📥 **Import your Spotify library** — request your data on Spotify's privacy page (Account data, you get
  `my_spotify_data.zip`) and pick that zip: liked songs, playlists (with their descriptions and local files), saved
  albums and followed artists are matched in the catalog and added to your library. Songs the catalog doesn't have
  are kept by name and found on YouTube when they play; importing again adds nothing twice. Nothing is sent to
  Spotify.
- 👥 **Listen together** — start a session and share the invite link: friends hear the same song at the same moment,
  without accounts and without a server of ours (end-to-end encrypted). Guests add songs; the host decides who
  controls playback. Podcast episodes and radio stations are shared too, and a session survives a restart.
- 📱 **Phone remote** — scan a QR code and control ShadeTube from your phone's browser on the same Wi-Fi: playback,
  volume, queue, search, your library. Nothing to install, and **Play in this browser** makes the tab a player of its
  own (the web player, paired with a short code).
- 📺 **Cast to a device** — play on a Chromecast, a Google / Nest speaker, an Android TV, a DLNA TV or receiver,
  or a Sonos speaker; ShadeTube stays the remote (queue, seeking, volume, lyrics), and "This computer" brings
  playback back at the same second.
- 🔎 **Search everything** — songs, albums, artists and playlists, with a top result card and results that update
  as you type.
- 🤝 **Blend** — a shared playlist from your and a friend's taste, with a taste-match score; no server and no
  account needed, and you see exactly what is shared before it is sent.
- 📝 **Credits** — performers, writers, producers and the label of any song, in Now Playing and the song menu.
- 🗓️ **Coming soon** — announced albums of the artists you play and follow, from MusicBrainz, with a countdown on
  their artist page and on Home. "About the song" shows what Genius says about a song, plus the songs it samples,
  covers or remixes.
- 🖱️ **Drag and drop** — drag songs onto a playlist, Liked Songs or into the queue; drop music files and folders
  from Explorer to play them.
- 🔄 **Import & export playlists** — save any playlist, Liked Songs, an album or the queue as M3U8, CSV (Excel),
  XSPF or JSON; import M3U, XSPF, CSV from Exportify / TuneMyMusic / Soundiiz, or a YouTube / YouTube Music
  playlist link, as a playlist of your own.
- 🎧 **Audio from YouTube** — matched automatically; pick another video with
  "Wrong match?" if one is off (its suggestions, any search or a pasted YouTube link).
- ✨ **Smart shuffle & Enhance** — recommendations that fit what you play: smart shuffle mixes songs that fit into
  the queue, Enhance mixes them into a playlist; add one for real with a click.
- 🧠 **Learning recommendations** — a small model learns on your PC from how you listen (the songs you finish, skip,
  like and block, what you play together, at what time of day) and orders the songs of smart shuffle, endless
  playback, radio and stations by it; the song menu says why a song was picked. Nothing leaves your PC.
- 📻 **Radio & autoplay** — start a radio from a song, artist, album or playlist; when the queue ends, similar songs
  keep playing.
- 🛠️ **Radio builder & several queues** — build your own endless station from up to five artists, songs, genres and
  moods, with a familiar ↔ discovery slider and an era; save it by name. Keep up to ten named queues, each with its
  own place, shuffle and repeat, and switch between them.
- 📡 **Internet radio** — thousands of live stations from radio-browser.info by genre, country or name, with
  favorites and the song that's on air.
- 🎚️ **Sound** — a 10-band equalizer with presets, smart crossfade between songs (albums stay gapless, silent endings
  are skipped), volume normalization so every song plays at the same level, playback speed without a pitch change and
  a choice of output device. YouTube's best audio (Opus) is decoded by ShadeTube itself, and an optional WASAPI
  exclusive mode plays each song at its own sample rate. With a YouTube Premium account and the YouTube Music sign-in,
  **Max** quality plays Premium's 256 kbps audio. A badge in the player bar shows the codec and bitrate.
- 🔀 **AutoMix** — songs flow into each other like a DJ mix: beats, bars and phrases are found, the next song's
  tempo is matched without a pitch change, and the basslines swap on a downbeat.
- 🎧 **Headphone correction** — pick your headphones from the AutoEq database (thousands of models) or import a
  ParametricEQ / Equalizer APO file; each output device keeps its own profile. Crossfeed makes stereo on headphones
  sound more like loudspeakers.
- ⛔ **Blocklist** — block songs or artists and they are never picked automatically.
- 🧹 **Content filters & genres** — mark or hide AI-generated music (a community list of about 11 000 AI artists),
  skip explicit songs, snooze a song for 30 days, and filter any list by genre (`tür:rock`).
- 🙈 **Private session & headphones** — a private session records nothing (history, stats, scrobbles, Discord);
  unplugging headphones or a Bluetooth headset pauses the music, and calls can lower the volume or pause it.
- ⬇️ **Offline downloads** — download songs to play them offline inside ShadeTube: the stream's original audio,
  kept as it is (no re-encoding) in the app's own data folder; SponsorBlock segments are skipped while a download
  plays, offline too. Songs you played are kept in a size-limited cache so they start at once (also offline), and
  Liked Songs, playlists and albums can be kept offline and in sync automatically, minus the songs you exclude.
- 📁 **Local files** — add your own folders: MP3, FLAC, M4A/ALAC, AAC, WAV and WMA with tags and covers; browse them
  folder by folder and edit their tags and covers (MP3, FLAC, M4A), one song or many at once.
- 🎙️ **Podcasts** — search Apple's podcast directory or add any RSS feed; subscribe, get new episodes, continue
  where you left off, read the show notes and download episodes for offline listening.
- 📚 **Audiobooks** — free public-domain audiobooks read by LibriVox's volunteers: search, browse by language and
  genre, chapters with their readers, pick up where you left off and download them for offline listening.
- 📑 **Chapters & transcripts** — podcast chapters on the seek bar and in their own tab, synced transcripts with
  speaker names, and "Trim silence" and "Voice boost" for talk shows, per show if you like.
- 🎬 **Video mode** — watch the song's music video in Now Playing or in its own always-on-top window, in sync with
  ShadeTube's own audio (equalizer, crossfade and speed keep working). Songs that play from an audio-only upload get the
  official music video, aligned to the audio.
- 👆 **Song preview** — press and hold any song, album, playlist or artist to hear 20 seconds of it; what was playing
  continues exactly where it was when you let go.
- 🎤 **Synced lyrics** from LRCLIB or your own `.lrc` files — click a line to jump there,
  nudge the timing if it's off, or open the full-screen karaoke view that fills each line as it's sung. Downloads
  get a `.lrc` next to them. Share a few lines as an image card with the cover. Wrong lyrics?
  Pick another result, load a file or turn them off for that song.
- 🔤 **Word-by-word lyrics** — lyrics fill in word by word (syllable by syllable where the source has them) from
  Apple Music, KuGou, NetEase and LRCLIB, with duets and background vocals; put the sources in your order.
- 📊 **Listening stats** — real listening time, top songs, artists and albums for 7 days, 30 days or all time,
  a Wrapped-style year in review story with shareable cards, a heatmap of your listening hours, and your history imported from Spotify's data
  download, Last.fm or ListenBrainz. An artist world map shows where the music you play comes from, with each
  country's charts to discover.
- ✨ **Made for you** — a daylist for the part of the day you're in, daily mixes of the artists you play together (with new songs mixed in), this month's
  favorites, new discoveries, forgotten likes, all-time and yearly bests: playlists built on your PC from your own
  listening, refreshed every day.
- ⏭️ **SponsorBlock** — skips spoken intros, sponsor and self-promo segments while playing.
- 🪟 **Made for Windows** — media keys and lock-screen controls, taskbar buttons and progress, a mini player in
  three sizes (strip, square cover, wide with lyrics), system tray, dark / light / system theme, start with Windows (optionally in the tray).
- 🎨 **Make it yours** — a theme studio (AMOLED, Nordic, Sepia, Graphite, Pastel, Snow or your own, with a color
  picker, corner roundness and any installed font; themes can be exported and imported); the accent color follows the album art (title bar, taskbar and tray icons too), a sidebar
  you can resize or fold into an icon rail (Ctrl+B), interface scale from 80 to 150 % (Ctrl + / −), compact song lists,
  smooth scrolling everywhere, an edge light in the accent color while music plays and an optional Windows 11 Mica
  background.
- 🏠 **Customize Home** — reorder and hide Home's shelves and pin albums, playlists or artists to the top.
- ⌨️ **Keyboard first** — a command palette (Ctrl+K) for everything, full keyboard navigation, shortcuts you can
  change and optional global hotkeys that work in the background.
- 🔗 **Scrobbling & presence** — Last.fm, ListenBrainz, your YouTube Music history and Discord "Listening to";
  your likes and playlists can be synced to YouTube Music too (all optional).
- 📋 **Paste a link** — a YouTube, YouTube Music or MusicBrainz link in Search (or Ctrl+V anywhere) opens the album,
  playlist or artist, or plays the song or video.
- 🛟 **Backup audio source** — Piped / Invidious servers, then SoundCloud, when YouTube itself fails (off by default).
- 🌐 **Proxy** — send all of ShadeTube's traffic through an HTTP or SOCKS5 proxy (with a user name and password),
  or ignore the system proxy; changes apply at once and "Test connection" tells you if it works.
- 🌍 **12 languages** — Türkçe, English, Deutsch, Español, Français, Português (BR), Русский, Українська,
  Bahasa Indonesia, 日本語, 한국어, 简体中文.
- 🎧 **Recognize a song** — ShadeTube listens for a few seconds to what plays on this PC (a video, a game) or in
  the room and tells you the song; only a fingerprint leaves your computer.
- ✍️ **Lyrics tools** — time plain lyrics yourself by tapping along (and send them to LRCLIB if you like), read
  Japanese, Korean and Cyrillic lyrics in Latin letters, and find a song from a line you remember.
- 🧩 **Rule-based playlists** — "liked, played fewer than 10 times, 150–175 BPM": lists that fill themselves from your
  rules and stay up to date.
- 🥁 **BPM** — the tempo of your songs as a column, for sorting and filtering; read from tags or measured on your PC.
- 🎼 **Key & Smart reorder** — the musical key of your songs (Camelot "8A" or "A min") as a column and a rule field;
  "Smart reorder" sorts a playlist or the queue so keys, tempos and energy flow, with a preview and undo.
- 🌈 **Visualizer** — a full-screen view in the cover's colours: spectrum, ring, wave or aurora (press V).
- ⚡ **Light and self-updating** — a ~20 MB exe; take the portable zip that runs without installing, or the setup
  that installs it for your user (no admin). New versions update in place.
- 🔒 **Private** — no telemetry, no accounts of ours. Your library and listening history stay on your PC.

## 📸 Screenshots

| | |
|---|---|
| ![Search](site/img/search.webp) | ![Now Playing with synced lyrics](site/img/lyrics.webp) |
| **Search** — songs, albums, artists, playlists, as you type | **Now Playing** — synced lyrics on the cover's colours |
| ![Library](site/img/libgrid.webp) | ![Listening stats](site/img/stats2.webp) |
| **Library** — playlists, albums, artists and lists made for you | **Stats** — listening time and your top songs (sample data) |
| ![Visualizer](site/img/visualizer.webp) | ![Rule-based playlist](site/img/bpm.webp) |
| **Visualizer** — spectrum, ring, wave or aurora | **Rule-based playlists** — lists that fill themselves |
| ![Recognize a song](site/img/recognize.webp) | ![Lyrics synchronizer](site/img/sync.webp) |
| **Recognize a song** — what plays on this PC or in the room | **Lyrics synchronizer** — time lyrics by tapping along |
| ![Light theme](site/img/light.webp) | ![Setup](site/img/setup.webp) |
| **Light theme** — six built-in themes or your own | **Setup** — the installer, in the app's own design |

More screens, at full size: the [gallery on the website](https://shadesofdeath.github.io/ShadeTube/#gallery).

## ⬇ Download

1. From the [latest release](https://github.com/shadesofdeath/ShadeTube/releases/latest) download either
   **`ShadeTube-<version>-setup.exe`** (installs for your user: Start menu, optional desktop shortcut, shows up in
   Windows' installed apps; no admin rights) or **`ShadeTube-<version>-win64.zip`** (portable: unzip it anywhere).
2. Run the setup, or **`ShadeTube.exe`** from the zip. The exe is not code-signed yet, so Windows SmartScreen may warn about an unknown
   publisher: click **More info → Run anyway**.
3. Choose **Explore with YouTube Music** or **Explore with MusicBrainz**; no account needed. Coming from Spotify?
   **Import your Spotify library…** brings it over from Spotify's data export (see the [FAQ](#-faq)).

**Or with a package manager:**

```powershell
scoop bucket add shadetube https://github.com/shadesofdeath/ShadeTube
scoop install shadetube/shadetube
winget install shadesofdeath.ShadeTube   # once the package is accepted into winget
```

Updates are checked once a day and installed with one click, for both editions. The setup also runs silently
(`ShadeTube-<version>-setup.exe /S`).

**Requirements:** Windows 10 (1809 or later) or Windows 11, 64-bit. The optional YouTube Music sign-in (for your
listening history) needs the Microsoft Edge WebView2 Runtime, which comes with Windows 11
([download for Windows 10](https://developer.microsoft.com/microsoft-edge/webview2/)).

To check a download: each release lists the `sha256:` of its zip and its setup; the in-app updater verifies it automatically.

### Linux

ShadeTube also runs on Linux (x86_64): the same app, drawn the same way, on GTK 4. From the
[latest release](https://github.com/shadesofdeath/ShadeTube/releases/latest) download the file for your system (each has its `.sha256`):

| File | For | Install |
|---|---|---|
| `shadetube_<version>-1.ubuntu24.04_amd64.deb` | Ubuntu 24.04 and distributions based on it (Linux Mint 22, Pop!_OS 24.04...) | `sudo apt install ./shadetube_*_amd64.deb` |
| `shadetube_<version>-1.ubuntu26.04_amd64.deb` | Ubuntu 26.04 and distributions based on it (MelloraOS) | the same |
| `ShadeTube-<version>-x86_64.flatpak` | any distribution with Flatpak (Fedora, Arch, openSUSE, Debian...) | `flatpak install --user ./ShadeTube-*-x86_64.flatpak` |
| `ShadeTube-<version>-x86_64.AppImage` | distributions with GTK 4.14 or newer and WebKitGTK 6.0 | `chmod +x ShadeTube-*.AppImage`, then run it |

apt installs what the `.deb` needs. The Flatpak installs the GNOME runtime from Flathub the first time (about
450 MB). The AppImage carries its own FFmpeg and uses the system's GTK 4, WebKitGTK 6.0 (the YouTube Music sign-in), libcurl
and libsecret, which must be installed: on Ubuntu `sudo apt install libgtk-4-1 libwebkitgtk-6.0-4 libsecret-1-0`, on
Arch `sudo pacman -S gtk4 webkitgtk-6.0 libsecret`, on Fedora `sudo dnf install gtk4 webkitgtk6.0 libsecret`. To update,
install the newer package the same way: the in-app updater is Windows-only.

Not on Linux yet: installing updates from inside the app (ShadeTube tells you when a new version is out),
exclusive-mode audio (WASAPI exclusive on Windows), taskbar buttons and jump lists, global hotkeys (the media keys
work through the desktop), keeping the mini player or the video window on top, and the kanji readings of Japanese
lyrics romanization (kana is romanized).

### macOS

ShadeTube runs on macOS 26 or newer on Apple Silicon: the same app on the same GTK 4 code as Linux. From the
[latest release](https://github.com/shadesofdeath/ShadeTube/releases/latest) download
**`ShadeTube-<version>-arm64.dmg`** (with its `.sha256`), open it and drag **ShadeTube** to **Applications**.

The app has no Apple Developer ID signature yet, so macOS blocks it the first time you open it. Once:

1. Open ShadeTube. macOS says it was not opened because Apple could not check it for malware: click **Done**.
2. Open **System Settings → Privacy & Security** and scroll down to **Security**. Next to *"ShadeTube" was blocked
   to protect your Mac*, click **Open Anyway**.
3. Click **Open Anyway** once more and confirm with your password or Touch ID.

After that it opens like any other app. Song recognition asks for the microphone or for System Audio Recording the
first time, and notifications ask too.

It has the macOS window buttons, a menu bar (⌘Q, ⌘,), a menu bar icon, Now Playing in Control Center, the media keys,
notifications, ⌘ shortcuts, start at login, song recognition (the microphone, and the system sound) and pausing when
headphones go away. Your library and session are in `~/.local/share/ShadeTube`, settings in `~/.config/ShadeTube`, the
cache in `~/.cache/ShadeTube`, as on Linux; to uninstall, move ShadeTube from Applications to the Trash and delete those
folders. Not on macOS yet: a Developer ID signature, Intel Macs, and installing updates from inside the app
(ShadeTube tells you when a new version is out).

To build it yourself, the Homebrew packages and the build steps are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#macos),
what works and how in [3.88](docs/DEVELOPMENT.md#388-macos-port).

### Android

ShadeTube runs on Android 10 or newer on 64-bit ARM phones (arm64): the same app with a phone layout (bottom
navigation, touch gestures). On your phone, open the
[latest release](https://github.com/shadesofdeath/ShadeTube/releases/latest), download
**`ShadeTube-<version>-android.apk`** (with its `.sha256`) and open it. The first time, Android asks whether your
browser or file manager may install apps: allow it, then tap **Install**.

ShadeTube tells you when a new version is out and installs it from inside the app; Android asks you to confirm (the
first time also to allow installs from ShadeTube). Not on Android: the mini player and other windows, casting, the
phone remote (the app is on the phone already), a choice of output device, desktop notifications (the media
notification works), Discord presence, file dialogs, and song recognition from the system's sound (the microphone
works).

## ❓ FAQ

**Do I need a Spotify account?** No. The catalog is YouTube Music or MusicBrainz and the audio is streamed from
YouTube. To bring your Spotify library along, request your data on
[Spotify's privacy page](https://www.spotify.com/account/privacy/) (**Account data**; Spotify emails you
`my_spotify_data.zip`, which can take a few days), then choose **Import your Spotify library…** on the welcome
screen or in **Settings → Catalog** and pick the zip (or its unpacked folder, or the `.json` files). Liked songs,
playlists, saved albums and followed artists are added to your library; nothing is sent to Spotify. Your Spotify
listening history (Extended streaming history) is imported in **Statistics**.

**Is my password safe?** ShadeTube never sees it. The only sign-in, the optional YouTube Music one (for your
listening history, likes and playlists), happens on Google's own page; ShadeTube keeps only the session cookies,
encrypted with Windows DPAPI in `%LOCALAPPDATA%\ShadeTube`.

**A song plays the wrong version.** Right-click it → **Change YouTube source**, or use **Wrong match?** on the
Now Playing screen. Your choice is remembered.

**Where are my files?** Settings, library and cache: `%LOCALAPPDATA%\ShadeTube`. Downloads, for playing offline
inside ShadeTube: `%LOCALAPPDATA%\ShadeTube\downloads` (downloads made before 0.18 stay where they were saved).
Crash reports (never uploaded): `%LOCALAPPDATA%\ShadeTube\crashes`.

**How do I uninstall?** If you installed it: Windows Settings → Apps → Installed apps → ShadeTube → Uninstall.
The portable copy: delete `ShadeTube.exe` and `%LOCALAPPDATA%\ShadeTube`.

**Is there a Linux version?** Yes (x86_64): a `.deb` for Ubuntu 24.04 / 26.04 and the distributions based on them,
a Flatpak and an AppImage, on the releases page; see [Linux](#linux) for what is not there yet. On Linux your library and session are in
`~/.local/share/ShadeTube`, settings in `~/.config/ShadeTube`, the cache in `~/.cache/ShadeTube` (the Flatpak keeps
them under `~/.var/app/io.github.shadesofdeath.ShadeTube/`), downloads in `~/.local/share/ShadeTube/downloads`. Uninstall with
`sudo apt remove shadetube` or `flatpak uninstall io.github.shadesofdeath.ShadeTube`. For macOS (Apple Silicon), see
[macOS](#macos).

**Is ShadeTube written by AI?** Yes. Most of the code is written by Claude, Anthropic's AI model, and the commits
name it as co-author. I decide what ShadeTube becomes and test every change before it ships, and the full source is
here for anyone to read and judge. What makes a player good is being fast, stable and respectful of your privacy — if
you find code that falls short, open an issue or a pull request.

## 🔒 Privacy

ShadeTube has no servers and collects nothing. It talks directly to YouTube (audio), LRCLIB (lyrics),
SponsorBlock (segments, queried by hash prefix so the video is not revealed), MusicBrainz / Cover Art Archive /
ListenBrainz (open catalog, credits and upcoming releases) and GitHub (update checks). Podcasts use
Apple's podcast directory (search and charts) and each show's own feed and audio host, only when you open them;
internet radio uses radio-browser.info and the stations themselves; audiobooks use LibriVox and the Internet
Archive. YouTube Music (as a catalog, for the world map's country charts, and your listening history, likes and
playlists if you sign in and turn them on) and Wikipedia (artist biographies in the MusicBrainz catalog) are
contacted only in those modes. Importing your Spotify library reads a file on your disk; only the catalog is asked,
to match its songs. Listen together and Blend use public MQTT
servers with end-to-end encryption. Last.fm, ListenBrainz scrobbling, Discord and
Piped / Invidious / SoundCloud are used only if you turn them on.

## 🛠 Build from source

Visual Studio 2022 or newer with *Desktop development with C++*, then:

```bat
build.bat Release
```

The single exe ends up in `build\Release\bin\ShadeTube.exe`. On Linux, install the build dependencies listed in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#1-build-and-run), then
`cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/release`;
`tools/package-linux.sh` makes the `.deb`, the AppImage and the Flatpak. On macOS, install the Homebrew packages listed
there, then `./build-mac.sh Release && packaging/macos/make-app.sh build/mac-release` makes
`build/mac-release/ShadeTube.app`. Architecture, conventions, tests and the release
process are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md); changes per version in [CHANGELOG.md](CHANGELOG.md).
Translations live in [`assets/i18n`](assets/i18n) (the Turkish text is the key) — corrections are welcome.
Want to help? See [CONTRIBUTING.md](CONTRIBUTING.md) for bug reports and pull requests.

## ⚖️ Disclaimer

ShadeTube is an independent project. It is not affiliated with, endorsed by or sponsored by Spotify, YouTube,
Google or any other service it connects to; all trademarks belong to their owners. It uses YouTube's and YouTube
Music's web endpoints unofficially — use it at your own risk and respect the terms of the services you use and the
rights of the artists.

## ☕ Support ShadeTube

ShadeTube is free, has no ads and collects nothing, and it is made by one person in their spare time. If it has
become your everyday player, you can buy me a coffee — it keeps the updates coming. Thank you!

<a href="https://buymeacoffee.com/berkayay"><img src="https://img.shields.io/badge/Buy%20me%20a%20coffee-buymeacoffee.com%2Fberkayay-DDFF47?style=for-the-badge&logo=buymeacoffee&logoColor=0F0D0B&labelColor=DDFF47&color=0F0D0B" alt="Buy me a coffee" /></a>

The app has the same link on Home (a small card you can close), in Settings › About and in the tray menu.

## 🙏 Acknowledgements

[Spotube](https://github.com/KRTirtho/spotube) for the idea ·
[YoutubeExplode](https://github.com/Tyrrrz/YoutubeExplode) whose design the C++ stream library follows ·
[LRCLIB](https://lrclib.net) · [Xiph.Org](https://xiph.org) (Opus, Vorbis, Ogg) · [SponsorBlock](https://sponsor.ajay.app) ·
[MusicBrainz](https://musicbrainz.org) & [ListenBrainz](https://listenbrainz.org) ·
[LibriVox](https://librivox.org) & the [Internet Archive](https://archive.org) · [Natural Earth](https://www.naturalearthdata.com) ·
[nlohmann/json](https://github.com/nlohmann/json) ·
[Bricolage Grotesque](https://github.com/ateliertriay/bricolage) & [JetBrains Mono](https://github.com/JetBrains/JetBrainsMono) fonts.
See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

Thanks to everyone who contributed code: [@andrsrjld](https://github.com/andrsrjld) (the Linux sign-in fix),
[@BlackSoul1337](https://github.com/BlackSoul1337) (the shuffle button fix, Spotify's own smart shuffle picks),
[@bastiman85](https://github.com/bastiman85) (the macOS port and its download, the IPv4 / IPv6 retries, the web
player), [@deDannyHH](https://github.com/deDannyHH) (Max audio quality, the quality badge, the straight seek bar, the
idle graphics release, and checking the YouTube Music history on a real account),
[@aziz-mokni](https://github.com/aziz-mokni) (the Android port) and
[@lucasdmarshall](https://github.com/lucasdmarshall) (learning recommendations). Thanks also to everyone who reports bugs and ideas in the
[issues](https://github.com/shadesofdeath/ShadeTube/issues). See all
[contributors](https://github.com/shadesofdeath/ShadeTube/graphs/contributors).

## 📄 License

[BSD 4-Clause](LICENSE) © shadesofdeath
