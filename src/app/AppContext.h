#pragma once
// Services shared by the shell and pages (owned by App; accessed on the UI thread via app::ctx()).
#include "app/CatalogJson.h"
#include "app/Downloads.h"
#include "catalog/Models.h"
#include "core/Async.h"
#include "core/Settings.h"
#include "gfx/Types.h"
#include "player/Player.h"
#include "spotify/Session.h"
#include "youtube/MatchService.h"

#include <nlohmann/json.hpp>

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace st::ui {
struct MenuItem;
}

namespace st::ui {
class Window;
}

namespace st::app {

class Router;
class Scrobbler;
class YtmHistory;
class DiscordRpc;

struct HistoryItem {
    catalog::Track track;
    int64_t playedAt = 0;
};

// The user's library, stored on this PC (%LOCALAPPDATA%\ShadeTube\library.json). No account needed.
// UI thread only; saved by App's housekeeping when dirty (core/SafeFile: flushed, the previous copy kept as .old), the
// file written on a worker (`now`: at once, the exit).
class Library {
public:
    void load();
    void saveIfDirty(bool now = false);

    // Liked songs (newest first)
    const std::vector<catalog::Track>& liked() const { return liked_; }
    bool isLiked(const std::string& trackId) const;   // Spotify heart when logged in, else local
    // Logged in only Spotify tracks can be hearted (a local file / MusicBrainz id is never sent to Spotify).
    bool canLike(const std::string& trackId) const;
    void setLiked(const catalog::Track& t, bool liked);
    void toggleLiked(const catalog::Track& t) { setLiked(t, !isLiked(t.id)); }
    // Likes several songs at once (drag and drop onto Liked Songs): one write, no toast. Songs that can't be liked
    // or are liked already are passed over. Returns how many were newly liked.
    int likeAll(const std::vector<catalog::Track>& tracks);

    // Saved albums / followed artists (newest first)
    const std::vector<catalog::Album>& albums() const { return albums_; }
    bool isSavedAlbum(const std::string& id) const;
    void setSavedAlbum(const catalog::Album& a, bool saved);
    const std::vector<catalog::Artist>& artists() const { return artists_; }
    bool isFollowing(const std::string& id) const;
    void setFollow(const catalog::Artist& a, bool follow);

    // Local playlists
    const std::vector<catalog::Playlist>& playlists() const { return playlists_; }
    const catalog::Playlist* playlist(const std::string& id) const;
    const std::vector<catalog::Track>* playlistTracks(const std::string& id) const;
    std::string createPlaylist(const std::wstring& name);          // returns id
    void renamePlaylist(const std::string& id, const std::wstring& name);
    void setPlaylistDescription(const std::string& id, const std::wstring& description);
    // Custom cover (a square JPEG, kept in %LOCALAPPDATA%\ShadeTube\playlist-covers); nullptr = back to the songs'
    // artwork. False when the file could not be written.
    bool setPlaylistCover(const std::string& id, const std::vector<uint8_t>* jpeg);
    bool hasCustomCover(const std::string& id) const;
    void deletePlaylist(const std::string& id);
    int addToPlaylist(const std::string& id, const std::vector<catalog::Track>& tracks);   // returns #added
    void removeFromPlaylist(const std::string& id, const std::string& trackId);
    // Several songs at once; returns them with their old positions (for restoreToPlaylist: undo).
    std::vector<std::pair<int, catalog::Track>> removeFromPlaylist(const std::string& id,
                                                                   const std::vector<std::string>& trackIds);
    void restoreToPlaylist(const std::string& id, std::vector<std::pair<int, catalog::Track>> removed);
    // The playlist's songs in a new order (their ids, each once). False (nothing changes) unless `trackIds` is exactly
    // the playlist's songs.
    bool reorderPlaylist(const std::string& id, const std::vector<std::string>& trackIds);

    // Listening history (newest first, capped)
    const std::deque<HistoryItem>& history() const { return history_; }
    void recordPlay(const catalog::Track& t);
    std::vector<catalog::ArtistRef> topArtists(size_t n) const;   // most played
    std::vector<catalog::AlbumRef> recentAlbums(size_t n) const;  // unique, newest first

    // Change notifications. Subscriptions die with their Lifetime (pages renew/destroy theirs).
    void subscribe(Lifetime::Ref owner, std::function<void()> fn) { listeners_.emplace_back(std::move(owner), std::move(fn)); }
    void notify();
    // New metadata for every stored copy of t.id (liked songs, local playlists, history): a local file whose tags were
    // edited. Name, artists, album, number and duration change. Returns how many copies changed.
    int updateTrackInfo(const catalog::Track& t);

private:
    void touch();
    void refreshPlaylistMeta(catalog::Playlist& p);

    std::vector<catalog::Track> liked_;
    std::unordered_set<std::string> likedIds_;
    std::vector<catalog::Album> albums_;
    std::vector<catalog::Artist> artists_;
    std::vector<catalog::Playlist> playlists_;
    std::unordered_map<std::string, std::vector<catalog::Track>> playlistTracks_;
    std::unordered_map<std::string, std::wstring> covers_;   // playlist id -> custom cover file
    std::deque<HistoryItem> history_;
    std::vector<std::pair<Lifetime::Ref, std::function<void()>>> listeners_;
    bool dirty_ = false;
};

struct AppContext {
    youtube::MatchService* matcher = nullptr;
    player::Player* player = nullptr;
    player::AudioCache* audioCache = nullptr;   // song cache: played streams on disk (owned by App; file work on workers)
    ui::Window* window = nullptr;
    Router* router = nullptr;
    spotify::Session* session = nullptr;        // the user's Spotify session (nullptr only during teardown)
    Scrobbler* scrobbler = nullptr;             // Last.fm / ListenBrainz scrobbling (owned by App)
    YtmHistory* ytmHistory = nullptr;           // YouTube Music listening history (owned by App; app/YtmHistory)
    DiscordRpc* discord = nullptr;              // Discord Rich Presence (owned by App)
    Library library;
    DownloadManager downloads;

    std::function<void(bool)> toggleNowPlaying; // full-screen Now Playing
    std::function<void(bool)> toggleQueue;      // side queue panel
    std::function<void()> toggleFriendActivity; // "Arkadaş etkinliği" side panel (Spotify; app/Social.h)
    std::function<void()> openMiniPlayer;
    std::function<void(const catalog::Track&)> showMatchPicker;
    std::function<void()> startSpotifyLogin;    // opens the WebView2 login window
    std::function<void()> logoutSpotify;        // signs the active account out (another one takes over, else the connect screen)
    std::function<void(bool)> showConnect;      // toggles the full-window Spotify connect overlay
    std::function<void()> syncDiscord;          // re-apply Settings (enabled / app id) + the playing track
    std::function<void()> applyTrayIcon;        // re-apply Settings::trayIconMono to the tray icon (Windows)
    std::function<void()> applyTheme;           // re-resolve the theme mode (+ Windows app mode) and switch live
    std::function<void()> applyQuality;         // Settings::quality changed: Max's signed-in manifests on / off (App)
    std::function<void()> restartApp;           // quit and start again (UI language change)
    std::function<void()> quitApp;              // "Çıkış" (App::quit): updater / installer relaunch
    std::function<void()> toggleLyricsFullscreen;   // full-screen / karaoke lyrics view (set by the lyrics feature)
    std::function<void(int ms)> lyricsOffsetBy;     // shift the current track's lyrics timing (+ later, - earlier)

    // Theme: `--theme light|dark|system` (dev) wins over Settings::theme until the user picks one in Ayarlar.
    std::optional<ThemeMode> themeOverride;

    // Toast routing while the main window is not on screen (set by App once its windows exist; see toast()).
    std::function<bool(const std::wstring& message, bool error)> miniToast;   // false: mini player not visible
    std::function<void(const std::wstring& title, const std::wstring& text, bool error)> trayBalloon;

    // Sleep timer (UI thread): pause at a steady-clock deadline (0 = off) or when the current track ends.
    int64_t sleepDeadlineMs = 0;
    bool sleepAtTrackEnd = false;

    // Feature hooks. Features register them in their init function (see initFeatures()); App fires them on the UI
    // thread. Never unregistered (features live as long as the app).
    std::vector<std::function<void()>> playerChangedHooks;                     // state / track / queue changed
    std::vector<std::function<void(const catalog::Track&)>> trackChangedHooks; // a new track started
    std::vector<std::function<void()>> housekeepingHooks;                      // every ~2 s (+ periodic saves)
    std::vector<std::function<void()>> persistHooks;                           // save everything (exit)
    // Several Spotify accounts (app/Accounts): right before the active account changes (save what belongs to it to
    // accounts::dataDir(), drop work in flight for it) and right after (load the new account's files from there).
    std::vector<std::function<void()>> accountLeaveHooks;
    std::vector<std::function<void()>> accountEnterHooks;
    // Offline playback: asked after the downloads, first non-empty path wins (e.g. the local music library).
    std::vector<std::function<std::wstring(const std::string& trackId)>> localFileResolvers;
    // Windows of features (the video window, app/VideoMode), rendered by App's loop like the main window and the mini
    // player and counted as "on screen" for the idle graphics release; each returns nullptr while it has none.
    std::vector<std::function<ui::Window*()>> extraWindows;
};

AppContext& ctx();

// Feature startup: each defined in its feature's file, called once by App (after the player is wired, before the
// first page / session restore) through initFeatures().
void initListenStats();        // app/StatsPage.cpp      (listening statistics)
void initPlaybackFeatures();   // app/Radio.cpp          (endless playback / radio + kara liste)
void initLocalLibrary();       // app/LocalFilesPage.cpp (Yerel dosyalar)
void initUpdater();            // app/AboutSettings.cpp  (update check)
void initInternetRadio();      // app/RadioPage.cpp      (radio-browser.info stations)
void initWinShell();           // app/WinShell.cpp       (taskbar buttons, app identity for the media flyout)
void initDownloadSync();       // app/DownloadSync.cpp   (collections kept offline)
void initDragDrop();           // app/DragDrop.cpp       (files dropped from Explorer, resolver for dropped files)
void initLyrics();             // app/LyricsService.cpp  (lyrics offset, full-screen lyrics)
void initLibraryViews();       // app/LibraryView.cpp    (Kitaplık: when each collection was last played)
void initPodcasts();           // app/PodcastsPage.cpp   (Podcastler: RSS feeds, progress, downloads)
void initAudiobooks();         // app/AudiobooksPage.cpp (Sesli kitaplar: LibriVox books, where each book is)
void initSmartShuffle();       // app/SmartShuffle.cpp   (smart shuffle: recommendations mixed into the queue)
void initNewReleases();        // app/NewReleasesPage.cpp (Yeni çıkanlar: followed artists' releases, notifications)
void initRemote();             // app/RemoteControl.cpp  (Telefondan kumanda: the LAN server for the phone's browser)
void initTogether();           // app/Together.cpp       (Birlikte dinle: listen together sessions)
void initPreview();            // app/Preview.cpp        (song preview: press and hold, the key, the menu item)
void initShareFeatures();      // app/YearReviewView.cpp (lyrics cards, the year in review: dev hooks)
void initVideoMode();          // app/VideoMode.cpp      (Video modu: the song's music video, silent, slaved to the audio)
void initSongNotifications();  // app/SongNotifier.cpp   (a Windows notification when a song starts out of sight)
void initBlends();             // app/Blends.cpp         (Blend: shared playlists from friends' taste)
void initSongRecognition();    // app/RecognizeUi.cpp    (Şarkıyı tanı: what this PC / the room plays, recognized)
void initVisualizer();         // app/Visualizer.cpp     (the full-screen visualizer: its command, track changes)
void initTempo();              // app/Bpm.cpp            (BPM: tags + the background tempo analysis)
void initRuleLists();          // app/RuleListsPage.cpp  (Kurallı listeler: rule-based playlists)
void initHomeLayout();         // app/HomeCustomize.cpp  (Ana sayfayı düzenle: the Home layout of each account)
void initAudioFocus();         // app/AudioFocusUi.cpp   (headphones / Bluetooth gone: pause; calls: duck / pause)
void initPrivateSession();     // app/PrivateSessionUi.cpp (Gizli oturum: plays are not recorded)
void initCast();               // app/Casting.cpp        (cast to device: Chromecast, DLNA, Sonos)
void initArtistEvents();       // app/ArtistEventsUi.cpp (concerts and upcoming releases of the played artists)
void initStations();           // app/Stations.cpp       (Radyo oluştur: saved stations of several seeds)
void initContentFilters();     // app/ContentFilterUi.cpp (İçerik filtreleri: AI music, explicit songs; genres)
void initHeadphoneEq();        // app/HeadphoneEqSettings.cpp (Kulaklık düzeltmesi: per-device AutoEq profiles)
void initYtmSync();            // app/YtmSyncUi.cpp      (YouTube Music senkronu: likes and playlists to the account)
void initTaste();              // app/Taste.cpp          (Öğrenen öneriler: the taste model learns from how the user listens)
inline void initFeatures() {
    initListenStats();
    initPlaybackFeatures();
    initLocalLibrary();
    initUpdater();
    initInternetRadio();
    initWinShell();
    initDownloadSync();
    initDragDrop();
    initLyrics();
    initLibraryViews();
    initPodcasts();
    initAudiobooks();   // after initPodcasts: its hooks read the podcast store's positions
    initSmartShuffle();
    initNewReleases();
    initRemote();
    initTogether();
    initPreview();
    initShareFeatures();
    initVideoMode();
    initSongNotifications();
    initBlends();
    initSongRecognition();
    initVisualizer();
    initTempo();
    initRuleLists();
    initHomeLayout();
    initAudioFocus();
    initPrivateSession();
    initCast();
    initArtistEvents();
    initStations();
    initContentFilters();
    initHeadphoneEq();
    initYtmSync();
    initTaste();   // after initListenStats / initPlaybackFeatures: its hooks read their state
}

// YouTube Music senkronu (app/YtmSyncUi.cpp): the user corrected a song's match ("Yanlış eşleşme?"); a synced like or
// playlist row of the song follows it to the new video.
void ytmSyncMatchChanged(const catalog::Track& track);

// Gizli oturum (app/PrivateSessionUi.cpp): on / off (Settings::privateSessionEnds says when it ends by itself), and the
// checked "Gizli oturum" item of the account menu.
void togglePrivateSession();
ui::MenuItem privateSessionMenuItem();

// Radio (app/Radio.cpp). Spotify's radio for a seed (spotify:track: / artist: / album: / playlist: URI) replaces the
// queue and starts playing; toasts on failure. Needs a Spotify session (radioAvailable()).
bool radioAvailable();
void startRadio(const std::string& seedUri, const std::wstring& seedName);

// Shared helpers used by many pages.
// `recommendKey`: the "Geliştir" collection ("liked" / a playlist id) of a table that shows recommendations; its
// recommended rows get "add to this list" / "hide" (app/SmartShuffle). Recommended rows elsewhere refer to the queue.
// `removeRows`: how the open list removes its rows ("Bu çalma listesinden kaldır" with undo, see CollectionPage); unset,
// the menu removes them from `playlistId` itself.
void showTrackMenu(const std::vector<catalog::Track>& tracks, gfx::Point windowPos, const std::string& playlistId = {},
                   const std::string& recommendKey = {},
                   std::function<void(const std::vector<catalog::Track>&)> removeRows = {});
void showAddToPlaylistMenu(const std::vector<catalog::Track>& tracks, gfx::Point windowPos);
// The items of that menu ("Yeni çalma listesi…", then the playlists): a "Çalma listesine ekle" submenu (ui/Popups.h).
std::vector<ui::MenuItem> addToPlaylistItems(const std::vector<catalog::Track>& tracks);
// Adds songs to the playlist `id` and reports with a toast: an editable Spotify playlist (logged in; only its Spotify
// songs, the others are noted) or a local playlist. Used by the menu above and by drag and drop.
void addToPlaylistWithToast(const std::string& id, const std::vector<catalog::Track>& tracks);
void showDownloadFolderMenu(const std::vector<catalog::Track>& tracks, gfx::Point windowPos);

// Sleep timer.
int64_t steadyMs();
void setSleepTimer(int minutes);           // 0 = off
void setSleepAtTrackEnd();
bool sleepTimerActive();
std::wstring sleepTimerLabel();            // "23 dk kaldı" / "Parça bitince" / ""
void showSleepTimerMenu(gfx::Point windowPos);
// Playlists. Logged in, these write to the user's Spotify account (create / rename / delete run on a worker and
// report with a toast); logged out they edit the local playlists. `id` is a local id or a spotify:playlist: URI.
// promptNewPlaylist: asks for a name, creates the playlist, adds `tracks` (Spotify: only Spotify tracks), then
// calls `created(id)` (Spotify: once the playlist exists).
void promptNewPlaylist(std::function<void(const std::string& id)> created = {}, std::vector<catalog::Track> tracks = {});
void promptRenamePlaylist(const std::string& id, const std::wstring& currentName);
// "Ayrıntıları düzenle" (app/PlaylistDetails.cpp): name, description and cover of a local playlist or of a Spotify
// playlist the user owns. `name` / `description` / `images`: what the playlist shows now.
void editPlaylistDetails(const std::string& id, const std::wstring& name, const std::wstring& description,
                         const std::vector<catalog::Image>& images);
// A picture file (JPEG / PNG / WebP...) picked in a dialog owned by the main window; "" = cancelled. Modal: call it
// posted, outside a widget event (app/PlaylistDetails.cpp; also the tag editor's cover).
std::wstring pickImageFile();
// Confirm dialog, then delete (Spotify: removes it from the library — Spotify's "delete" for an owned playlist,
// unfollow otherwise). Leaves the playlist's page (-> Library) if it is open.
void confirmDeletePlaylist(const std::string& id, const std::wstring& name);
bool isEditableSpotifyPlaylist(const std::string& id);   // logged in, in the library, and the user may edit it
std::vector<std::string> spotifyTrackUris(const std::vector<catalog::Track>& tracks);   // spotify:track: ids only
// Toast in the main window. While the main window is hidden/minimized it goes to the visible mini player instead;
// with no app window on screen, errors and `important` messages become a (throttled) tray notification and the
// rest is dropped.
void toast(const std::wstring& message, bool error = false, bool important = false);
// "Sırayı temizle" (the queue panel's trash, its menu, the command palette): clears the queue, then a toast offers
// "Geri al" (Player::restoreOrder, while the same queue plays the same song).
void clearQueueWithUndo();
// Theme mode in effect (the --theme override, else Settings::theme) and the Ayarlar choice: persists, clears the
// override and applies live.
ThemeMode themeMode();
void setThemeMode(ThemeMode mode);
// Re-applies the theme-dependent native frame of a window (DWM dark title bar, border / caption color) and
// schedules a relayout + repaint. Used on a live theme switch for every window of the app.
void applyWindowTheme(ui::Window* window);
void copyText(const std::wstring& s);
// Formatting in the UI language (core/I18n.h: texts, month names, digit grouping); the examples are Turkish.
std::wstring greeting();                         // "Günaydın,\nne dinliyoruz?" (by time of day; two lines)
std::wstring trDate(int64_t unixSeconds, bool withYear = false);   // "27 EYL"
std::wstring relativeTime(int64_t unixSeconds);  // "3 gün önce"
// Playback speed: "1,25×" (the UI language's decimal separator), the steps the speed menus offer, and one step up /
// down from `speed` (clamped to the ends).
std::wstring speedLabel(float speed);
const std::vector<float>& speedSteps();
float speedStep(float speed, int direction);
std::wstring totalDuration(int64_t ms);          // "3 sa 12 dk"
std::wstring thousands(int64_t n);               // "1.234.567"
std::wstring compactCount(int64_t n);            // "12,4 B" / "1,2 Mn"
int64_t nowUnix();

} // namespace st::app
