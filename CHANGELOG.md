# Changelog

All notable changes to ShadeTube, newest first.

## 0.18.0 — 2026-12-09

- **Changed: no more Spotify sign-in.** ShadeTube no longer signs in to Spotify or uses Spotify's web player behind
  the scenes. Songs, albums, artists and the Home page come from an open catalog, YouTube Music (the default) or
  MusicBrainz: a welcome screen asks which one on the first start, and **Settings → Catalog** changes it. No account
  is needed. What only Spotify gave is gone with it: Spotify playlists and Liked Songs, friend activity, Spotify
  profiles, New releases, concerts, Spotify podcasts, Spotify's lyrics and credits, and switching accounts. Spotify
  links show a short note instead of opening. Upcoming albums (*Coming soon*) now come from MusicBrainz.
- **New: bring your Spotify library over.** Ask Spotify for your data (Spotify's privacy page → *Download your data* →
  Account data), then pick the `my_spotify_data.zip` it sends you (or its files) in **Import your Spotify library…**:
  on the welcome screen, in the catalog menu of the title bar, on the empty Home page or in **Settings → Catalog**.
  Your liked songs, playlists (with their descriptions and local files), saved albums and followed artists are
  matched in your catalog and added to your library; a song the catalog doesn't have is kept by its name and found on
  YouTube when it plays. Importing the same file again adds nothing twice. Nothing is sent to Spotify. The import of
  your Spotify listening history (Statistics) stays as it was. On Windows, Linux and macOS: Android has no file
  picker yet.
- **If you signed in to Spotify before:** on the first start the stored sign-in is deleted, your listening history,
  blocklist and other files of the last account you used come back to your profile, and a note offers the import.
- **Changed: downloads are for listening offline in ShadeTube.** A download keeps the song's original audio (no
  conversion) inside ShadeTube's own data folder and plays from there, also without internet. There is no MP3
  conversion, download quality or download folder setting any more; songs you downloaded earlier stay where they are
  and keep playing. Non-music parts (SponsorBlock) are skipped while a downloaded song plays, offline too, and synced
  lyrics are kept with it.
- **New: a Very loud volume level.** **Settings → Audio → Volume level** has a fourth choice, Very loud (-7 LUFS),
  next to Quiet (-19), Normal (-14) and Loud (-11). Like Loud it boosts quiet songs by up to 8 dB; it squeezes the
  dynamics of quiet or very dynamic songs, and the limiter keeps their peaks clean. By
  [@Zcross091](https://github.com/Zcross091) ([#50](https://github.com/shadesofdeath/ShadeTube/pull/50),
  [#49](https://github.com/shadesofdeath/ShadeTube/issues/49)).

## 0.17.0 — 2026-12-08

- **New: ShadeTube for Android** (arm64, Android 10 or newer): `ShadeTube-0.17.0-android.apk` on the releases page.
  The same app with a phone layout (bottom navigation, touch gestures), drawn by Skia on the GPU. It tells you when a
  new version is out and installs it from inside the app. By [@aziz-mokni](https://github.com/aziz-mokni)
  ([#41](https://github.com/shadesofdeath/ShadeTube/pull/41), [#2](https://github.com/shadesofdeath/ShadeTube/issues/2)).
- **New: Max audio quality.** With the YouTube Music sign-in and a YouTube Premium account, **Settings → Playback →
  Audio quality → Max** plays Premium's 256 kbps audio (AAC / Opus) where a song has it; without them Max plays what
  High plays. By [@deDannyHH](https://github.com/deDannyHH) ([#39](https://github.com/shadesofdeath/ShadeTube/pull/39),
  [#20](https://github.com/shadesofdeath/ShadeTube/issues/20)).
- **New: a web player.** The phone remote's page has **Play in this browser**: the browser tab becomes a device you
  can play on, so you can listen on another computer or a phone. Pairing takes a short 8-character code. By
  [@bastiman85](https://github.com/bastiman85) ([#47](https://github.com/shadesofdeath/ShadeTube/pull/47),
  [#42](https://github.com/shadesofdeath/ShadeTube/issues/42)).
- **New: learning recommendations.** A small model learns on your PC from how you listen: the songs you play to the
  end, skip, like and block, the songs you play together and at what time of day. Smart shuffle, endless playback,
  radio and stations order their songs by it, so the ones that fit you and what you're playing now come first, with
  a few new ones to try. Right-click a picked song to see why it was chosen. Nothing is sent anywhere, it learns
  nothing in a private session, and **Settings → Playback → Learning recommendations** turns it off or resets what it
  learned. By [@lucasdmarshall](https://github.com/lucasdmarshall) ([#48](https://github.com/shadesofdeath/ShadeTube/pull/48)).
- **New: Simplified Chinese (简体中文).** The whole interface, dates and the world map's country names
  ([#54](https://github.com/shadesofdeath/ShadeTube/issues/54)). It is picked on its own when Windows is in Chinese,
  or in **Settings → Appearance → Language**.
- **New: edge light.** While music plays, a soft light in the accent color travels slowly round the main window's
  edge. **Settings → Appearance → Edge light** turns it off; it also rests with reduced motion, in full screen and
  while the window is hidden.
- **New: corner roundness.** One slider (0 to 16 px) in **Settings → Appearance** replaces Sharp / Default / Round
  and rounds the windows' own corners too: on Windows 11 the main window's corners were square.
- **Fixed: a proxy server typed into the two fields wasn't saved**
  ([#55](https://github.com/shadesofdeath/ShadeTube/issues/55)). A host in the first field and a port in the second
  were refused since 0.13.0; only `host:port` in the first field worked. They are saved now, and the fields apply
  when you leave them, not only with Enter or *Test connection*.
- **Fixed: "Wrong match?" on a downloaded song** kept playing the old file: it is downloaded again from the picked
  video. A next song already prepared is prepared again, and a remix in the title now matches that remix
  ([#46](https://github.com/shadesofdeath/ShadeTube/issues/46)).
- **Fixed: Listen together.** Guests follow the host's "Wrong match?" pick without rejoining, and songs added by
  anyone play in the order they were added ([#45](https://github.com/shadesofdeath/ShadeTube/issues/45)).
- **Fixed: sorting a long playlist** sorted only the rows loaded so far; it now covers the whole list and is kept
  per playlist. YouTube Music playlists from the cache no longer repeat from row 101
  ([#43](https://github.com/shadesofdeath/ShadeTube/issues/43)).
- **Fixed: local files' folder art** is found whatever its case and under more names (`Cover.JPG`, `AlbumArt_*`,
  `portada`, `carátula`, `.webp`), else the folder's only picture. Reported by
  [@LosTomobri](https://github.com/LosTomobri) ([#44](https://github.com/shadesofdeath/ShadeTube/issues/44)).
- **Fixed: Search's top result card** fits a two-line title above its play button
  ([#22](https://github.com/shadesofdeath/ShadeTube/issues/22)).
- **Linux, macOS and Android** use less CPU while ShadeTube is in the background: the graphics are released once
  instead of every 2 seconds. By [@deDannyHH](https://github.com/deDannyHH)
  ([#53](https://github.com/shadesofdeath/ShadeTube/pull/53)).

## 0.16.0 — 2026-12-05

- **New: Daylist.** The first card of **Made for you** (Home and Library) is a playlist for the part of the day you're
  in (morning, midday, afternoon, evening, night, late night; weekdays and weekends apart), built on your PC from what
  you play at that time, with a few fresh songs mixed in. Its name says when and what, like "Friday night · house,
  dance", and it changes with the part of the day. It shows up once your history is long enough.
- **New: Audiobooks** — free public-domain audiobooks read by LibriVox's volunteers, on their own page in the
  sidebar: search by title or author, browse by language and genre, the most listened and the newest books, a book's
  chapters with their readers, your books, pick up where you left off, downloads for offline listening, playback speed
  and the sleep timer. Search has an **Audiobooks** chip too. Books stay out of your
  stats and scrobbles.
- **New: sync your likes and playlists to YouTube Music** (optional, off by default). With the YouTube Music sign-in
  from 0.15.0, **Settings → Connections → YouTube Music → YouTube Music sync** likes your Liked Songs on YouTube Music
  and copies the playlists you pick there as private playlists, and keeps them in step. Before the first change it
  shows what it will do; it only ever undoes what it added itself, never your own likes or playlists, and a video you
  pick with "Wrong match?" replaces the synced one (suggested by [@HeyItsJono](https://github.com/HeyItsJono)). One way, about one change
  a second, and it stops with a message if YouTube Music refuses. It was tested against a stand-in for YouTube Music,
  not yet on a real account: please report anything odd in [#21](https://github.com/shadesofdeath/ShadeTube/issues/21).
- **New: Artist world map** in **Stats**: the countries your artists come from, colored by how long you listened in
  the chosen period (7 days, 30 days, all time, a year in review). Click a country to see what you listened to from
  there and to discover its music: YouTube Music's charts for that country and its artists on MusicBrainz. Each
  artist's country comes from MusicBrainz.
- **New: headphone crossfeed** in **Settings → Audio → Crossfeed** (Off, Light, Medium, Strong): on headphones each ear
  hears a little of the other channel, as it would from loudspeakers, so songs panned hard to one side (old stereo
  records) are less tiring. Sound in the middle passes unchanged. Off by default.
- **New: a quality badge in the player bar** shows the codec and bitrate the song really plays in (like
  "OPUS · 163 kbps") and warns when it is below the chosen quality; click it to change the audio quality. By
  [@deDannyHH](https://github.com/deDannyHH) ([#30](https://github.com/shadesofdeath/ShadeTube/pull/30)).
- **New: a straight seek bar** — turn off **Settings → Appearance → Wavy progress bar**. The wave also stands still
  when the system's animations are off. By [@deDannyHH](https://github.com/deDannyHH) ([#40](https://github.com/shadesofdeath/ShadeTube/pull/40), [#36](https://github.com/shadesofdeath/ShadeTube/issues/36)).
- **Linux and macOS:** a stream URL refused over IPv6 or IPv4 is retried over the other. By
  [@bastiman85](https://github.com/bastiman85) ([#34](https://github.com/shadesofdeath/ShadeTube/pull/34)).
- **macOS download:** `ShadeTube-0.16.0-arm64.dmg` for Apple Silicon Macs on macOS 26 or newer, built and checked in
  CI. It isn't signed with an Apple Developer ID yet, so allow it once in **System Settings → Privacy & Security →
  Open Anyway** (see [macOS](https://github.com/shadesofdeath/ShadeTube#macos)). By [@bastiman85](https://github.com/bastiman85) ([#35](https://github.com/shadesofdeath/ShadeTube/pull/35),
  [#37](https://github.com/shadesofdeath/ShadeTube/pull/37), [#38](https://github.com/shadesofdeath/ShadeTube/pull/38)).

## 0.15.0 — 2026-12-04

- **New: your plays in your YouTube Music history** (optional, off by default). Sign in with Google in
  **Settings → Connections → YouTube Music**; songs you really listen to (half of a song longer than 30 seconds, or
  4 minutes) are added to your YouTube Music history, so they count for its recommendations and appear on your other
  devices. Nothing is sent during a private session, or for local files, radio and podcasts. If Google refuses the
  sign-in window, the session can be pasted from your browser. With several channels on one Google account, the
  plays go to the one chosen at sign-in, and Settings names it. Checked on a real account by
  [@deDannyHH](https://github.com/deDannyHH). Requested by [@seizasdf](https://github.com/seizasdf) in
  [#3](https://github.com/shadesofdeath/ShadeTube/issues/3).
- **New: "Wrong match?" searches YouTube or takes a link.** Besides the suggestions, type any search or paste a
  YouTube video link and pick the result; the choice is remembered as before
  (requested by [@justiriser](https://github.com/justiriser) in [#25](https://github.com/shadesofdeath/ShadeTube/issues/25)).
- **New: sign in to Spotify with a cookie from your browser**, for countries and networks where the sign-in window
  can't reach Spotify: paste the `sp_dc` cookie in **Settings → Spotify account → Or sign in with a cookie**. It is
  checked with Spotify and stored encrypted, like the window's. The connect screen links to it
  (requested by [@PepsiFrog](https://github.com/PepsiFrog) in [#31](https://github.com/shadesofdeath/ShadeTube/issues/31)).
- **Better matches for film songs:** when the album or title names a language (Hindi, Tamil, Telugu, Malayalam,
  Kannada, Bengali, Marathi, Punjabi, Gujarati, Bhojpuri, Odia), the YouTube video in that language wins over the
  dubbed versions (reported by [@MoulendraBalaji](https://github.com/MoulendraBalaji) in [#22](https://github.com/shadesofdeath/ShadeTube/issues/22)).
- **macOS (build it yourself), by [@bastiman85](https://github.com/bastiman85):** the app itself (sign-in, Core Audio,
  Now Playing, the menu bar, the window buttons) ([#16](https://github.com/shadesofdeath/ShadeTube/pull/16)); song-change notifications
  ([#18](https://github.com/shadesofdeath/ShadeTube/pull/18)); ⌘ works as Ctrl and shortcuts show as ⌥⇧⌘ ([#19](https://github.com/shadesofdeath/ShadeTube/pull/19)); song recognition from the
  microphone ([#24](https://github.com/shadesofdeath/ShadeTube/pull/24)) and, on macOS 14.2+, from the system sound ([#32](https://github.com/shadesofdeath/ShadeTube/pull/32)); pausing when
  headphones or a Bluetooth device go away ([#26](https://github.com/shadesofdeath/ShadeTube/pull/26), [#33](https://github.com/shadesofdeath/ShadeTube/pull/33)); start at login
  ([#28](https://github.com/shadesofdeath/ShadeTube/pull/28)); a self-contained `ShadeTube.app` from `packaging/macos/bundle-app.sh`
  ([#27](https://github.com/shadesofdeath/ShadeTube/pull/27)); builds before macOS 27 ([#29](https://github.com/shadesofdeath/ShadeTube/pull/29)). There is no macOS download yet.

## 0.14.5 — 2026-12-03

- **New: smart shuffle plays Spotify's own picks on Spotify playlists and Liked Songs** (signed in). Turning smart
  shuffle on asks Spotify for a fresh set of its Smart Shuffle recommendations for the list. ShadeTube mixes them in
  as before, after every 3-4 of the list's own songs. Everywhere else (YouTube Music, local lists, albums, not
  signed in, or when Spotify doesn't answer) the recommendations come from the same sources as before. A recommended
  song in the queue or its menu now has **"Bu şarkıyı önerme"**: it leaves the queue at once and Spotify is told, so
  it stays out. Both change the list's Smart Shuffle picks in your Spotify account too, so the Spotify apps see the
  same set. By [@BlackSoul1337](https://github.com/BlackSoul1337) in
  [#15](https://github.com/shadesofdeath/ShadeTube/pull/15) ([#10](https://github.com/shadesofdeath/ShadeTube/issues/10)).
- **Fixed on Linux: songs that stopped at YouTube's "Sign in to confirm you're not a bot".** On some networks YouTube
  flags the IPv6 address and not the IPv4 one, or the other way round. ShadeTube now tries the other one and keeps
  the one that works for the session (not through a proxy: the proxy decides the route). Windows is unchanged. By
  [@bastiman85](https://github.com/bastiman85) in [#13](https://github.com/shadesofdeath/ShadeTube/pull/13).
- For contributors: a [contributing guide](https://github.com/shadesofdeath/ShadeTube/blob/main/CONTRIBUTING.md), a pull request template and bug report / feature request
  forms.

## 0.14.4 — 2026-12-03

- **Fixed: "Karıştır" in a list's header paused the list instead of shuffling it.** On a list that was playing (Liked
  Songs, a playlist, a Blend, a smart or rule-based list) the button paused it, and on a paused one it resumed in the
  old order. Shuffle never turned on. Now it turns shuffle on and starts the list again from a random song; the play
  button works as before. Fixed by [@BlackSoul1337](https://github.com/BlackSoul1337) in
  [#9](https://github.com/shadesofdeath/ShadeTube/pull/9).
- **For developers: the groundwork for macOS.** The modules now build on macOS on top of the Linux sources, with
  Homebrew's libraries (`build-mac.sh`, docs/DEVELOPMENT.md). The app itself is not on macOS yet. Windows and Linux
  are unchanged. By [@bastiman85](https://github.com/bastiman85) in
  [#14](https://github.com/shadesofdeath/ShadeTube/pull/14).
- The README thanks the people who contributed code.

## 0.14.3 — 2026-12-03

- **Fixed on Linux: the Spotify sign-in window could stay open** and the account was never saved
  ([#7](https://github.com/shadesofdeath/ShadeTube/issues/7)). When two checks of the login cookie answered at once,
  the window was not closed. Fixed by [@andrsrjld](https://github.com/andrsrjld) in
  [#8](https://github.com/shadesofdeath/ShadeTube/pull/8).
- **Fixed on Linux: the AppImage did not start on Arch and other distributions with libjpeg-turbo 3**
  ([#7](https://github.com/shadesofdeath/ShadeTube/issues/7)). It carried a libjpeg of its own, which the system's
  GTK and libtiff then used too. ShadeTube's JPEG decoder is now built into the app, so the system's libraries keep
  their own. The AppImage's system requirements (GTK 4, WebKitGTK 6.0) are listed in the README for Ubuntu, Arch and
  Fedora.

## 0.14.2 — 2026-12-03

- **Fixed: Windows' own window buttons over ShadeTube's, with Windhawk** ([#6](https://github.com/shadesofdeath/ShadeTube/issues/6)).
  Theming mods that work from inside every app (Windhawk's Translucent Windows) keep the window's frame extended,
  which 0.14.1 could not undo, so with Mica on Windows' minimize, maximize and close buttons still showed next to
  ShadeTube's. ShadeTube now notices this and uses Windows' buttons in place of its own: one set of buttons that
  work as on any window (snap layouts included). Without such a mod nothing changes.

## 0.14.1 — 2026-12-03

- **Fixed: Windows' own window buttons over ShadeTube's** ([#4](https://github.com/shadesofdeath/ShadeTube/issues/4)).
  With Mica on, theming tools that change every window (Mica For Everyone and the like) made Windows draw its
  minimize, maximize and close buttons behind ShadeTube's translucent title bar, where they showed next to ShadeTube's
  own. ShadeTube now keeps its window's frame as it set it, so only its own buttons show.
- **One-color tray icon** ([#5](https://github.com/shadesofdeath/ShadeTube/issues/5)): *Settings → Window and system*
  can show the ShadeTube icon in the notification area in white like Windows' own icons (dark on a light taskbar, and
  it follows when Windows switches).

## 0.14.0 — 2026-12-03

- **ShadeTube for Linux**: ShadeTube now runs on Linux (x86_64) too, from the releases page: a Flatpak for any
  distribution, an AppImage, and a .deb for Ubuntu 24.04 / 26.04 and the distributions based on them. It is
  the same app as on Windows: the same screens, fonts, themes and animations in a GTK 4 window with ShadeTube's own
  title bar, and the same player (gapless playback, crossfade and AutoMix, the equalizer, headphone correction,
  loudness normalization, speed, the podcast tools, live radio, downloads, local files and the tag editor, song
  recognition, video mode, casting, the phone remote and Listen Together). It plays through PipeWire, PulseAudio or
  ALSA and decodes with FFmpeg.
- **At home on the Linux desktop**: the playing song shows in the desktop's media controls with its cover (GNOME's
  media card and lock screen, KDE, the media keys, playerctl), which can pause, skip, seek, change the volume, shuffle
  and repeat. Song notifications have "Next" and "Like"; the tray icon appears where the desktop shows tray icons
  (KDE, Cinnamon, XFCE; GNOME with the AppIndicator extension); ShadeTube can start at sign-in; Spotify sign-in opens
  in its own window and the session is kept in the system keyring; `shadetube:` links open in the running ShadeTube;
  Discord shows what you listen to. The "Sistem" theme follows the desktop's light / dark setting, and Settings
  describes what Linux does (the desktop's language, scale, proxy and Super key, your Music folder).
- **Light on Linux too**: about 0 % CPU while nothing moves, roughly 150 MB of memory, only the player bar redrawn
  while a song plays, and sharp text and icons on HiDPI screens.
- **One music folder for both systems**: downloads get the same file names on Windows and Linux, so a library on a
  USB drive (exFAT, NTFS, FAT) or a network share works on both; playlists exported on Windows import on Linux.
- **Not on Linux yet**: installing updates from inside the app (ShadeTube tells you when a new version is out; install
  the new package), exclusive-mode audio, taskbar buttons and jump lists, global hotkeys (the media keys work through
  the desktop), and keeping the mini player or the video window on top.
- **Windows**: quitting right after start no longer waits for covers that are still loading, and a crash report now
  keeps the last log lines before the crash.

## 0.13.0 — 2026-12-03

- **Cast to a device**: play your music on a Chromecast, a Google / Nest speaker or an Android TV, a DLNA smart TV, AV
  receiver or network speaker, or a Sonos speaker. The new cast button next to the volume (or "Play on a device…" in
  the command palette) lists the devices on your network, the last one used first; pick one and the song carries on
  there from the same second. ShadeTube stays the remote: the queue, next / previous, seeking, likes, lyrics and Now
  Playing follow the device, the volume knob sets the device's volume, the phone remote and media keys keep working,
  and DLNA / Sonos devices that support it go from song to song without a gap. The device gets the original stream when
  it plays that format, otherwise a decoded version (the equalizer and loudness normalization don't apply there).
  "This computer" in the same list brings playback back at the same position; if the device goes away, playback comes
  back here paused, and closing ShadeTube stops the device. The first time, Windows Firewall asks: allow private
  networks so the device can fetch the music.
- **AutoMix**: songs can now flow into each other like a DJ mixes them. Pick "AutoMix" under Settings › Sound ›
  Song transitions (next to Off, Crossfade and Smart, each explained in one line). ShadeTube listens to the end of the
  playing song and the start of the next one, finds their beats, bars and phrases, and starts the next song on a
  downbeat at the start of a phrase — past a silent, spoken or beatless intro — while the current one leaves at the
  start of one of its last phrases, before a fade-out. The next song's tempo is matched to the current one's (up to
  8 % apart, or at half / double tempo) without changing its pitch, and eases back to its own tempo afterwards; the
  beats stay locked over the 4 to 16 bars of the mix, the highs cross smoothly and the basslines swap on the middle
  downbeat, so two kick drums never pile up. "AUTOMIX" shows next to the artist in the player bar while it mixes.
  Songs that have no steady beat or whose tempos are too far apart get the smart crossfade instead; albums played in
  order stay gapless, and podcasts and radio are never mixed. During Listen Together the host mixes and guests follow
  with the smart crossfade.
- **Word-by-word lyrics**: lyrics now fill in word by word - syllable by syllable where the source has them - smoothly
  through each word as it is sung, in Now Playing, the full-screen lyrics and the mini player. They come from more
  sources: Apple Music's lyrics (through Better Lyrics and Paxsenix, Turkish songs included), KuGou and, if you turn it
  on, NetEase, next to LRCLIB and Spotify. Duets put the second singer on the other side, and background vocals show
  as a smaller line under the main one. A new Settings › Lyrics card lists the sources: switch each on or off and put
  them in the order you want (buttons or Alt+Up / Alt+Down). "Wrong lyrics?" lists their results too, downloads save
  word timing in their .lrc, and songs are matched by title, artist and length so another version's lyrics stay out.
- **Radio builder ("Radyo oluştur")**: make your own endless station from up to five picks — artists, songs, genres
  and moods (Sakin, Neşeli, Hüzünlü, Parti…) — with a "Tanıdık ↔ Keşif" slider for how much of your own music (liked
  songs, history, local files) versus new songs it plays, and an optional era (pick a decade, or two for a range).
  New songs come from ListenBrainz' LB Radio and play from the catalog you use (Spotify, YouTube Music or
  MusicBrainz); blocked songs and artists never come up, and the station keeps going as long as you listen. Stations
  are saved with a name and wait on the Radyo page under "Senin istasyonların" and in the command palette
  ("İstasyonu çal: …"); a song's menu offers "Bununla radyo oluştur…". Works signed in or out, no account needed;
  with ListenBrainz connected the stations use its full prompt-based radio.
- **Several queues**: keep up to ten named queues — "Çalışma", "Parti" — and switch between them from the queue
  panel's picker or the command palette. Each queue remembers its songs, its place in the current song, what it was
  playing from, and its own shuffle and repeat. Switching while music plays continues the other queue's song from
  where it was left; while paused it is just shown, ready to play. "Kuyruğu yeni sıraya taşı" moves everything after
  the current song into a new queue. Queues can be renamed and deleted, and all of them come back after a restart.
  When you host a listen-together session, your guests follow your active queue.
- **Ton (musical key)**: ShadeTube now knows the key of your songs: from the file's tag when it has one, else from the
  same analysis that finds the tempo. A new *Ton* column (in any list, from the column header's menu) shows it as a
  Camelot code ("8A") or by name ("A min"), sorts by it, and rule lists get a *Ton* field ("is", "goes well with") and
  sorts. Downloads carry the key in their tags and the tag editor can change it.
- **Akıllı sırala**: put a playlist, an editable Spotify playlist or the queue in an order that flows, by key, tempo and
  an energy curve that starts calm, builds and eases out. A preview shows the current and the new order side by side
  with keys, tempos, how many transitions fit and the energy curves; apply it and undo it from the toast. Songs not
  analysed yet can be analysed on the spot ("Analiz et"), also by fetching their audio (about 4 MB a song, shown
  before you start); songs still unknown go to the end in their old order. Rule lists can sort this way too.
- **Content filters** (Settings › Content filters): **AI-generated music** can be left out of everything ShadeTube
  picks for you — radio, autoplay, smart shuffle and Enhance, Made for you lists, Home shelves and new releases —
  using a community list of about 11 000 AI artists (CennoxX/spotify-ai-blocker with loved.music and Zoundhub),
  refreshed weekly and kept for offline use. *Mark* adds an "AI" label to their songs, in search and on artist pages;
  *Hide* removes them from search and artist pages too. Your own playlists stay as they are, and "Not AI" / "Mark as
  AI" in the song and artist menus correct the list for you. **Explicit content** can be set to *Skip*: songs Spotify
  or YouTube Music mark explicit are dimmed with their E badge and skipped in the queue, radio and autoplay (one you
  click still plays); the queue panel now shows the E badge too.
- **Genres**: your Library's albums and artists get genre chips, any song list's search takes `tür:rock` (or
  `genre:"hip hop"`), and rule-based playlists have a new **Genre** field (contains / is / is not). Genres come from
  your local files' genre tags and, in the background, from MusicBrainz (Settings › Content filters › Learn genres from
  MusicBrainz).
- **Headphone correction (AutoEq)**: Settings › Sound › "Kulaklık düzeltmesi" corrects your headphones' sound with
  a measured profile. Search the AutoEq project's ~8800 headphones and earphones by name (every measurement source is
  listed and credited), pick one and it applies at once, or import a ParametricEQ.txt / Equalizer APO file. Each output
  device keeps its own profile and ShadeTube switches with the device: plug in your earphones and their correction is
  on, go back to the speakers and it's off. A small curve shows what the profile does; it never clips, works on top of
  the 10-band equalizer and follows any sample rate, exclusive mode included.
- **Podcast chapters**: episodes with chapters (from the feed or the audio file's own tags) show them as marks on the
  seek bars, the chapter's name when you point at the bar, a new "Kısımlar" tab in Now Playing with the chapter
  playing highlighted (click one to jump there), and previous / next chapter buttons.
- **Podcast transcripts**: when a show publishes transcripts, Now Playing's first tab becomes "Döküm" and shows the
  episode's words in sync like lyrics, with the speakers' names; click a line to jump to it.
- **Shorter silences and clearer voices for podcasts**: "Sessizliği kısalt" cuts long pauses down without speeding
  up anyone's voice, and "Ses netleştirme" makes speech clearer and evens out quiet and loud voices. Both are in
  Settings › Sound, and each show can have its own setting from its page's menu. ShadeTube tells you how much time
  the silence trimming saved you, overall and per show.
- **Concerts**: artist pages now list the artist's upcoming concerts — date, time, venue and city, festivals marked —
  and opening one takes you to its tickets (a choice when several sellers have them, sold-out ones marked). Home gets
  "Yakınındaki konserler": the concerts of the artists you play most and follow in the cities you set in Settings ›
  Connections, or in the city Spotify guesses from your connection. It works without a Spotify account, for every
  catalog, and checks at most twice a day.
- **Yakında (coming soon)**: announced albums that aren't out yet show up on the artist's page with a countdown
  ("8 days left") and in a new "Yakında" shelf on Home for the artists you play and follow, from Spotify's pre-releases
  and MusicBrainz' future release dates. "Latest release" no longer shows an album that isn't out yet.
- **Şarkı hakkında (about the song)**: a new item in every song's menu and a link next to the credits in Now Playing
  open what Genius says about the song, plus the songs it samples, is sampled in, interpolates, covers, remixes or is
  remixed into — with MusicBrainz' relationships when Genius has none. Click a related song to play it from your
  catalog (or search for it when the catalog doesn't have it).
- **Customize Home**: "Ana sayfayı düzenle" (at the bottom of Home, or in the command palette) lets you drag Home's
  shelves into the order you like — or move them with the arrow buttons — and hide the ones you never use; hidden
  shelves of the open catalog are not even fetched. "Varsayılana dön" brings the original order back. Pin an album, a
  playlist, Liked Songs or an artist from its menu ("Ana sayfaya sabitle") and it sits on a new "Sabitlenenler" shelf at
  the very top. It works on every Home (Spotify, YouTube Music, MusicBrainz, local), new shelves show up where they
  naturally belong, and each Spotify account keeps its own layout.
- **Pause when headphones disconnect**: unplugging headphones, a Bluetooth headset going away or the playing device
  disappearing now pauses the music instead of blasting it from the speakers. Optionally it plays on when the same
  device comes back within 30 minutes. For calls in Teams, Zoom or Discord you can choose to do nothing, lower the
  volume or pause — and it plays again after the call, if ShadeTube was the one that paused it.
- **Snooze a song for 30 days**: tired of a song for now? "30 gün ertele" in its menu keeps it out of playlist and album
  playback, shuffle, radio and autoplay for a month, without blocking it. Snoozed songs are dimmed with an "Ertelendi ·
  12 gün" badge, a click still plays them, and they come back by themselves. Settings › Blocklist lists them, each
  with "Kaldır"; snoozes are kept per account.
- **Private session**: start a "Gizli oturum" from the account menu, the tray or the command palette and nothing you
  play is recorded — no history, stats, recommendations, Blend, Last.fm / ListenBrainz scrobbles or Discord status.
  A chip in the title bar shows it is on. It ends by itself after 6 hours, or when you close the app if you prefer
  (Settings › Connections). Listen together keeps working.
- **Proxy**: Settings › Connections › Proxy now chooses how ShadeTube reaches the internet: System (the Windows proxy
  setting, as before), Off (always direct), or your own HTTP(S) or SOCKS5 proxy with an optional user name and password
  (stored encrypted on this PC) and "Bypass local addresses". Everything goes through it — search, playback, video,
  covers, lyrics, podcasts, radio, the Spotify sign-in window, listen together and Blend, updates — and with SOCKS5 even
  the name lookups happen on the proxy. If the proxy is down, ShadeTube says so instead of quietly connecting without
  it. "Test connection" checks the setting against YouTube. Changes apply at once, no restart needed (an open Spotify
  sign-in window uses them once it is opened again).
- **Support ShadeTube**: a small, closable card on Home — and "Destek ol" in Settings › About, the command palette and
  the tray menu — lets you buy the developer a coffee (buymeacoffee.com/berkayay). Closing the card hides it for 60 days.

**Fixes**:

- Podcast episodes from Buzzsprout (and other hosts that refuse browser-like requests) play again when streamed;
  before, they failed at once and only downloaded episodes played.
- Playback no longer stops dead when the next song fails to load in the last seconds of the current one (a dropped
  connection, YouTube refusing its stream, a jump to the end of a song): it is retried or skipped like any song that
  fails.
- When the audio device can't be used — another app holding it exclusively, no output device, headphones unplugged
  before Windows switches to the speakers — ShadeTube no longer skips through your queue, deletes songs from the song
  cache or shows a song "playing" frozen at 0:00. It says once that the device couldn't be opened, waits on the same
  song at the same spot and plays on as soon as the device is back.
- Seeking while a song or a podcast episode is still loading now starts it there instead of jumping back to 0:00 (this
  also kept listen-together guests from following the host to the right spot).
- A crossfade into a song shorter than the fade no longer cuts the outgoing song off with a click: it keeps fading
  out under the song after it.
- A crossfade into a song that turned out to have no audio no longer cut the playing song short and opened the empty
  one again: the playing song now finishes and the empty one is passed over.
- **Spotify after a network drop**: a token renewal that fails no longer repeats every 2 seconds for as long as the
  app runs. It waits longer after each failure (from about 5 seconds up to 5 minutes) and tries again at once when
  Windows reports the connection is back. Requests Spotify answers with "not authorized" get a fresh token
  automatically, and many of them at once share a single renewal.
- **Spotify sign-in that ended elsewhere**: when Spotify no longer accepts the saved login (signed out on another
  device, expired), ShadeTube says so with a small notice, "Spotify oturumu sona erdi", whose "Tekrar bağlan" opens
  the login; the title bar, the account menu and Settings show it until then, and it stops asking Spotify with the dead
  login.
- **Starting without a connection**: a start while offline no longer leaves Spotify logged out for the whole run. The
  saved login is kept, the title bar shows "Çevrimdışı" and Settings offers "Tekrar dene", and it connects by itself as
  soon as the network is back.
- **Wrong songs after a refused video**: when YouTube refuses the best match, only other results that really match
  the song are tried, and a stand-in is remembered only when it is a confident match.
- **Song matching across languages**: titles and names in other alphabets and with accents (Turkish, German, French,
  Vietnamese, Cyrillic, Greek and more) now match whatever their case or accents, so "ŞARKI" finds "şarkı" and
  "Beyonce" finds "Beyoncé".
- **Covers and podcasts can't be redirected into your network**: a cover or podcast address from the internet that
  redirects to a device on your local network is refused at every step of the redirect, not only at the first address.
- **Closing ShadeTube during a download or a sync could leave it running without a window.** A download, a
  sync listing or a playlist import that was still working kept going after the window closed and could use parts of
  the app that were already shut down. Closing now stops them first and waits for them, so ShadeTube ends promptly
  (an interrupted download is downloaded again at the next start). Starting ShadeTube again while it is still closing
  now waits for it to finish and then opens, instead of doing nothing or running twice.
- **A power cut could empty or damage your library, settings, downloads list and other saved data.** Every file
  that holds your data (library, settings, downloads, playlists' rules, smart lists, podcasts, radio favorites,
  accounts, blends, lyrics timing, tempo, matches, the queue...) is now written to the disk completely before it
  replaces the old one, and the previous copy is kept. If a file is damaged anyway, ShadeTube loads the last good copy,
  keeps the damaged file next to it instead of overwriting it, and tells you once.
- **Some downloads could not be found again or ended up in the wrong folder.** Long names cut in the middle of
  an emoji, names that ended in a space or a dot at the length limit and Windows' reserved names (such as "CON" or
  "COM1") now make valid file and folder names. Downloads saved with such a broken name by 0.12 are found and renamed
  at the next start.
- **Removing a download could delete the file another copy of the same song was playing from.** When the same
  song is downloaded from two catalogs, they now share one file, and it is deleted only when the last of them is
  removed.
- **Songs you queued for download were forgotten when ShadeTube closed.** They are now kept and continue at the
  next start, like synced downloads already did.
- A graphics driver update, reset or crash no longer closes ShadeTube: the window recovers wherever the GPU loss
  shows up (resizing, starting a frame, presenting), and a frame that still fails is drawn again a moment later.
- Less battery while nobody looks: no drawing (the playing wave, glides, the blinking caret) while the PC is locked,
  the display is off, the window is on another virtual desktop or completely covered by other windows. Measured
  on a Debug build while a song plays: locked 15-16 % → 2-4.5 % of a CPU core, covered 14-25 % → 4-5 %; an idle
  focused search field 1 % → 0.15 %.
- Text fields: AltGr letters type (AltGr+A no longer selects everything on a Polish keyboard), Ctrl+Z / Ctrl+Y undo
  and redo, emoji and accented letters are one step for the caret, Backspace and Delete, the input method's window
  sits at the caret, and the caret stops blinking after a few seconds and while the window is in the background.
- Covers that failed to load (no connection, a server error) are tried again — at once when the internet comes
  back — instead of staying blank until a restart; a song's cover color no longer goes missing when its small
  cover was already loaded.
- Long menus fit in the window and scroll (wheel, keys, a slim scroll bar); "Add to playlist" lists every playlist
  again and has a filter field on top.
- Enter never confirms a destructive dialog ("Delete", "Uninstall"): it cancels, with or without the keyboard focus
  ring; deleting takes a click, or Tab and Enter.
- Clearing the queue can be undone from the toast ("Undo").
- Back returns to the same scroll position also when the page was left again before it had loaded.

## 0.12.0 — 2026-11-27

- **Two editions: portable and setup**: every release now comes as the portable zip, as before, and as
  `ShadeTube-<version>-setup.exe`, a setup with its own window drawn in ShadeTube's style (dark or light like the app,
  the same fonts, buttons and switches, the record spinning while it works). It installs for your user only, without
  admin rights, into `%LOCALAPPDATA%\Programs\ShadeTube` or a folder you pick, with a Start menu shortcut, an optional
  desktop shortcut, "Start with Windows" and "Open ShadeTube when done". Run it again to update, repair or uninstall
  (with "Keep my settings and library"); a ShadeTube that is open is closed first, saving everything. It checks the
  copy of ShadeTube it carries before installing anything, and package managers can run it silently (`/S`, `/D=`).
  Settings › About no longer offers "Install on this PC"; an installed copy keeps its "Uninstall" there and in
  Windows' Installed apps, and both editions keep updating themselves.
- **Lyrics synchronizer**: lyrics that are only plain text, missing or badly timed can now be timed by hand. Open it
  from "Wrong lyrics?" › Sync…, the Sync chip in Now Playing's lyrics or the command palette, paste or edit the text,
  then tap Space (or Enter) as each line starts while the song plays — slower playback, a step back, ±0.1 s nudges,
  5 s seeks and undo help get it right — and check the result in a preview that looks like the real lyrics view. Save
  keeps it as the song's own lyrics (they win over online ones and stay after a restart) and, for downloaded and local
  songs, writes the .lrc next to the file. Export saves an .lrc anywhere, and "Send to LRCLIB" shares your timing with
  everyone — only when you press it, after a clear "this becomes public" confirmation.
- **Find a song by its lyrics**: type a line you remember into Search and a new "Lyrics" tab lists the songs it's from,
  with the matching line highlighted — in any language, even with typos or missing accents — ready to play from your
  catalog (Spotify, YouTube Music or MusicBrainz). The command palette's "Find a song by its lyrics" opens it directly.
- **Şarkıyı tanı (recognize a song)**: what's that song in a video, a game, a stream or on the radio in the room?
  Click the new button next to the search field (or use the command palette, or give it a key, even a global one):
  ShadeTube listens for a few seconds to what your PC is playing, or to the microphone, and names the song with its
  cover, album and year. Play it, like it, add it to a playlist or start its radio right from the card; "Yanlış mı?"
  listens again. ShadeTube never listens to its own playback, a live wave shows that it is hearing something, and it
  says so plainly when nothing is playing, the microphone is off or another app holds the speakers. Your recent finds
  stay in a short list you can clear. No account needed; the audio never leaves your PC, only a fingerprint of it is
  sent for the lookup.
- **Import from Deezer, Apple Music and TIDAL**: paste a public playlist link from any of them (in Search, or Ctrl+V
  anywhere), or pick "Deezer'dan / Apple Music'ten / TIDAL'dan içe aktar…" under "İçe aktar", and ShadeTube reads the
  whole list — long ones included — without an account, finds every song in the catalog you use (Spotify, YouTube
  Music or MusicBrainz; with Spotify and MusicBrainz exactly by the song's ISRC code where the service gives one) and
  makes a local playlist with the list's name, description and cover. A progress window shows how far it got and can
  be stopped; before importing you see how many songs were found and which ones weren't, and choose whether those
  are added by name anyway. A pasted album link opens that album in your catalog, a song link plays the song, and
  Deezer's short share links work too. A private or region-locked list says so instead of failing silently.
- **Visualizer**: press V (or the new button in Now Playing and, on wide windows, in the player bar, or "Görselleştirici"
  in the command palette) and whatever plays fills the window in the colours of its cover. Four looks: *Spectrum*
  (thin bars with falling peaks), *Ring* (the round cover with the spectrum around it and a ring on every beat),
  *Wave* (the sound's waveform as one flowing line) and *Aurora* (slow curtains of light that brighten with the bass,
  the mids and the treble). Switch with the chips at the top or 1-4; the song, a thin progress line and the sung lyric
  line stay in view, the controls and the pointer fade away when you leave the mouse alone, and F or a double click
  makes it truly full screen. Works for songs, your files, radio stations and podcasts, in every theme; it rests calmly
  when paused, uses no power while hidden, and follows "Reduce motion" with a slow, gentle version. Your mode is
  remembered.
- **Smoother, sharper lyrics**: the lyric lines in Now Playing, the full-screen lyrics and the wide mini player now have
  clean, smooth edges at every size and interface scale, also while they glide, instead of slightly stepped ones. A
  new line no longer jumps to its bigger size: it grows and brightens while the one before eases back, and the lines
  around them follow without a jolt. In the full-screen view the sung part fills in behind a soft edge instead of a
  hard cut, and the fill moves fluidly. "Hareketi azalt" keeps everything instant. Drawing the lyrics this way also
  costs less than before.
- **Romanization for Japanese, Korean and Russian / Ukrainian lyrics**: a "Romanizasyon" button next to "Çeviri" (in
  Now Playing and the full-screen lyrics) shows each line in Latin letters under the original, above its translation
  when that is on too. Korean follows the official Revised Romanization with the way words are actually pronounced
  (같이 → gachi, 국물 → gungmul, 신라 → silla); Japanese kana become Hepburn romaji, and kanji get their readings
  from Windows when its Japanese language support is installed (otherwise they stay as written); Russian and Ukrainian
  use their common Latin spellings. It works offline, is remembered like Çeviri and is kept per song.
- **Rule-based playlists ("Kurallı liste")**: build a playlist from rules instead of picking songs — "released after
  2020, played fewer than 50 times, artist is not X, liked, longer than 3 minutes, BPM between 150 and 175, sorted by
  last played, at most 100 songs". Rules cover title / artist / album, release year, length, BPM, play and skip
  counts, first / last played, date added and liked, liked / downloaded / local file / explicit, in or not in a
  playlist and the source catalog, with "all" or "any" and one level of rule groups, any sort order (or a random
  order that changes daily) and a limit in songs or minutes. The editor shows the matching songs live while you type.
  The songs come from what ShadeTube knows on this PC: your liked songs, your playlists (Spotify's too), saved albums,
  local files, downloads and your listening history, each song once. The list sits with your playlists in the sidebar
  and the Library, plays, shuffles, downloads, exports and queues like any playlist, updates itself when its sources
  change, and "Save as playlist" freezes it. Rules can be exported and imported as a file.
- **BPM for your songs**: ShadeTube now knows the tempo of songs. It reads BPM tags of local files and measures the
  rest itself, quietly in the background — local files, downloads and songs in the song cache, a few a minute without
  slowing playback (Settings › Local music turns it off). Add a "BPM" column to any song list from the column header's
  menu, sort by it, keep only a tempo range (presets for calm, walking, upbeat and running, or type `bpm:150-175` in a
  list's search), see the tempo in Now Playing's About tab, and set or fix it in the tag editor.

## 0.11.0 — 2026-11-27

- **YouTube Music as a catalog**: without a Spotify account, pick "YouTube Music ile keşfet" on the start screen (or
  Settings › Spotify account) and search, albums, artists, playlists and Home come from YouTube Music, no Google
  account needed. Search finds songs, albums, artists and playlists with a top result and more of each kind on
  request; artist pages have top songs, the complete discography, fans also like, featured playlists and an About
  with the artist's story; Home brings YouTube Music's mixes, new releases, trending songs, charts and top artists, and
  the Search page its moods & genres. Every song plays exactly the recording YouTube Music lists, never a guessed match
  (and plays from the song cache offline). Radio and endless playback use YouTube Music's own mixes, so the music keeps
  going. Likes, local playlists, downloads, offline sync, credits, Blend and stats work as before; a YouTube Music
  playlist can be copied into a local one, and pasted music.youtube.com album and artist links open their pages.
- **Video mode shows the official music video**: when a song plays from an audio-only upload (an Art Track, the usual
  case), video mode now finds the artist's official music video and plays its picture against ShadeTube's audio. It
  listens to both to line them up, so a video with a spoken intro, a pause or a different edit still runs in sync, and
  parts the video doesn't have briefly show the cover instead. Lyric videos, live versions, covers and videos that
  aren't the same recording are never shown. The right click on the video button (or the "…" on the video) opens a
  menu to turn this off, pick another video ("Wrong video?") or hide a video for that song.
- **Fixed: some songs were skipped the moment they started**: a few of YouTube's album uploads ("Art Tracks") in AAC,
  most often with Normal quality, played as nothing and jumped to the next song. They now play (also from the song
  cache), starting exactly on their first note.
- **One thin icon style everywhere**: the player bar's light outline icons now run through the whole app — sidebar,
  title bar, page headers, menus, song rows, cards, settings, toasts, the queue, Now Playing, the mini player, the
  command palette, the taskbar buttons and the phone remote. Every icon has the same line weight and size and is drawn
  to the pixel grid, so it stays sharp at 100 % and every interface scale. Only "on" states are filled: a liked song's
  heart (now the same solid heart in the player bar as in the lists), a downloaded song's check disc and the
  playing bars. The big play buttons in page headers got the player bar's outline play / pause.
- **A new artist page**: the artist's wide header photo behind the name, verified badge, monthly listeners and
  followers, and play, shuffle, follow, radio and block side by side. Popular songs (five, or ten with "Show more") sit
  next to the artist's own pick and the newest release. The discography switches between popular releases, albums,
  singles and EPs, compilations and "appears on" with chips, and "See all" opens the whole group as a grid you can sort
  by newest, oldest or name. Below: fans also like, playlists featuring the artist, and an About card with the
  biography (from Wikipedia without Spotify), top cities, genres and links to the artist's website and social profiles.
- **A new search**: a top result card in the artwork's colors beside the top songs, then a row per kind of result, with
  chips to show one kind. Results update as you type without flashing empty (the previous results stay dimmed until the
  new ones arrive), and typing back shows earlier answers at once. Move through the results with the arrow keys, Enter
  plays or opens, Ctrl+Tab switches the chips. Recent searches now remember the artists, albums and songs you opened,
  with their covers.
- **Song cache**: songs you have played are kept on this PC, so playing them again starts instantly, downloads
  nothing and works without internet, with the same loudness and SponsorBlock skips. Up to 1 GB by default (500 MB to
  5 GB, or off) in Settings › Library and storage, where you also see how much it holds and can clear it; the songs
  you haven't played for the longest make room first, and it never fills a nearly full disk. Downloading a song you
  have played converts the copy on disk, even offline, and the cached copy then goes away.
- **Song credits**: see who made a song (performers and the instruments they played, writers, producers, engineers)
  and the label it came from, in Now Playing's About tab and through "Credits" in any song's menu. They come from
  Spotify when you're connected and from MusicBrainz otherwise (also for your own files); every credited artist opens
  their artist page.
- **Wrong lyrics? Pick the right ones**: when the lyrics shown don't belong to the song, "Wrong lyrics?" in Now
  Playing (or the search button in full-screen lyrics) lists what LRCLIB has for it, with each version's length
  against the song's, synced or plain, and a preview, under a search you can edit. Or use Spotify's lyrics, load your
  own .lrc / .txt file, or turn lyrics off for that song. ShadeTube remembers your pick for the song, and you can go
  back to the automatic choice at any time.
- **Redesigned song lists**: hovering a song slides in "add to queue" and "more" next to the heart without moving
  anything; click a column header to sort (the sort menu follows), right-click it to show or hide the album, date added
  and play count columns; columns give way gracefully as the window narrows; the header stays at the top while you
  scroll. Selecting several songs shows one clean block with check boxes and a count, Shift + arrows extend it and
  Escape clears it. The playing song is easier to spot, and the explicit, downloaded, recommended, blocked and local
  marks share one look everywhere. Dragging songs shows a small card with the cover and how many songs come along.
- **A clearer queue**: "Now playing" with its progress, then the songs you queued yourself ("Next in queue") apart from
  what plays next from the album or playlist. Remove a song with the × that appears on hover, drag a song and it
  follows the pointer, and save or clear the queue from its header.
- **A tidier Library**: one toolbar with the search, how many items show, the sort and a grid / list switch; list rows
  follow the compact density.
- **Loading, empty and error states everywhere**: soft placeholder shapes that shimmer together while pages load (still
  with reduced motion), friendly empty pages with one useful action, and clear error and offline messages with a retry
  button.
- **One design across the new features**: the artist, search, YouTube Music, profile, Blend, podcast, credits and
  lyrics-picker screens share the same loading placeholders and empty / offline states, "Add to queue" now plays your
  queued songs before the rest of the album or playlist (like Spotify), the queue panel and Now Playing's "Wrong
  match?" / "Wrong lyrics?" links work with the keyboard, artist photos from Wikipedia load again, and the playing
  animation no longer wakes high refresh-rate displays more than 30 times a second.
- **Every page in step**: Library, Downloads, Local files, Podcasts, Radio, Stats, New releases and profiles now share
  one page header (the same title sizes, shrinking on narrow windows and at large interface scales instead of being
  cut off, the main button always on the right, the way back from a folder or list as a "←" button), the same spacing
  between sections and the same card size as Home and Search. Local files has its tabs under the title and the round
  search box like the Library; Podcasts' commands are plain buttons, a show's episodes sort and search like an album;
  New releases filters with the same chips as Search. An empty playlist greys out play, shuffle and "Enhance", songs
  of an imported history no longer show "00:00", a failed download says why, and the keyboard moves through a page in
  the order you see it (the Library's and Local files' tabs and Radio's genres are one stop each, arrow keys move
  between them).
- **Several Spotify accounts**: add more accounts and switch between them from the account menu in the title bar (click
  "SPOTIFY · your name"), Settings › Spotify account or the command palette, without logging in again. The music and
  the queue keep playing. Each account keeps its own library, playlists, friend activity, new releases, listening stats,
  smart lists and blocklist; settings, themes, downloads and local files are shared. Signing in to another account
  never signs the others out, and "Log out" leaves only that account (another one takes over). Your current account
  moves over on its own, with all its history.
- **Song notifications**: turn on Settings › Window and system › "Notify when the song changes" to get a Windows
  notification with the cover, title and artist, plus Next and Like buttons, when a new song starts while ShadeTube is
  out of sight. Each song replaces the last one; nothing shows while the mini player is on screen, when you skip with
  the media keys (Windows shows the song itself) or in full-screen apps.
- **Blend**: one shared playlist made from your taste and a friend's (or several friends'), like Spotify's Blend but
  with no accounts and no server. Create a Blend from "Made for you", send the invite link, and when your friend opens
  it in ShadeTube you both get the same list: the songs you both love first, then one pick from each of you in turn,
  every song marked with whose taste it is, plus a taste match percentage. You see exactly which songs and artists
  will be shared before anything is sent (your top 50 songs and 30 artists of the last six months, nothing else), and
  it is end-to-end encrypted. You don't need to be online at the same time. Refresh it, save it as a playlist or leave
  it whenever you like.
- **Listen together with podcasts and radio**: podcast episodes (at the host's speed) and internet radio stations are
  now shared with your guests, not just songs. Guests on ShadeTube 0.10.0 keep working; they just sit out podcasts
  and radio.
- **Listen together survives a restart**: if the host closes or restarts ShadeTube (an update, a crash), the session
  continues when the app is back within 10 minutes; guests wait and follow again by themselves. A guest whose app
  restarts rejoins on its own too.
- **Opus and Ogg everywhere**: ShadeTube now decodes Opus and Vorbis itself, so YouTube's best audio (Opus, about
  160 kbps) plays on every Windows, with no codec extension needed. Your `.ogg`, `.oga` and `.opus` files show up in
  Local files with their tags, covers and exact lengths, and Ogg Vorbis radio stations play too. Seeking, gapless
  playback, crossfade, volume normalization (including R128 / ReplayGain tags) and speed all work with them.
- **Exclusive mode**: Settings › Sound › "Exclusive mode (WASAPI)" gives ShadeTube the output device to itself: songs
  play at their own sample rate without the Windows mixer, and the settings show the format the device runs at (or
  why it fell back to shared mode). Other apps are silent while it plays; pausing frees the device.
- **Search finds playlists, podcasts and profiles**: with Spotify connected, the new search also has Playlists,
  Podcasts and Profiles chips and rows, and the top result is the one Spotify itself puts first. A kind's own chip loads
  more with "Load more". Playlists open as usual, a profile opens a page with that person's public playlists, and a
  podcast opens in Podcasts through its public feed. Pasted Spotify podcast and profile links open them too.
- **Your Spotify podcasts in Podcasts**: the shows you follow on Spotify appear on the Podcasts page, each matched to
  its public RSS feed by name and publisher. "Import Spotify podcasts" lists them all: the matches to subscribe to
  (you pick which), the ones you already follow, and the ones with no public feed. Spotify exclusives can't play in
  ShadeTube, so they are shown as "Only on Spotify" with a link to open them there instead of quietly disappearing. A
  wrong match can be undone from the show's menu ("Wrong podcast?").
- **Last.fm and ListenBrainz history in Stats**: next to "Spotify geçmişini getir", bring in years of scrobbles from
  Last.fm (any public profile by user name, with the API key from Settings › Connections, or a lastfm-to-csv /
  lastfmstats / Ghan export file) and ListenBrainz (any profile by user name, or the export ZIP). Big histories come in
  the background with progress and a stop button; whatever was fetched stays, and the next import picks up where the
  last one stopped and only fetches what is new. A play that ShadeTube scrobbled, that is in your Spotify history and
  that is also on Last.fm and ListenBrainz counts once, and imported songs join the same songs, artists and albums in
  the top lists, the year in review and smart lists. Each source can be removed on its own, and with several Spotify
  accounts every account keeps its own imports (an import running when you switch stops and continues when you're
  back on that account).
- **Lighter again**: ShadeTube uses noticeably less memory after you have been using it for a while. Covers are kept
  at the size they are shown, covers of pages you have left behind are let go, the graphics driver is asked to give
  back what it no longer needs, the main window's drawing buffers are freed while it sits in the tray or behind the
  mini player, and large libraries and imported listening histories take less room. After browsing a dozen pages it
  now holds about 30 % less than 0.10 (and a third less graphics memory); the mini player alone needs half the
  graphics memory it did.
- **Polish for the window, the panels and every dialog**: settings controls all line up on the right edge, and pickers
  (language, font, equalizer preset, output device) look like dropdowns. Tooltips name the keyboard shortcut ("Next
  Ctrl+→"), and so do more menu items. Delete buttons in confirmations are red, like delete items in menus, and
  alternatives such as "From file…" sit apart on the left of a dialog. The queue panel got a close button like the
  friend activity and listen-together panels, its button stays lit while it is open, and all three now slide in and
  fade out; the full-screen lyrics and the year in review fade out too (none of it with reduced motion or with
  Windows' animation effects off). The start screen no longer overlaps itself on small windows or at 150 % scale,
  Now Playing's top label no longer runs into "Collapse" in German or Russian, the Tab key walks Now Playing in reading
  order, and without Spotify the catalog (YouTube Music or MusicBrainz) can be switched from the title bar.

## 0.10.0 — 2026-11-23

- **A new Now Playing**: the whole window becomes a slowly drifting gradient made from the cover's colors (text stays
  readable in every theme), with a big cover, large clickable title and artists and the player controls right under
  them. Lyrics, the queue and a new About tab (album and artist details, similar artists, episode notes, station
  details) sit beside the cover on wide windows and stack on narrow ones. It uses about half the CPU and GPU it did.
- **Video mode**: the new video button (or Ctrl+Shift+V) shows the song's music video in Now Playing, or in its own
  resizable window with always-on-top and full screen. The video is silent and follows ShadeTube's own audio, so the
  equalizer, crossfade, speed, SponsorBlock and listen together keep working. Songs that are only a still picture on
  YouTube show their cover instead. Quality (480p / 720p / 1080p) is in Settings › Playback.
- **Song preview**: press and hold any song, album, playlist or artist to hear about 20 seconds of it. What's playing
  fades out, waits exactly where it was and continues when you let go. Also in the song menu ("Preview") and on the P
  key; Settings › Playback switches it to menu-only or off.
- **Theme studio**: new hand-tuned themes (AMOLED, Nordic, Sepia, Graphite, Pastel, Snow) in a live preview gallery,
  with a separate theme for dark and light mode. Mix your own accent with a real color picker or use the theme's own
  color, choose sharp, default or round corners and any installed font. Duplicate a theme to make your own, and share
  it by exporting or importing theme files.
- **A new Home**: a time-of-day greeting, a "continue where you left off" card in the cover's colors, a quick-access
  grid of your lists, and shelves that scroll sideways with arrows and edge fades.
- **The sidebar keeps room for your playlists**: less used pages fold under "More" (remembered; also in the command
  palette), and on short windows the menu gets tighter or scrolls instead of squeezing the playlists.
- **Page transitions**: pages change with a short slide and fade, mirrored when you go back. Open an album, playlist,
  smart list or podcast from its cover and the cover flies into the new page's header, and back to its card on return.
- **Collapsing headers**: on album, playlist, Liked Songs, smart list, podcast and artist pages the cover and title
  shrink into a compact sticky bar with play and shuffle as you scroll, over a soft tint of the cover's color. Artist
  banners scroll with a parallax effect.
- **Menus, dialogs, toasts and tooltips** have one new look: a thin outline, a soft shadow and a frosted-glass
  background that blurs what is behind them (opaque when Windows' transparency effects are off). They open and close
  with short animations, and menus gain real submenus, a gliding highlight, shortcut hints and type-to-jump.
- **Small animations everywhere**: cards lift on hover with a play button that slides in, the heart pops when you like
  a song, and the playing song's row shows live equalizer bars that freeze when you pause.
- **Mini player in three sizes**: a slim strip, a resizable square cover whose controls fade in on hover, and a wide
  view with the current lyrics line. Switch with the mode button, the right-click menu or Ctrl+1 / 2 / 3; it snaps to
  screen edges, remembers where each mode was, and "always on top" can be turned off (Ctrl+T).
- **Lyrics share card**: pick 1–6 lines in Now Playing or the full-screen lyrics and get a card with the cover, title
  and artist (gradient, blurred cover, dark or light; square, story or wide), to copy or save as a PNG.
- **Year in review**: a story of your listening for any year or the last 12 months, computed on your PC: minutes, top
  songs, artists and albums, when you listened, your longest streak and discoveries. Start it from Stats or the
  command palette; save or copy any card as an image, play or save your top songs.
- Every animation follows "Reduce motion" and Windows' animation effects setting; page transitions have their own
  switch in Settings › Appearance.

## 0.9.1 — 2026-11-12

- **Fixed: the window could open with its title bar above the screen.** On the first start the window was 1440 × 900
  at the display scale, which is taller than many screens (e.g. 1920 × 1080 at 150 %, or any laptop at 175 %), so
  its top edge was off screen and it could not be moved. It now fits the screen, and a saved position on a monitor
  that is no longer connected is brought back too. Windows on a monitor left of or above the main one now reopen there.
- **Mica**: after turning it on, Settings shows a "Restart" button right below it (Mica needs a new start of
  ShadeTube; closing the window alone may not be enough).

## 0.9.0 — 2026-11-11

- **A new player bar**: thin outline controls with an outline play / pause ring, and a wave seek bar: the played part is
  a gentle wave in the accent color that flows while music plays and settles into a line when paused. Elapsed and total
  time sit on either side. On a song change the cover and title slide over to the next song. The mini player matches.
- **Smooth scrolling everywhere**: every page and panel (queue, friends, lyrics, command palette) glides with one
  spring-based engine: mouse wheels get a short glide that speeds up when you spin, touchpads follow your finger
  without lag, and PageUp / PageDown / Home / End scroll the page.
- **Resizable sidebar**: drag its edge to make it wider or narrower (double-click resets it); drag it all the way in,
  or press Ctrl+B, and it folds into an icon rail with your playlists as cover tiles.
- **Settings in cards**: Settings are now grouped into collapsible category cards, with a search box that finds any
  setting (Ctrl+F on the Settings page).
- **Accent everywhere**: the title bar logo, the close button, the taskbar / Alt+Tab icon and the tray icon now take
  the color of the song that's playing.
- **Interface scale**: make everything bigger or smaller (80–150 %) with Ctrl + / Ctrl − / Ctrl+0, Ctrl + mouse wheel
  or Settings › Appearance, independent of Windows' display scale.
- **Compact lists**: Settings › Appearance › List density › Compact shows lower rows in every song list and the queue,
  so more songs fit on screen.
- **Mica** (Windows 11, optional): Settings › Appearance › Mica background lets the desktop color show faintly through
  the window. It needs Windows' transparency effects; turning it on takes effect after a restart.

## 0.8.0 — 2026-11-11

- **Listen together**: start a session from the player bar (or the command palette) and share the invite link; friends
  who open it hear the same song at the same moment, in sync to a fraction of a second. They don't need a Spotify
  account: everyone plays the host's exact YouTube recording. Guests add songs to the shared queue (marked with their
  name); the host decides whether guests may also pause, skip and seek, and can remove someone. A guest's own queue
  comes back when they leave. Sessions run over public MQTT servers (or your own) and every message is end-to-end
  encrypted with a key that exists only in the invite link. Podcasts and radio aren't shared.
- **Phone remote**: turn it on in Settings › Phone remote, scan the QR code and your phone's browser becomes a remote
  on the same network: now playing with seek, play / pause, next / previous, shuffle, repeat, like, volume, the queue,
  search and your library, with the current lyrics line. Nothing to install; each phone pairs once and can be
  disconnected from the list.
- **Library views**: a grid or list view, sorting by recently played, recently added, alphabetical or creator / artist
  (remembered per tab) and a "Search in Your Library" filter. Albums and followed artists beyond the first 50 now load too.
- **Local files by folder**: a new Folders view browses your music folders with a path bar; play, shuffle, queue,
  add to a playlist or export a whole folder.
- **Tag editor**: "Edit tags" on a local song, a selection, a folder or a downloaded song changes the title, artist,
  album, album artist, track and disc number, year, genre and cover of MP3, FLAC and M4A files. Fields that differ
  across a selection stay as they are unless you type in them. The file is written next to the original, checked and
  only then swapped in, and everything else in it (lyrics, ReplayGain, the audio itself) is kept as it was.

## 0.7.0 — 2026-10-06

- **YouTube playback recovers by itself**: when YouTube suddenly refuses its own stream links (HTTP 403), ShadeTube
  now notices before playing, starts a fresh YouTube session and tries again, instead of failing song after song until
  a restart.
- **Smarter backup source**: Piped and Invidious servers are tried together; ShadeTube remembers which ones work and
  skips dead ones for a while. SoundCloud can serve as a last resort (Settings › Playback), playing only full-length
  uploads whose length matches.
- **Friend Activity**: see what the people you follow on Spotify are listening to, in a side panel (title bar button,
  command palette or Ctrl+Shift+A). Click a track to play it in the playlist or album they're playing it from, or jump
  to the artist or that playlist. It refreshes every minute, only while the panel is on screen.
- **New releases**: new albums, singles and EPs from the artists you follow (and the ones you play most) on their own
  page, grouped by this week, last week and this month, with an Albums / Singles & EPs filter, a shelf at the top of
  Home and an unseen count in the sidebar. Optional Windows notifications (Settings › Spotify).
- **Edit playlist details**: click a playlist's cover or title (or "Edit details" in its menu or the sidebar) to change
  its name, description and cover picture. Any JPEG, PNG or WebP is cropped to a square for you; works for local
  playlists and Spotify playlists you own.
- **Reorder by dragging**: drag songs (one or a whole selection) within a playlist to put them in your own order;
  Spotify playlists update on your account.
- **Remove with undo**: press Delete to take the selected songs out of a playlist; "Undo" in the toast puts them back
  where they were.
- **Lyrics translation**: a "Translation" button in the lyrics of Now Playing and the full-screen view shows each
  line's translation right under it, still in sync and clickable. Spotify's own translation is used when it has one,
  otherwise Google Translate; it only appears for lyrics in another language, and translations are cached. Pick the
  language in Settings › Playback (default: the app language).
- Fixed: clicking the artist's name in an album header (or in a song list) could crash the app.

## 0.6.1 — 2026-09-29

- **Much less memory in the background**: once no ShadeTube window has been on screen for 30 seconds (minimized, in
  the tray), the whole graphics stack is handed back to Windows and rebuilt on the first frame when you come back.
  Measured on an Intel laptop: about 13 MB instead of 63 MB.
- **Less memory on screen too**: the graphics driver runs without its worker threads, songs are buffered in temporary
  files Windows manages instead of the app's own memory, and the artwork cache is smaller (64 MB): about 45 MB instead
  of 63 MB when idle.
- **Low memory**: when Windows reports low memory, ShadeTube frees its caches at once.

## 0.6.0 — 2026-09-29

- **Smart playlists** ("Made for you" on Home and in the Library): up to three daily mixes of the artists you play
  together, with new songs mixed in (from Spotify's radio when connected, else ListenBrainz), plus This month's
  favorites, Your new discoveries, Rediscover, Forgotten likes, All-time best and a Best of <year> for each year with
  enough listening. Built on this PC from your own listening, refreshed every day, blocked songs left out; play,
  shuffle, queue or save any of them as a playlist. The Stats year view links to its year's full list.
- **Smart shuffle**: press the shuffle button a second time (or turn it on in Settings › Playback) and recommended
  songs that fit the list you're playing are mixed into the queue, one every 3–4 songs, marked "Recommended". They come
  from Spotify's song radios when connected, ListenBrainz's similar artists and your local files; turning smart shuffle
  off takes the ones that haven't played out of the queue.
- **Enhance**: an "Enhance" button on playlists and Liked Songs mixes recommended songs into the list itself. Add one
  to the list for real with "+", hide it with "×"; playing the list plays them in order. It is remembered per list.
- **Playlist import**: turn an M3U / M3U8, XSPF, ShadeTube JSON or CSV file (from Exportify, TuneMyMusic, Soundiiz or
  a plain "Artist - Title" list) into a local playlist: "İçe aktar" in the Library, the sidebar "+", the command
  palette, or drop the file on the window. A preview shows what was found and which rows couldn't be read; logged in,
  you can create it on Spotify too.
- **YouTube playlists**: paste a YouTube or YouTube Music playlist link (or use "YouTube listesinden içe aktar…") and
  it becomes a local playlist that plays exactly those videos.
- **Playlist export**: save Liked Songs, any playlist, an album or the queue as M3U8 (VLC, foobar2000, Winamp…), a
  CSV table that opens in Excel as is, XSPF, or ShadeTube's own JSON. "Dışa aktar…" in the list's menu, the sidebar,
  Library cards and the queue. Downloaded songs and local files are written with their files.
- **Exclude from sync**: take a song out of an offline collection ("Senkrondan çıkar" in its menu, or cancel its sync
  download) and it stays out, even after the next sync. "İndirileni sil" deletes a downloaded song and keeps it from
  coming back. Each synced collection lists its excluded songs, with a way to put them back.
- **Playback speed**: 0.5× to 3× without changing the pitch, from the speed button in the player bar (always there for
  podcast episodes) or the new speed shortcuts; songs and podcast episodes each remember their own speed.
- **Long episodes and big files stay out of memory**: streams over 32 MB (podcast episodes, DJ mixes) are buffered in
  a temporary file and your local files are read in place, so a three-hour episode or a large FLAC no longer costs its
  size in RAM.
- **Smarter crossfade**: a song that has gone silent hands over right away instead of playing its silence, and the next
  song starts at its first sound. Songs of different sample rates (44.1 / 48 kHz) now crossfade and play gaplessly
  too.

## 0.5.0 — 2026-09-29

- **Sound settings** (Settings › Sound): a 10-band equalizer with presets, a preamp and a response graph you drag
  (mouse, wheel or keyboard); crossfade between songs (up to 12 s; an album playing in order stays gapless); and a
  choice of output device: an unplugged one falls back to the Windows default and is used again when it comes back.
- **Volume normalization that works**: every song plays at the same level (quiet, normal or loud), using the
  loudness YouTube measures for each stream and the ReplayGain tags of local files. MP3 downloads keep their level
  through a ReplayGain tag. A look-ahead limiter replaces hard clipping, so boosts never distort the peaks.
- **Internet radio**: a new Radio page with thousands of live stations from radio-browser.info by genre, country,
  popularity or name, favorites and recently played. MP3, AAC / HE-AAC, Ogg Opus and HLS streams play with the song
  on air shown everywhere, reconnect by themselves and pick up live after a pause.
- **Podcasts**: a new Podcasts page. Search Apple's podcast directory, browse the popular shows of your country or
  add any show by its RSS address (self-hosted ones too). Subscribe and see new episodes (with a count in the
  sidebar), pick up where you left off, mark episodes as played and read the show notes in Now Playing. Episodes
  download as published (no re-encoding) for offline listening, and subscriptions refresh in the background.
- **Full-screen lyrics**: a karaoke view over the whole window with large lines that fill as they're sung (word by
  word when the lyrics have word timing), a click-to-seek on every line and controls that fade away. Open it from the
  lyrics header in Now Playing.
- **Lyrics timing**: shift a song's lyrics earlier or later in 0.25 s steps (Now Playing, the full-screen view, or −
  / + there); the correction is remembered per song. Music videos no longer throw lyrics off: the intro and other
  parts SponsorBlock skips are taken out of the lyrics' clock.
- **More lyrics**: when LRCLIB has none (or only unsynced ones) and you're connected, Spotify's lyrics are used. Local
  files and downloads use a `.lrc` next to them or the lyrics in their tags first. The lyrics header names the source.
- **Lyrics in downloads**: MP3 downloads get the lyrics in their tags (synced and plain), and synced lyrics are saved
  as a `.lrc` next to the file (Settings › Downloads).
- **Offline sync**: make Liked Songs, a playlist or an album available offline (the download button in its header, or
  its context menu) and ShadeTube downloads it in the background and keeps it up to date as songs are added. Synced
  collections show their progress in Downloads, with sync now, pause and retry. Settings add a storage limit, waiting
  on metered connections and an option to delete songs that left every synced list; your own downloads are never
  touched.
- **Spotify listening history import**: bring years of listening into Stats from Spotify's data download (the
  extended streaming history or the account data, the ZIP itself or its JSON files). Duplicates are skipped, so
  importing again or importing both files adds nothing; imported plays can be removed on their own.
- **Year in review**: a year picker on the Stats page with the minutes you listened, your top songs, artists and
  albums, your top month and busiest weekday, your longest listening streak, new artists and the first song of the
  year.
- **Listening hours**: a heatmap of when you listen (hour × weekday, local time) for every period.
- **Command palette** (Ctrl+K): one search box for commands, pages, settings sections, your playlists, albums and
  artists, and songs from the catalog. Enter opens or plays, Shift+Enter plays a collection or adds a song to the
  queue; recent picks come first.
- **Custom keyboard shortcuts** (Settings › Keyboard): every action can get a new key combination (click it and press
  the keys), taken combinations move over, and each one or all can be reset. New defaults: Shift+←/→ skip 15 s,
  Ctrl+M mutes, Alt+Home goes home, Ctrl+, opens Settings, Ctrl+Shift+M the mini player; the mini player follows your
  bindings too. The volume keys now also move the volume knob.
- **Global shortcuts**: play / pause, next, previous, volume, mute, like, the mini player and show / hide ShadeTube
  can also get system-wide keys that work while the app is in the background or in the tray (off by default).
- **Start with Windows**, optionally hidden in the tray with your queue loaded but paused. Uninstalling removes it.
- **Spotify playlist folders**: the sidebar shows your Spotify folders (nested ones too) as groups you can open and
  close; the Library page shows them as folder cards.
- **Drag and drop**: drag songs (or a whole selection) from any song list onto a playlist or Liked Songs in the
  sidebar, or into the queue exactly where you want them. Drop music files or folders from Windows Explorer on the
  window to play them at once, or on the queue to add them; a dropped folder can be added to Local files.
- **Open pasted links**: paste a Spotify (open.spotify.com or spotify:), YouTube / YouTube Music or MusicBrainz link
  into Search, or press Ctrl+V anywhere outside a text field. Albums, playlists and artists open; a Spotify track
  plays in its album; a YouTube video plays as a song pinned to exactly that video.
- **Taskbar and jump list**: previous / play-pause / next buttons on the taskbar thumbnail, the playing song's
  progress on the taskbar button (green, yellow when paused, red after an error; Settings › Window can turn it off),
  jump list tasks, and the app's own name and icon in the Windows media flyout.
- **winget and Scoop**: install with `scoop bucket add shadetube https://github.com/shadesofdeath/ShadeTube` and
  `scoop install shadetube/shadetube` (winget once the package is accepted).
- Downloads and local files are prepared ahead from disk too, for gapless playback. YouTube's "stable volume"
  streams (squashed dynamics) are only used when there is nothing else.

## 0.4.0 — 2026-09-28

- **11 UI languages**: Turkish, English, German, Spanish, French, Portuguese (Brazil), Russian, Ukrainian,
  Indonesian, Japanese and Korean. ShadeTube follows the Windows display language; change it in Settings.
- **Radio and autoplay**: start a Spotify radio from a song, album, artist or playlist; with autoplay on, similar
  songs keep playing when the queue ends.
- **Blocklist**: block songs or artists; they are skipped in the queue, shuffle, radio and autoplay, and can be
  managed in Settings.
- **Local files**: add your own music folders (MP3, M4A, AAC, FLAC, WAV, WMA) with tags and embedded covers.
- **Listening stats**: listening time, top songs, artists and albums, and recent plays for the last 7 days, 30 days
  or all time, stored only on your PC.
- **Backup audio source**: an optional Piped or Invidious server, used only when YouTube playback fails (off by
  default).
- **Install and auto-update**: *Install on this PC* (per user, no admin rights, uninstall from Windows Settings) and
  a daily update check that downloads, verifies and installs new versions while keeping your queue.
- **Crash reports**: crash dumps are saved locally (never uploaded) and the next launch tells you about them.
- **Spotify query self-healing**: when Spotify changes its internal query IDs, ShadeTube picks up the new ones by
  itself, without an app update.
- Now Playing frees its artwork backdrop and lyrics when closed, lowering memory use.
- Save the queue as a playlist.
- Recent searches on the Search page.
- Track counts next to playlists in the sidebar.
- Now Playing no longer shows stream source details (bitrate, YouTube / Piped / Invidious); it shows the duration and
  match confidence.

## 0.3.0 — 2026-09-28

- **Light and System themes** next to Dark (Settings › Appearance › Theme), switching live, with theme-aware
  placeholders, shadows and window frame.
- **Full keyboard navigation**: Tab / Shift+Tab with a visible focus ring, Enter / Space to activate, arrow keys in
  lists, the track table, sliders and menus, the menu key or Shift+F10 for context menus, Ctrl+A in track tables.
- Notifications go to the mini player, or to a tray notification, when the main window is hidden.
- Fixed the cancel / retry buttons on Downloads rows.

## 0.2.x — 2026-09-27 to 2026-09-28

- **Downloads**: real MP3 files (320 / 256 / 192 kbps, or the original audio) with tags and cover art, organized by
  artist and album, grouped into collections and playable offline. MP3 downloads have non-music segments removed
  with SponsorBlock.
- **Windows media controls**: media flyout, lock screen and media keys.
- **Scrobbling** to Last.fm and ListenBrainz.
- **Discord Rich Presence** (opt-in).
- **SponsorBlock**: skips non-music and sponsor segments during playback, with privacy-preserving lookups.
- **Sleep timer**, **mini player**, **system tray** icon with close-to-tray, and a single running instance.
- **Spotify library and playlist editing**: like songs, save albums, follow artists; add and remove songs, create,
  rename and delete playlists.
- **Personalized Spotify home**: Made For You, Daily Mixes, Discover Weekly and more.
- Portable zip package.

## 0.1.0 — 2026-09-27

- First version: a native Windows music player with its own Direct2D interface.
- **Spotify login** with your normal account in a built-in window; no developer app needed. The session is stored
  encrypted.
- Browse your **library**, playlists, albums and artists, and search.
- **YouTube playback**: each track is matched to a YouTube video, with gapless preloading and a *Wrong match?* picker.
- Synced **lyrics** from LRCLIB.
- **MusicBrainz mode**: use ShadeTube without a Spotify account by browsing the open MusicBrainz catalog.
