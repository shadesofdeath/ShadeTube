#pragma once

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <string>

namespace YoutubeExplode::JavaScript {

/// Optional hook for a real JavaScript engine (QuickJS, Duktape, V8, a Node/Deno process...).
///
/// The library itself never needs a JS engine for the default code path:
///  - the primary innertube clients return plain, directly playable URLs;
///  - the signature cipher of the fallback client is solved by a built-in minimal
///    interpreter that understands the reverse / splice / swap transform plan.
///
/// The only thing that *requires* real JavaScript is the "n" throttling parameter on
/// URLs returned by web/TV clients, because YouTube's n-transform is a large obfuscated
/// function with loops, arrays and closures. When an engine is supplied, the library
/// extracts that function from the player source and asks the engine to evaluate it.
/// It is also used as a fallback for the signature cipher when the transform plan
/// cannot be extracted.
///
/// Without an engine, such URLs are returned with the original n value: they usually
/// still play, but may be throttled to real-time speed or, on some players, rejected.
class IJsEngine {
public:
    virtual ~IJsEngine() = default;

    /// Evaluates a self-contained script and returns the value of its last expression
    /// converted to a string. Throw any std::exception on failure.
    virtual std::string evaluate(const std::string& script) = 0;

    /// Evaluates `expression` in the state `setup` leaves behind (the whole-player solver: setup is the player, a few
    /// MB; the expression asks it for this manifest's signatures and n values). An engine may keep that state and run
    /// only the expression when the same setup comes again. The default evaluates setup + expression in one go.
    virtual std::string evaluate(const std::string& setup, const std::string& expression) { return evaluate(setup + expression); }

    /// The same, with the request's cancellation token: an engine that can interrupt a running script should stop
    /// when it is cancelled (the song was skipped). The defaults ignore the token.
    virtual std::string evaluate(const std::string& script, const CancellationToken& cancellationToken) {
        (void)cancellationToken;
        return evaluate(script);
    }
    virtual std::string evaluate(const std::string& setup, const std::string& expression,
                                 const CancellationToken& cancellationToken) {
        (void)cancellationToken;
        return evaluate(setup, expression);
    }
};

} // namespace YoutubeExplode::JavaScript
