#pragma once
// Playback orchestration: queue, shuffle, repeat, YouTube resolution, prefetch of
// the next track, gapless handoff and error recovery. Lives on the UI thread; all heavy work (matching,
// manifest fetches) runs on the pool and is cancelled/ignored when superseded.
#include "audio/AudioEngine.h"
#include "core/Async.h"
#include "core/Settings.h"
#include "catalog/Models.h"
#include "player/RemoteOutput.h"
#include "player/Queues.h"   // PlayContext, the queue set (several queues)
#include "youtube/MatchService.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace st::player {

using catalog::Track;
class AudioCache;

enum class Status { Idle, Resolving, Buffering, Playing, Paused, Error };

class Player {
public:
    explicit Player(youtube::MatchService& matcher);
    ~Player();

    // --- commands (UI thread) -------------------------------------------------------------------
    // startIndex = the row the user picked: it plays even when shouldSkip() says no (kara liste). -1 = no row picked
    // (a header / card play button): a random track the player may pick by itself when shuffle is on, else the first
    // one; if there is none, nothing starts and onError reports it. A caller that always wants the first such track,
    // even with shuffle on, passes firstPlayable(tracks).
    void playContext(std::vector<Track> tracks, int startIndex, PlayContext context);
    int firstPlayable(const std::vector<Track>& tracks) const;   // playable and not skipped, or -1
    // Keeps the current track playing and replaces the rest of the queue with `tracks` (a radio of the song).
    void replaceUpcoming(std::vector<Track> tracks, PlayContext context);
    void playNext(const Track& track);            // insert right after the current item
    // "Sıraya ekle": after the songs the user already queued behind the current one (Track::queued), before the rest of
    // the context, so the queue plays first (Spotify's queue).
    void enqueue(const std::vector<Track>& tracks);
    // Inserts tracks (unplayable ones dropped) into the play order at `orderIndex`, clamped between the slot after the
    // current one and the end (drag and drop onto the queue). An empty queue starts playing them; a queue that had run
    // out continues with the first of them. Returns #inserted.
    int insertAt(int orderIndex, const std::vector<Track>& tracks);
    void togglePause();
    void play();
    void pause();
    void next();
    void previous();
    void seek(int64_t ms);
    void jumpTo(int orderIndex);                  // index in upcoming()/play order
    void removeAt(int orderIndex);
    void move(int fromOrderIndex, int toOrderIndex);
    // Akıllı sırala (app/SmartReorder): the slots after the playing one in a new order, at once (one notify).
    // `itemsInOrder`: items() indexes, a permutation of what follows the current slot. False when it isn't one, or
    // while a command filter (Birlikte dinle) decides over the queue.
    bool reorderUpcoming(const std::vector<int>& itemsInOrder);
    void clearQueue();                            // keeps the current track
    // Undo of clearQueue() (the toast's "Geri al"): `order` and `pos` are order() / currentOrderIndex() from before it.
    // The same item must still be playing from the same items; what was added since goes after the restored order.
    // False (nothing changes) otherwise, or when the command filter refuses it (a listen-together guest).
    bool restoreOrder(const std::vector<int>& order, int pos);
    void setVolume(float v);
    // Pushes Ayarlar > SES to the engine (equalizer, output device). Crossfade and loudness normalisation are read
    // from Settings for every track as it is loaded / preloaded.
    void applyAudioSettings();
    // Playback speed (0.5 .. 3, pitch kept) of the current kind of item: songs and podcast episodes each remember their
    // own (Settings::musicSpeed / podcastSpeed). Applies at once; live radio always plays at 1.
    void setSpeed(float speed);
    float speed() const;
    // Headphone correction per output device (endpoint id -> profile; app/AutoEq): the engine applies the open device's.
    void setDeviceEq(std::map<std::wstring, audio::PeqProfile> profiles) { engine_->setDeviceEq(std::move(profiles)); }
    // Speech processing (silence trimming, voice boost) of an item, asked when it is opened (UI thread; podcast
    // episodes). refreshSpeech() asks again for the current item and applies the answer at once.
    std::function<audio::SpeechDsp(const Track&)> speechFor;
    void refreshSpeech();
    // Listener time silence trimming has saved since the start (ms; app/PodcastsPage attributes it to shows). Nothing is
    // trimmed on a cast device, so it stands still while one plays.
    int64_t silenceTrimmedMs() const { return engine_->silenceTrimmedMs(); }
    void setShuffle(bool on);
    void setRepeat(RepeatMode mode);
    void cycleRepeat();
    // User picked another YouTube video in "Yanlış eşleşme?": pin it and continue at the same position.
    void useMatch(const youtube::Match& match);
    // Another video was pinned for a track that isn't playing ("YouTube kaynağını değiştir"): when it is the next one,
    // its preparation for the gapless handover resolved the old video, so it is prepared again.
    void matchChanged(const std::string& trackId);

    // --- state -----------------------------------------------------------------------------------
    Status status() const { return status_; }
    bool isPlaying() const { return status_ == Status::Playing || status_ == Status::Buffering; }
    const Track* current() const;
    // Play order: order()[i] indexes into items(); currentOrderIndex() is the playing slot.
    const std::vector<Track>& items() const { return items_; }
    const std::vector<int>& order() const { return order_; }
    int currentOrderIndex() const { return pos_; }
    const PlayContext& context() const { return context_; }
    std::optional<youtube::Match> currentMatch() const { return match_; }
    const youtube::StreamInfo& currentStream() const { return stream_; }
    bool shuffle() const { return shuffle_; }
    RepeatMode repeat() const { return repeat_; }
    // This PC's volume, or the cast device's while one plays (setRemoteOutput).
    float volume() const { return remote_ ? remote_->volume() : engine_->volume(); }

    int64_t positionMs() const;
    int64_t durationMs() const;
    float bufferedFraction() const;
    bool spectrum(float* bands, int count) const { return !remote_ && engine_->spectrum(bands, count); }
    // The engine's waveform tap (the visualizer, app/Visualizer): the latest mono samples of what plays.
    bool waveform(float* samples, int count, audio::AudioEngine::WaveInfo* info = nullptr) const {
        return !remote_ && engine_->waveform(samples, count, info);
    }
    // The heard position with its time stamp and rate (video mode follows it). Its tag is the current item's while
    // clockTag() == clock().tag; otherwise the current item is not audible yet (loading, a crossfade not yet heard).
    audio::AudioEngine::Clock clock() const { return remote_ ? remote_->clock() : engine_->clock(); }
    uint64_t clockTag() const { return currentTag_; }
    std::string lastError() const { return lastError_; }
    size_t bufferedBytes() const { return remote_ ? 0 : engine_->bufferedBytes(); }
    // What the audio output does now (exclusive or shared mode, the device format; Ayarlar > Ses).
    audio::OutputInfo outputInfo() const { return engine_->outputInfo(); }

    // Fired on the UI thread whenever state/track/queue changes (not for position ticks).
    std::function<void()> onChanged;
    std::function<void(const Track&)> onTrackChanged;
    std::function<void(const std::wstring& message)> onError;   // for toasts

    // Offline playback: asked (on the UI thread) before each resolve — return the local file path for a
    // downloaded track to play it from disk instead of YouTube, or "" to resolve normally.
    std::function<std::wstring(const std::string& trackId)> localFileFor;
    // Media type hint for a local file, by extension (mp3, m4a/mp4/aac, flac, wav, wma, ogg/opus, webm, mka).
    // "" = unknown (Media Foundation sniffs the content).
    static std::string localMimeType(const std::wstring& path);

    // Song cache (player/AudioCache; owned by the caller, outliving the player). Set: a YouTube / backup-server song
    // whose stream arrived completely while it played (current or preloaded item, not a preview) is kept, and a song
    // whose known video is cached in the current quality's format plays from the file, without resolving anything;
    // when resolving fails (offline), any cached format of it plays. Everything else (gapless preload, crossfade, seek,
    // preview, listen together, video mode) behaves the same for both. A cached file that fails to play is dropped and
    // the song resolved again.
    void setCache(AudioCache* cache) { cache_ = cache; }
    AudioCache* cache() const { return cache_; }
    bool currentFromCache() const { return !currentCacheKey_.empty(); }

    // Kara liste: asked (UI thread) whenever the player picks an item by itself — auto-advance, next / previous,
    // the start of a context played without a start index (header play / shuffle), the repeat wrap and the
    // prefetch. true = pass over it. An item the user picks directly (playContext's start index, jumpTo) still plays.
    std::function<bool(const Track&)> shouldSkip;
    // Endless playback: fired (UI thread, posted) when a track starts with at most one playable item left after it
    // and repeat off, and again when the queue runs out. The handler may append later with extend().
    std::function<void()> onQueueLow;
    // Playable (not skipped) items after the current slot, counting at most `limit`.
    int remainingPlayable(int limit = 1 << 30) const;
    // Bumped by playContext(): a new queue (features keep per-queue state against it).
    uint64_t queueGeneration() const { return queueGen_; }
    // Appends tracks (unplayable ones dropped) at the end of the play order, after a shuffled remainder too. When
    // playback had stopped at the end of the queue it continues with the first appended track. Returns #appended.
    int extend(const std::vector<Track>& tracks);
    // The skip rule changed (kara liste edit): drops a prepared next track that is now skipped and notifies.
    void skipRulesChanged();
    // Smart shuffle / "Geliştir" (Track::recommended): removes the recommended items that haven't played yet (after
    // the current slot) from the queue for good, so a later reshuffle doesn't bring them back. The user's own items and
    // the playing item stay. Returns how many went.
    int dropRecommendations();
    // A recommendation the user added to the collection: its queue items become ordinary ones.
    void clearRecommended(const std::string& trackId);
    // New metadata for queue items with t.id (a local file whose tags were edited): name, artists, album, number and
    // duration change, the item stays where it is (and keeps playing). Returns how many items changed.
    int updateTrackInfo(const Track& t);

    // Internet radio: asked (UI thread) before each resolve, like localFileFor. A returned stream makes the item a
    // live, endless stream: no duration, no seeking, no prefetch / gapless handoff; the engine reconnects when the
    // stream drops. mimeType "" = let the engine sniff (audio/mpeg, audio/aac, audio/ogg, HLS playlists...).
    // positionMs() is the listening time since the item started; pause keeps only a few seconds and play resumes
    // live. next / previous walk the queue (the station list); a restored session resumes the station live.
    struct LiveStream {
        std::string url;
        std::string mimeType;
        bool allowLocalNetwork = false;   // tests with a local server; stations reach only the public internet
    };
    std::function<std::optional<LiveStream>(const Track&)> liveStreamFor;
    bool isLive() const { return live_; }            // the current item is a live stream
    // The station's current song (ICY "StreamTitle", e.g. "Artist - Title"), "" when it sends none. Changes fire
    // onLiveTitle on the UI thread (and onChanged).
    const std::wstring& liveTitle() const { return liveTitle_; }
    std::function<void(const std::wstring& title)> onLiveTitle;
    // Codec, bitrate, station name (icy-name), buffer and reconnect count of the live item (active = false otherwise).
    audio::LiveInfo liveInfo() const { return remote_ ? audio::LiveInfo{} : engine_->liveInfo(); }
    // A live item failed for good (UI thread, before the error toast and the move to the next item): kind is
    // UnsupportedFormat for a codec / container this engine can't play (see AudioEngine::supportsLiveCodec) and
    // Network when the station could not be reached or kept dropping.
    std::function<void(const Track& station, audio::ErrorKind kind)> onLiveFailed;

    // Direct media (podcast episodes): asked (UI thread) before each resolve, after liveStreamFor and localFileFor. A
    // returned stream plays from its URL — seekable, with a duration — instead of a YouTube match: no prefetch / gapless
    // handoff and no match to change. `resolve` (optional) runs on a worker first (redirects, length) and may throw to
    // fail the item; a network error during playback resolves it again (twice) before the item fails.
    struct DirectStream {
        std::string url;
        std::string mimeType;          // "" = let Media Foundation sniff
        int64_t contentLength = 0;     // 0 = probed by the first request
        std::string userAgent;         // the stream's User-Agent (StreamSource::userAgent); "" = the engine's default
        std::function<DirectStream(const YoutubeExplode::CancellationToken&)> resolve;
    };
    std::function<std::optional<DirectStream>(const Track&)> directStreamFor;
    // Resume: asked (UI thread) when an item starts from its beginning (not a seek, re-resolve or restored position);
    // a position > 0 starts it there (podcast episodes continue where they were left).
    std::function<int64_t(const Track&)> startPositionFor;

    // Resume support (last session). Set liveStreamFor first, so a restored station shows as live. Whatever plays is
    // stopped first (listen together gives a guest its own queue back this way).
    void restoreSession();
    void saveSession() const;

    // ---- Listen together (app/Together) ----------------------------------------------------------------------------
    // While set, every command that changes what plays is offered to the filter first (UI thread): true = it took the
    // command and the player does nothing. Volume and the audio settings are never filtered. Commands given inside a
    // Unfiltered scope (the session itself following the host) skip it.
    enum class Command {
        PlayContext, ReplaceUpcoming, PlayNext, Enqueue, InsertAt, Extend, Play, Pause, TogglePause, Next, Previous,
        Seek, JumpTo, RemoveAt, Move, ClearQueue, Shuffle, Repeat, Speed, UseMatch,
        SwitchQueue,   // another queue plays (switchQueue, newQueue, deleting the active one)
        EditQueues,    // the queue set changes, not what plays (rename, delete another one, move the upcoming songs out)
    };
    struct CommandArgs {
        const std::vector<Track>* tracks = nullptr;   // PlayContext / ReplaceUpcoming / Enqueue / InsertAt / Extend;
                                                      // PlayNext: its one track
        int index = -1;                               // PlayContext: start index; JumpTo / RemoveAt / Move: the slot;
                                                      // SwitchQueue / EditQueues: the queue (-1: moving songs out)
        int to = -1;                                  // Move: target slot
        int64_t ms = 0;                               // Seek
    };
    std::function<bool(Command, const CommandArgs&)> commandFilter;
    class Unfiltered {
    public:
        explicit Unfiltered(Player& p) : p_(p) { ++p_.unfiltered_; }
        ~Unfiltered() { --p_.unfiltered_; }
        Unfiltered(const Unfiltered&) = delete;
        Unfiltered& operator=(const Unfiltered&) = delete;

    private:
        Player& p_;
    };
    // Replaces the queue with `tracks` and loads `startIndex` at `startMs`, playing or paused (`autoplay`); no shuffle
    // pick, no resume position. A guest follows the host's queue and position this way.
    void playContextAt(std::vector<Track> tracks, int startIndex, PlayContext context, int64_t startMs, bool autoplay);
    // A listen-together guest: its song changes follow the host's, so AutoMix falls back to the smart crossfade (a
    // beat-matched overlap would stretch the drift between them). Takes effect from the next song prepared.
    void setFollowingHost(bool on) { followingHost_ = on; }
    // An AutoMix transition is playing now (the player bar's "AUTOMIX" badge). Cheap; UI thread. Never on a cast device.
    bool automixing() const { return !remote_ && engine_->automixing(); }

    // ---- Cast to device (app/Casting) --------------------------------------------------------------------------------
    // Items play on `output` instead of this PC's engine (nullptr: here again). What plays moves there at the same
    // position, playing or paused as it was (`keepPlaying` false: paused, for a device that was lost); the old output
    // stops. While an output is set the engine is silent: volume() / setVolume() are the device's (Settings::volume
    // stays), positionMs() and clock() follow it, speed is 1 (setSpeed() does nothing), there are no previews
    // (startPreview() refuses), no spectrum / waveform, no crossfade, and the next item is always prepared early (the
    // device may queue it gaplessly). WebM is asked for only if the output takes it.
    void setRemoteOutput(std::shared_ptr<RemoteOutput> output, bool keepPlaying = true);
    RemoteOutput* remoteOutput() const { return remote_.get(); }

    // ---- Song preview (app/Preview) ----------------------------------------------------------------------------------
    // A short sample of `track` over whatever plays, outside the queue: resolved like any item (a download, a local
    // file, YouTube with the backup source; no stations or podcast episodes), then the engine's preview voice fades it
    // in at `startMs` (-1 = previewStartFor's point, else 35 % in) while the current item fades out and holds its
    // position (AudioEngine::openPreview). The queue, the current item, status(), positionMs() and the notifications stay
    // as they are: nothing of it reaches the history, the stats, scrobbling, SMTC or Discord. keepMainRunning: the
    // current item keeps running muted instead (listen together: no drift). stopPreview() fades it out and the current
    // item back in; so does a command that changes what is heard (endsPreview()), before that command runs. One at a time:
    // a new one replaces the last. Returns its id (0: refused).
    enum class PreviewState { Idle, Resolving, Playing, Failed };
    uint64_t startPreview(const Track& track, int64_t startMs = -1, bool keepMainRunning = false);
    void stopPreview();
    PreviewState previewState() const { return previewState_; }
    // The current item is held (silent, its position standing still) under an audible preview.
    bool previewHoldsCurrent() const { return previewState_ == PreviewState::Playing && !previewKeepMain_; }
    uint64_t previewId() const { return previewId_; }
    int64_t previewPositionMs() const { return engine_->previewPositionMs(); }
    // Fired on the UI thread when the preview's state changes (Idle also when it ended by itself or a command stopped it).
    std::function<void(uint64_t id, PreviewState state)> onPreview;
    // Where a preview starts when startPreview() is given -1 (app: about 35 % in, past a known SponsorBlock segment).
    // `match` is null for a file; durationMs is the video's length when known, else the catalog's.
    std::function<int64_t(const Track& track, const youtube::Match* match, int64_t durationMs)> previewStartFor;

    // ---- Several queues (player/Queues.h) -----------------------------------------------------------------------------
    // Everything above works on the active queue. The others keep their songs, play order, slot, position, context,
    // shuffle and repeat (shuffle and repeat are per queue: the active queue's are Settings::shuffle / repeat).
    // Switching changes what plays: the queue left keeps its song and position; the queue switched to continues with
    // its own song from its own position when something was playing (or loading to play), else it shows that song
    // paused there (like a restored session: nothing loads until play). An empty queue stops playback. The set is part
    // of session.json (saveSession / restoreSession) and is saved on every change.
    const QueueSet& queues() const { return queues_; }
    bool switchQueue(int index);                       // false: bad index, already active, or filtered
    // A new, empty queue that becomes the active one (what played stays in its own queue, paused there). Returns its
    // index; -1 at QueueSet::kMax queues (or filtered).
    int newQueue(std::wstring name = {});
    // "Kuyruğu yeni sıraya taşı": the songs after the playing one leave this queue for a new one (its first song is the
    // one that would have played next; same context, shuffle and repeat). The playing song goes on and this queue ends
    // after it. Returns the new queue's index; -1 at the limit, with nothing to move, or filtered.
    int moveUpcomingToNewQueue(std::wstring name = {});
    bool renameQueue(int index, std::wstring name);
    // Removes a queue; the active one is left first for its neighbour (the one before it, else the one after), by the
    // switching rule. The last queue can't go.
    bool deleteQueue(int index);
    // The songs a queue holds (the active one: the player's own).
    int queueSize(int index) const;

private:
    // A song's stream: resolved from YouTube / a backup server, or found in the song cache (cachePath set; the stream
    // info then has no URL).
    struct Resolution {
        youtube::Resolved r;
        std::wstring cachePath;
        std::string cacheKey;
        std::string profile;   // AudioCache::profile() of the stream choice
        std::string trackId;
    };
    static Resolution resolveSong(youtube::MatchService& matcher, AudioCache* cache, const Track& track, bool webm, bool low,
                                  bool refresh, bool canWebm, const YoutubeExplode::CancellationToken& ct);
    struct Prepared {
        uint64_t tag = 0;
        int orderIndex = -1;
        std::string trackId;   // the item prepared (the gapless handoff re-checks its slot)
        youtube::Resolved resolved;   // empty for a local file
        audio::StreamSource source;   // what the engine preloaded (localPath set for a local file or a cached song)
        std::string cacheKey;         // a song from the song cache
    };

    void loadCurrent(int64_t startMs, bool autoplay);
    void startResolve(int orderIndex, int64_t startMs, bool autoplay, bool bypassStreamCache);
    void maybePrefetch();
    void onEngineState(audio::State s, uint64_t tag, uint64_t at);   // at: GetTickCount64() on the engine thread
    void onEngineEnded(uint64_t finished, uint64_t next);
    // The engine moved on to the prepared track by itself (a gapless handoff or crossfade at the current item's end): it
    // becomes the current item, at its slot in the queue as it is now. False (prepared_ dropped) when it left the queue.
    bool followPrepared();
    void onEngineError(audio::ErrorKind kind, const std::string& message, uint64_t tag);
    void onEngineTitle(const std::string& title, uint64_t tag);
    void clearLiveTitle();
    void advance(bool userInitiated);
    bool skipped(int orderIndex) const;
    int playableFrom(int orderIndex, int step) const;   // first non-skipped slot walking by `step`, or -1
    int countPlayable() const;                          // non-skipped slots in the whole play order
    int upcomingSlot() const;                           // the slot that plays after the current one, or -1
    void dropPrepared();                                // forget the prepared next track + any prefetch in flight
    void stopAtEnd();
    void checkQueueLow();
    void scheduleErrorAdvance();                        // after a terminal failure: advanceAfterError() in 1.5 s
    void advanceAfterError();
    void restoreSessionFile();
    void rebuildOrder(int keepItemIndex);
    void notify();
    // `keep`: a complete download goes to the song cache (queue items; previews only read it).
    audio::StreamSource sourceFor(const Resolution& res, uint64_t tag, int64_t durationHint, bool keep) const;
    audio::StreamSource localSource(const std::wstring& path, uint64_t tag, int64_t durationHint) const;
    int crossfadeInto(int orderIndex) const;   // crossfade length (ms) from the current item into that slot, 0 = gapless
    audio::Transition transitionFor(const Track& t) const;   // how a crossfade into `t` mixes (Settings::transition)
    static float speedFor(const Track& t);     // the remembered speed of its kind
    audio::SpeechDsp speechOf(const Track& t) const { return speechFor ? speechFor(t) : audio::SpeechDsp{}; }

    youtube::MatchService& matcher_;
    std::unique_ptr<audio::AudioEngine> engine_;
    std::shared_ptr<RemoteOutput> remote_;   // a cast device (setRemoteOutput): items play there, the engine is idle
    audio::EngineEvents makeEvents();       // the engine's / a remote output's events, posted to onEngine*()
    // What plays the items: the remote output when set, else the engine.
    uint64_t outTag() const { return remote_ ? remote_->currentTag() : engine_->currentTag(); }
    int64_t outPosition() const { return remote_ ? remote_->positionMs() : engine_->positionMs(); }
    int64_t outDuration() const { return remote_ ? remote_->durationMs() : engine_->durationMs(); }
    void outOpen(const audio::StreamSource& s, const Track& track, int64_t startMs, bool autoplay);
    void outPreload(const audio::StreamSource& s, const Track& track);
    void outClearPreload();
    void outStop();
    bool webmAllowed() const { return allowWebm_ && (!remote_ || remote_->acceptsWebm()); }
    Lifetime life_;

    std::vector<Track> items_;
    std::vector<int> order_;
    int pos_ = -1;
    PlayContext context_;
    bool shuffle_ = false;
    RepeatMode repeat_ = RepeatMode::Off;

    Status status_ = Status::Idle;
    uint64_t tagCounter_ = 0;
    uint64_t currentTag_ = 0;           // tag of the load in flight / playing
    std::optional<youtube::Match> match_;
    youtube::StreamInfo stream_;
    std::optional<Prepared> prepared_;  // next track resolved (and handed to engine.preload)
    uint64_t prefetchTag_ = 0;          // prefetch resolve in flight
    std::string preloadFailed_;         // the track whose preload the engine rejected (not preloaded again)
    int retries_ = 0;
    int64_t pendingSeekMs_ = -1;
    bool allowWebm_ = false;
    bool currentLocal_ = false;         // the current item plays from a local file (no YouTube fallbacks)
    AudioCache* cache_ = nullptr;
    std::string currentCacheKey_;       // the current item plays from the song cache (this entry)
    std::string dropCacheKey_;          // a cached file that failed: the next resolve removes it first
    uint64_t loadStartedAt_ = 0;        // GetTickCount64() when the current item's load began (0: reported)
    const char* loadVia_ = "";          // how it is loaded: "network", "song cache", "file", "preloaded"...
    int failStreak_ = 0;                // consecutive tracks that failed to start (stops a queue that can't play)
    uint64_t errorTag_ = 0;             // the load scheduleErrorAdvance() is for
    bool endedAtEnd_ = false;           // stopped because the queue ran out (extend() continues)
    uint64_t queueGen_ = 0;
    std::string lastError_;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> resolveCts_;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> prefetchCts_;
#ifdef _WIN32
    uintptr_t timer_ = 0;                // Windows: the prefetch check's SetTimer id
#endif
    bool live_ = false;                 // current item plays through liveStreamFor (internet radio)
    bool direct_ = false;               // current item plays through directStreamFor (podcast episode)
    std::wstring liveTitle_;            // ICY StreamTitle of the current live item
    int unfiltered_ = 0;                // Unfiltered scopes open (commandFilter skipped)
    bool followingHost_ = false;        // setFollowingHost
    // Song preview.
    uint64_t previewId_ = 0;
    uint64_t previewTag_ = 0;           // engine tag of the preview in flight (0 = none)
    PreviewState previewState_ = PreviewState::Idle;
    bool previewKeepMain_ = false;
    std::shared_ptr<YoutubeExplode::CancellationTokenSource> previewCts_;
    void openPreview(audio::StreamSource s, int64_t startMs, const Track& track, const youtube::Match* match, int64_t durationMs);
    void setPreviewState(PreviewState s);
    void onEnginePreview(audio::State s, uint64_t tag);
    // Commands that change what is heard now: they end a song preview first (the current item comes back, then the
    // command applies). Queue edits (endless playback appending, smart shuffle) leave it playing.
    static bool endsPreview(Command c) {
        switch (c) {
        case Command::PlayContext: case Command::Play: case Command::Pause: case Command::TogglePause:
        case Command::Next: case Command::Previous: case Command::Seek: case Command::JumpTo: case Command::Speed:
        case Command::UseMatch: case Command::SwitchQueue: return true;
        default: return false;
        }
    }
    // Several queues: the active queue as it stands / replacing it with another (playing, or loaded paused).
    QueueState captureQueue() const;
    void installQueue(QueueState q, bool autoplay);
    bool playingOrLoading() const;   // a switch keeps playing
    QueueSet queues_;
    // Not a `= {}` default argument: GCC refuses that for a nested struct with member initializers.
    bool filtered(Command c) { return filtered(c, CommandArgs{}); }
    bool filtered(Command c, const CommandArgs& a) {
        if (previewState_ != PreviewState::Idle && unfiltered_ == 0 && endsPreview(c)) stopPreview();
        if (!commandFilter || unfiltered_ > 0) return false;
        const auto filter = commandFilter;   // the filter may end the session (and clear itself)
        return filter(c, a);
    }
};

} // namespace st::player
