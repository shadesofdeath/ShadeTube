// Developer test for youtube/JsEngine (QuickJS-ng behind YoutubeExplode's IJsEngine), offline:
//   basics     a one-off script and a kept setup give their results; the setup is kept between expressions
//   deadline   a setup or an expression that never ends stops at its deadline with an error; an interrupted kept
//              context is dropped, and the next evaluation works again; the player's own try / catch can't swallow it
//   cancel     a cancelled token stops a running evaluation at once; one cancelled before it starts never runs
//   trim       trim() returns at once while an evaluation runs (the UI thread never waits on the engine)
//   gate       a closed gate refuses every evaluation
//   jsengine_test
#include "youtube/JsEngine.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

using namespace st::youtube;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

// The error text of an evaluation, or "" when it returned.
template <class F>
std::string errorOf(F&& f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

bool contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

const std::string kSetup = "var calls = 0; function solve(x) { calls++; return x.split('').reverse().join(''); }";

void basics() {
    std::printf("basics\n");
    QuickJsEngine js;
    CHECK(js.evaluate("1 + 2") == "3");
    CHECK(js.evaluate(kSetup, "solve('abc')") == "cba");
    CHECK(js.holdsSetup());
    CHECK(js.evaluate(kSetup, "solve('xy') + calls") == "yx2");   // the same context: calls went on
}

void deadline() {
    std::printf("deadline\n");
    QuickJsEngine js;
    js.setLimits(300ms, 150ms);
    auto t = Clock::now();
    std::string e = errorOf([&] { js.evaluate("for (;;) {}"); });
    CHECK(contains(e, "longer than 300 ms"));
    CHECK(msSince(t) < 2000);
    t = Clock::now();
    e = errorOf([&] { js.evaluate("for (;;) {}", "1"); });   // a setup that never ends
    CHECK(contains(e, "longer than 300 ms") && !js.holdsSetup());
    CHECK(msSince(t) < 2000);
    CHECK(js.evaluate(kSetup, "solve('ab')") == "ba");
    t = Clock::now();
    // The player's own try / catch can't swallow the interrupt.
    e = errorOf([&] { js.evaluate(kSetup, "for (;;) { try { while (true) {} } catch (x) {} }"); });
    CHECK(contains(e, "longer than 150 ms"));
    CHECK(msSince(t) < 2000);
    CHECK(!js.holdsSetup());   // interrupted mid-way: dropped
    CHECK(js.evaluate(kSetup, "solve('ok') + calls") == "ko1");   // a fresh context works again
}

void cancel() {
    std::printf("cancel\n");
    QuickJsEngine js;
    YoutubeExplode::CancellationTokenSource cts;
    std::thread skip([&] {
        std::this_thread::sleep_for(100ms);
        cts.cancel();   // the song was skipped
    });
    const auto t = Clock::now();
    const std::string e = errorOf([&] { js.evaluate(kSetup, "for (;;) {}", cts.token()); });
    skip.join();
    CHECK(contains(e, "cancelled"));
    CHECK(msSince(t) < 1500);   // well before the 2 s expression deadline
    CHECK(contains(errorOf([&] { js.evaluate("1", cts.token()); }), "cancelled"));
    CHECK(js.evaluate(kSetup, "solve('z')") == "z");
}

void trim() {
    std::printf("trim\n");
    QuickJsEngine js;
    js.setLimits(1500ms, 1500ms);
    std::thread busy([&] { errorOf([&] { js.evaluate("for (;;) {}"); }); });
    std::this_thread::sleep_for(200ms);   // the evaluation holds the engine now
    const auto t = Clock::now();
    js.trim();
    CHECK(msSince(t) < 50);
    busy.join();
}

void gate() {
    std::printf("gate\n");
    QuickJsEngine js;
    bool open = false;
    js.gate = [&] { return open; };
    CHECK(contains(errorOf([&] { js.evaluate("1"); }), "only run for Max"));
    open = true;
    CHECK(js.evaluate("40 + 2") == "42");
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    basics();
    deadline();
    cancel();
    trim();
    gate();
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
