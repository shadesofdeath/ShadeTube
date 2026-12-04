#pragma once
// The JavaScript engine YoutubeExplode solves the stream URL cipher with (YoutubeClientOptions::jsEngine): QuickJS-ng
// (external/quickjs-ng, MIT). Only signed-in manifests need it (Max quality: YouTube Music's web client answers with
// ciphered URLs); the anonymous clients return plain URLs.
//
// The whole-player solver evaluates the player (a few MB) and then asks it for a manifest's signatures and n values
// (IJsEngine::evaluate(setup, expression)). The engine keeps the context of the last player and runs only the
// expression while the player stays the same, so one song costs milliseconds after the first. The context is
// dropped after kIdle without a call (its memory comes back) and when another player arrives.
//
// Each evaluation runs on a thread of its own with an 8 MB stack: QuickJS's parser and interpreter recurse deeply
// on the player, deeper than a worker thread's default stack allows. One evaluation at a time.
#include <YoutubeExplode/JavaScript/IJsEngine.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace st::youtube {

class QuickJsEngine final : public YoutubeExplode::JavaScript::IJsEngine {
public:
    static constexpr auto kIdle = std::chrono::minutes(10);
    static constexpr size_t kMemoryLimit = size_t{512} << 20;   // a runaway script stops here, not the app

    QuickJsEngine();
    ~QuickJsEngine() override;
    QuickJsEngine(const QuickJsEngine&) = delete;
    QuickJsEngine& operator=(const QuickJsEngine&) = delete;

    std::string evaluate(const std::string& script) override;
    std::string evaluate(const std::string& setup, const std::string& expression) override;

    // When set and false, every evaluation is refused (as without an engine): the app runs JavaScript only for Max
    // quality's signed-in manifests, the anonymous clients keep today's behaviour. Any thread.
    std::function<bool()> gate;

    // Drops a kept player context that was idle for kIdle (housekeeping; also checked on each call).
    void trim();
    bool holdsSetup() const;   // tests

private:
    struct Context;
    std::string run(const std::string* setup, const std::string& code);

    mutable std::mutex mutex_;
    std::unique_ptr<Context> kept_;   // the last setup's context
    size_t keptHash_ = 0;
    size_t keptSize_ = 0;
    std::chrono::steady_clock::time_point lastUse_{};
};

} // namespace st::youtube
