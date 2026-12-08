#pragma once
// User settings persisted as JSON in %LOCALAPPDATA%\ShadeTube\settings.json.
// Access from the UI thread only. Call markDirty() after changes; App flushes with a debounce.
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace st {

enum class RepeatMode { Off, All, One };
// High = best bitrate (opus/aac), Normal = <=128 kbps AAC, Max = High asked with the YouTube Music sign-in: YouTube
// Premium's 256 kbps audio where the song has it (youtube/PremiumSession). Max comes last: saved values stay valid.
enum class AudioQuality { High, Normal, Max };
// Kapaktan (the playing cover) / Sabit (fixedAccent) / Temadan (the theme's own accent; app/ThemeStudio).
enum class AccentMode { Dynamic, Fixed, Theme };
// Koyu / Açık / Sistem (Sistem follows Windows' app mode: Personalize\AppsUseLightTheme).
enum class ThemeMode { Dark, Light, System };

struct WindowPlacementData {
    int x = -1, y = -1, width = 1440, height = 900;
    bool maximized = false;
};

struct Settings {
    // Playback
    float volume = 0.7f;
    bool shuffle = false;
    RepeatMode repeat = RepeatMode::Off;
    AudioQuality quality = AudioQuality::High;
    bool normalizeVolume = true;
    int loudnessTarget = -14;            // LUFS the normalisation aims at: -19 quiet, -14 normal, -11 loud, -7 very loud
    bool preloadNext = true;
    // Equalizer (audio engine DSP): 10 peaking bands 31 Hz .. 16 kHz in dB, a preamp, and the preset they came from
    // ("custom" once edited). eqGains is empty or exactly 10 values.
    bool eqEnabled = false;
    std::string eqPreset = "flat";
    std::vector<float> eqGains;
    float eqPreampDb = 0;
    int crossfadeSec = 0;                // 0 = gapless handoff, 1..12 = crossfade between tracks
    // How songs cross with crossfadeSec > 0: "crossfade" (plain equal-power), "smart" (silent endings hand over early,
    // leading silence skipped) or "automix" (beat-matched DJ-style transitions; smart, over crossfadeSec, where that
    // isn't possible).
    std::string transition = "smart";
    std::string outputDeviceId;          // WASAPI endpoint id; "" = follow the Windows default device
    std::string outputDeviceName;        // its friendly name when it was picked (shown without enumerating devices)
    bool exclusiveAudio = false;         // WASAPI exclusive mode (the device to ourselves, tracks at their own rate)
    std::string crossfeed = "off";       // headphone crossfeed: "off" | "light" | "medium" | "strong" (audio/Crossfeed)
    float musicSpeed = 1.f;              // playback speed of songs (0.5 .. 3, pitch kept)
    float podcastSpeed = 1.f;            // ... and of podcast episodes (remembered separately)
    bool podcastTrimSilence = false;     // podcast episodes: shorten long pauses ("Sessizliği kısalt"; a show can override)
    bool podcastVoiceBoost = false;      // ... and the voice boost ("Ses netleştirme": speech EQ + gentle compressor)

    // Appearance
    AccentMode accentMode = AccentMode::Dynamic;
    std::string fixedAccent = "#DDFF47";
    ThemeMode theme = ThemeMode::Dark;   // settings.json "theme": "dark" | "light" | "system" (was bool "lightTheme")
    bool grain = true;
    bool reduceMotion = false;
#ifdef __ANDROID__
    bool seekWave = false;   // a phone: the flowing wave repaints ~30 times a second, most of the CPU playback costs
#else
    bool seekWave = true;                // "Dalgalı ilerleme çubuğu": the seek bars as a wave (off = a straight line)
#endif
    bool edgeLight = true;               // "Kenar ışığı": a soft accent light round the main window's edge while music plays
    bool pageTransitions = true;         // "Sayfa geçişleri": slide / fade + the flying cover (app/PageTransition)
    int uiZoom = 100;                    // "Arayüz ölçeği" in percent: 80, 90, 100, 110, 125, 150 (app/Display)
    bool compactLists = false;           // "Liste yoğunluğu": Sıkı = lower track rows (app/Display)
    bool micaBackdrop = false;           // Windows 11 Mica behind the main window (ui::Window::setBackdrop)
    // Theme studio (app/ThemeStudio): the theme each mode uses (a preset id or "user:<file>"), corners, the UI font.
    std::string themeDark = "dark";
    std::string themeLight = "light";
    // "Köşe yuvarlaklığı", 0..16 px (gfx/Corners.h). Files from before it hold "cornerStyle" sharp / default / round:
    // read as 0 / 2 / 8 (cornerRadiusFromStyle), written back as "cornerRadius".
    int cornerRadius = 2;
    std::string uiFont;                  // "" = the bundled Bricolage Grotesque, else an installed family name

    // Misc
    std::string downloadsDir;            // empty = default (Music\ShadeTube)
    int downloadMp3Kbps = 320;           // MP3 transcode bitrate for downloads; 0 = keep original (m4a)
    // Download sync (app/DownloadSync): collections marked "Çevrimdışı kullanılabilir" are kept downloaded.
    bool syncPaused = false;             // the user paused it (nothing is listed or downloaded for sync)
    bool syncOnMetered = false;          // also sync on a metered connection (off: waits for an unmetered one)
    bool syncRemoveDropped = false;      // delete synced files of songs that left every synced collection
    int syncCapGb = 0;                   // storage cap for synced downloads in GB; 0 = no limit
    bool lyricsEnabled = true;
    bool lyricsInDownloads = true;       // MP3 downloads: lyrics in the ID3 tag + a synced .lrc next to the file
    bool lyricsTranslate = false;        // the lyrics views' "Çeviri": each line's translation shown under it
    std::string lyricsTranslateTo;       // the language it translates into; "" = the UI language
    bool lyricsRomanize = false;         // "Romanizasyon": Japanese / Korean / Cyrillic lines in Latin letters under them
    // The online lyrics sources in the order they are asked, "-" before a source switched off ("betterlyrics,apple,
    // lrclib,spotify,kugou,-netease"); "" = the default order (lyrics/WordSources parseSourceOrder).
    std::string lyricsSources;

    // Integrations
    bool scrobbleEnabled = true;         // Last.fm / ListenBrainz (credentials live DPAPI-encrypted in scrobble.dat)
    bool ytmHistoryEnabled = false;      // YouTube Music listening history (app/YtmHistory; the session in ytmusic.dat)
    bool discordEnabled = false;         // Discord Rich Presence ("dinliyor")
    std::string discordAppId;            // the user's Discord application id (required by Discord RPC)
    bool sponsorBlockEnabled = true;     // skip non-music / sponsor segments of the matched YouTube video
    bool endlessPlayback = true;         // queue ended: continue with Spotify's radio of the last tracks (logged in)
    // Smart shuffle / "Geliştir" (app/SmartShuffle): with shuffle on, recommended songs mixed into the queue; and the
    // collections ("liked" or a playlist id) whose page shows recommendations in the list.
    bool smartShuffle = false;
    // Öğrenen öneriler (app/Taste): learn from how the user listens and order recommendations by it.
    bool tasteModel = true;
    std::vector<std::string> enhancedCollections;
    // Backup audio source used when YouTube itself fails: "off" | "piped" | "invidious" (the kind asked first; the
    // other kind's built-in servers follow).
    // altSourceInstance: API base URL of the instance ("" = the built-in list, tried in order).
    std::string altSource = "off";
    std::string altSourceInstance;
    // With the backup source on: when neither YouTube nor a backup server plays a song, look for it on SoundCloud
    // (full-length uploads whose duration matches; youtube/SoundCloud).
    bool altSoundCloud = true;
    // The catalog used while no Spotify account is connected (app/Source): "musicbrainz" (MusicBrainz / ListenBrainz)
    // or "ytmusic" (YouTube Music, src/ytmusic). Picked on the connect screen or in Ayarlar › Spotify.
    std::string openCatalog = "musicbrainz";
    std::vector<std::string> localFolders;   // "Yerel dosyalar": folders scanned for the user's own music files
    std::string localView;               // its view: "songs" (also ""), "albums", "artists", "folders"
    std::string localFolder;             // the folder its Klasörler view showed last ("" = the top level)
    std::vector<std::string> expandedFolders;   // sidebar: Spotify library folders left open (rootlist group ids)
    // Kitaplık, per tab ("playlists" | "albums" | "artists"; app/LibrarySort): the view ("grid" | "list") and the sort
    // ("recents" | "added" | "alpha" | "creator"). Missing = grid, recents.
    std::map<std::string, std::string> libraryView, librarySort;
    // A playlist's or Beğenilen Şarkılar' sort on its page (app/CollectionPage), keyed like "Geliştir" ("liked" or the
    // playlist id): TrackTable::sortValue ("added:desc", "title"...). Missing = the list's own order (Özel sıra).
    std::map<std::string, std::string> listSort;
    bool friendActivityOpen = false;     // "Arkadaş etkinliği" panel open (Spotify; app/FriendActivity)
    // Sidebar (app/Shell): its width when expanded (DIPs, 200..420; dragged at its right edge) and the icon-only rail
    // (Ctrl+B, or the edge dragged narrower than 150 DIPs).
    float sidebarWidth = 240;
    bool sidebarCollapsed = false;
    int sidebarMore = -1;                // its "Daha fazla" page group: 1 open, 0 folded, -1 automatic (by its height)
    // "Birlikte dinle" (app/Together): the name others see ("" = Spotify / Windows name) and a broker of the user's own
    // tried before the built-in public ones (wss://host[:port]/path, "" = none).
    std::string jamName;
    std::string jamBroker;
    bool newReleaseNotifications = false;   // Windows notification for new releases of followed artists
    // Concerts and upcoming releases (app/ArtistEvents): the scan of the played / followed artists, and the cities of
    // "Yakınındaki konserler" ("İstanbul, İzmir"; "" = where Spotify places the connection).
    bool artistEvents = true;
    std::string concertCities;
    // Phone remote control (app/RemoteControl): a LAN web server the phone's browser talks to. Off by default.
    bool remoteEnabled = false;
    int remotePort = 48484;              // the first port tried (the next free ones follow)
    std::string remoteAddress;           // the adapter IPv4 the QR code points at; "" = picked automatically
    // Cast to device (app/Casting): the device played on last (its id, name and how to reach it without a search:
    // a UPnP description URL / a Cast "ip:port"), listed first in the picker. Never connected to by itself.
    std::string castDevice;
    std::string castDeviceName;
    std::string castDeviceAddress;
    std::string castDeviceKind;          // "cast" / "dlna" / "sonos"
    // Updates (GitHub releases): check at startup at most once a day; a version the user dismissed stays quiet.
    bool updateCheck = true;
    int64_t lastUpdateCheck = 0;         // unix seconds
    std::string skippedVersion;
    bool closeToTray = false;
    bool startWithWindows = false;       // HKCU Run entry
    bool startInTray = false;            // launched by Windows at sign-in: start hidden in the tray
    bool trayIconMono = false;           // Windows: a one-color tray icon like Windows' own (app/Tray, issue #5)
    // Keyboard shortcuts: action id -> key combo ("Ctrl+Shift+Right"); missing = the built-in default.
    std::map<std::string, std::string> shortcuts;
    std::string language;                // UI language code (core/I18n); "" = Windows' display language
    std::string region = "TR";

    WindowPlacementData window;
    int miniX = -1, miniY = -1;
    // Mini player (app/MiniPlayer): its mode ("strip" | "square" | "wide"), always on top, and where each mode was last:
    // mode -> [x, y, w, h] (top-left in screen px, size in DIPs; app/MiniLayout).
    std::string miniMode = "wide";
    bool miniOnTop = true;
    std::map<std::string, std::vector<int>> miniPlaces;
    bool taskbarProgress = true;         // the playing song's position on the taskbar button
    // A Windows notification (cover, title, artist, Sonraki / Beğen) when a song starts while no ShadeTube window is in
    // view (app/SongNotification). Off by default.
    bool songNotifications = false;
    // Song preview (app/Preview): "hold" (press and hold a row / cover, the menu item, the key), "menu" (menu + key
    // only), "off".
    std::string previewMode = "hold";
    // Video mode (app/VideoMode): the song's music video, silent, following the audio.
    int videoQuality = 720;              // height cap of the picture stream: 480 / 720 / 1080
    bool rememberVideoMode = false;      // video mode stays on across restarts
    bool videoMode = false;              // it was on (read at startup only with rememberVideoMode)
    bool videoOfficial = true;           // an Art Track / audio upload shows the artist's official video, aligned
    bool videoOnTop = false;             // the video window stays above other windows
    int videoX = -1, videoY = -1;        // the video window's position (screen px; -1 = next to the main window)
    int videoW = 640, videoH = 360;      // ... and size (DIPs)
    // Song cache (player/AudioCache): played streams kept on disk up to this many MB; 0 = off.
    int audioCacheMb = 1024;
    // Tempo (BPM) analysis of songs on this PC in the background (app/Bpm): local files, downloads, the song cache.
    // Tags are read either way; off = no audio is decoded for it.
    bool bpmAnalysis = true;
    // How a song's musical key is shown (the "Ton" column, Akıllı sırala): "camelot" ("8A") | "musical" ("A min").
    std::string keyNotation = "camelot";
    // Track lists' optional columns the user picked in a column header's menu (app/TrackColumns): "album", "added",
    // "plays", comma separated; "" = the default (all three, where a list has them; plays only with play counts).
    std::string trackColumns;
    // The full-screen visualizer (app/Visualizer): its mode ("bars" | "ring" | "wave" | "aurora") and whether the sung
    // lyric line shows.
    std::string visualizerMode = "ring";
    bool visualizerLyrics = true;
    // App-wide proxy (core/Proxy, app/ProxySettings): "system" (Windows' setting) | "off" | "http" | "socks5", the
    // server, an optional user name (the password is kept DPAPI-encrypted in proxy.dat, never here) and whether this
    // PC's own network goes direct.
    std::string proxyMode = "system";
    std::string proxyHost;
    int proxyPort = 0;
    std::string proxyUser;
    bool proxyBypassLocal = false;
    // Headphones, Bluetooth and calls (app/AudioFocus): pause when the output in use goes away (or the default moves
    // off headphones / Bluetooth), play again when it is back (off by default), and what a call does: "none" (Windows'
    // own Communications setting decides), "duck" (lower the volume) or "pause" (and play again after the call).
    bool pauseOnDeviceLoss = true;
    bool resumeOnDeviceReturn = false;
    std::string callAction = "none";
    // Gizli oturum (app/PrivateSession): when it ends ("6h" after six hours, "restart" with the app) and the end time of
    // a six-hour session still running (unix seconds; 0 = none), so it survives a restart.
    std::string privateSessionEnds = "6h";
    int64_t privateSessionUntil = 0;
    // When the Home's support card was closed (unix seconds; 0 = never): it shows again 60 days later (app/HomeCustomize).
    int64_t supportCardHiddenAt = 0;
    // İçerik filtreleri (app/ContentFilter): AI-generated music ("off" | "mark" = İşaretle | "hide" = Gizle; on, the
    // app never picks it by itself) and explicit songs (true = Atla: greyed, never played by themselves).
    std::string aiFilter = "off";
    bool skipExplicit = false;
    // Artists' genres learnt from MusicBrainz in the background (app/GenreLookup); off = none is looked up.
    bool genreLookup = true;

    static Settings& get();
    // The old corner styles as a "Köşe yuvarlaklığı" value: sharp 0, round 8, anything else (default) 2.
    static int cornerRadiusFromStyle(const std::string& style);
    void load();
    void save() const;
    void markDirty();
    bool consumeDirty();

private:
    bool dirty_ = false;
};

} // namespace st
