// "Gizli oturum" (see PrivateSession.h).
#include "app/PrivateSession.h"

#include "core/Log.h"

#include <chrono>
#include <vector>

namespace st::app::privsession {

Ends endsFromSetting(const std::string& value) { return value == "restart" ? Ends::AtRestart : Ends::AfterHours; }

const char* settingValue(Ends e) { return e == Ends::AtRestart ? "restart" : "6h"; }

State begin(int64_t now, Ends ends) { return {true, now, ends == Ends::AfterHours ? now + kHours * 3600 : 0}; }

bool activeAt(const State& s, int64_t now) { return s.on && (s.endsAt == 0 || now < s.endsAt); }

int64_t persisted(const State& s, int64_t now) { return activeAt(s, now) && s.endsAt > 0 ? s.endsAt : 0; }

State restore(int64_t savedEndsAt, int64_t now) {
    // A saved end further away than a whole session is a clock that jumped back (or a hand edit): not trusted.
    if (savedEndsAt <= now || savedEndsAt - now > kHours * 3600) return {};
    return {true, savedEndsAt - kHours * 3600, savedEndsAt};
}

bool recordsWith(const State& s, Recorder, int64_t now) { return !activeAt(s, now); }

// ---- The session ----------------------------------------------------------------------------------------------------

namespace {

struct Global {
    State state;
    std::function<int64_t()> clock;
    std::vector<std::function<void()>> listeners;
};

Global& g() {
    static Global s;
    return s;
}

void notify() {
    auto ls = g().listeners;   // a listener may register another one
    for (auto& fn : ls)
        if (fn) fn();
}

} // namespace

void setClock(std::function<int64_t()> clock) { g().clock = std::move(clock); }

int64_t now() {
    if (const auto& c = g().clock) return c();
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void init(int64_t savedEndsAt) {
    g().state = restore(savedEndsAt, now());
    if (g().state.on) ST_LOG_INFO("private", "private session continues until {}", g().state.endsAt);
}

bool active() { return activeAt(g().state, now()); }

const State& state() { return g().state; }

void start(Ends ends) {
    if (active()) return;
    g().state = begin(now(), ends);
    ST_LOG_INFO("private", "private session started ({})", ends == Ends::AtRestart ? "until the app quits" : "6 hours");
    notify();
}

void stop() {
    if (!g().state.on) return;
    const bool was = active();
    g().state = {};
    ST_LOG_INFO("private", "private session ended");
    if (was) notify();
}

void toggle(Ends ends) {
    if (active()) stop();
    else start(ends);
}

bool records(Recorder r) { return recordsWith(g().state, r, now()); }

bool tick() {
    auto& s = g().state;
    if (!s.on || activeAt(s, now())) return false;
    s = {};
    ST_LOG_INFO("private", "private session ended (time is up)");
    notify();
    return true;
}

int64_t persistValue() { return persisted(g().state, now()); }

void onChanged(std::function<void()> fn) {
    if (fn) g().listeners.push_back(std::move(fn));
}

} // namespace st::app::privsession
