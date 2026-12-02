#pragma once
// "Gizli oturum" (docs/DEVELOPMENT.md, "Private session"): while it is on, what plays leaves no trace. Every recorder
// asks records() before it records a play: the play history (Kitaplık › Geçmiş, Home's "Son çalınanlar"), the listening
// stats (and so Senin için listeler, kurallı listeler, Blend profiles and the year in review, which are built from them),
// the Library's recently played collections, the Radyo page's recent stations, Last.fm / ListenBrainz scrobbling and the
// Discord presence. ShadeTube never reports plays to Spotify, so Spotify's own "recently played" is untouched either way.
// Listen together, the queue, the song cache and podcast progress work as usual.
//
// It ends by itself: after kHours (the end time survives a restart), or with the app (Settings::privateSessionEnds
// "restart": not saved at all). The title bar shows a chip while it is on.
//
// Standalone (core only) so tests compile it directly. The state functions are UI-thread only; the clock is injectable.
#include <cstdint>
#include <functional>
#include <string>

namespace st::app::privsession {

inline constexpr int64_t kHours = 6;

enum class Ends { AfterHours, AtRestart };
Ends endsFromSetting(const std::string& value);   // "restart" -> AtRestart, anything else AfterHours
const char* settingValue(Ends e);

// ---- Pure rules (tests) -------------------------------------------------------------------------------------------
struct State {
    bool on = false;
    int64_t startedAt = 0;   // unix seconds
    int64_t endsAt = 0;      // unix seconds; 0 = with the app
};
State begin(int64_t now, Ends ends);
bool activeAt(const State& s, int64_t now);
// What Settings keeps for the next start: the end time of a timed session still running, else 0.
int64_t persisted(const State& s, int64_t now);
// The session at startup from what was kept: a timed one goes on until its end, nothing else survives a restart.
State restore(int64_t savedEndsAt, int64_t now);

// Every place that records a play. All of them stop while a private session runs.
enum class Recorder { History, Stats, LibraryRecents, RadioRecents, Scrobble, Discord };
bool recordsWith(const State& s, Recorder r, int64_t now);

// ---- The session (UI thread) ----------------------------------------------------------------------------------------
void setClock(std::function<int64_t()> clock);   // tests; default: the system clock (unix seconds)
int64_t now();
// Startup: restores a timed session from the saved end time (Settings::privateSessionUntil). `ends` = the setting.
void init(int64_t savedEndsAt);
bool active();
const State& state();
void start(Ends ends);
void stop();
void toggle(Ends ends);
bool records(Recorder r);   // !active()
// Housekeeping: ends a timed session whose time is up (listeners told). Returns true when it ended just now.
bool tick();
// The value to save in Settings::privateSessionUntil now.
int64_t persistValue();
// After every start / stop / expiry (UI thread); never unregistered.
void onChanged(std::function<void()> fn);

} // namespace st::app::privsession
