#include "youtube/JsEngine.h"

#include <quickjs.h>

#include <functional>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace st::youtube {

namespace {

constexpr size_t kThreadStack = size_t{8} << 20;
constexpr size_t kJsStack = size_t{6} << 20;   // QuickJS's own check, inside the thread's 8 MB

// Runs `fn` on a new thread with an 8 MB stack and waits for it.
void runOnBigStack(const std::function<void()>& fn) {
    struct Job {
        const std::function<void()>* fn;
    } job{&fn};
#ifdef _WIN32
    auto entry = [](void* p) -> unsigned {
        (*static_cast<Job*>(p)->fn)();
        return 0;
    };
    const uintptr_t h = _beginthreadex(nullptr, static_cast<unsigned>(kThreadStack), entry, &job,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) throw std::runtime_error("QuickJS: could not start its thread");
    WaitForSingleObject(reinterpret_cast<HANDLE>(h), INFINITE);
    CloseHandle(reinterpret_cast<HANDLE>(h));
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kThreadStack);
    pthread_t t;
    auto entry = [](void* p) -> void* {
        (*static_cast<Job*>(p)->fn)();
        return nullptr;
    };
    const int rc = pthread_create(&t, &attr, entry, &job);
    pthread_attr_destroy(&attr);
    if (rc != 0) throw std::runtime_error("QuickJS: could not start its thread");
    pthread_join(t, nullptr);
#endif
}

std::string exceptionText(JSContext* ctx) {
    JSValue e = JS_GetException(ctx);
    std::string text = "JavaScript error";
    if (const char* s = JS_ToCString(ctx, e)) {
        text = s;
        JS_FreeCString(ctx, s);
    }
    JS_FreeValue(ctx, e);
    return text;
}

} // namespace

struct QuickJsEngine::Context {
    JSRuntime* rt = nullptr;
    JSContext* ctx = nullptr;
    // The running evaluation's limits, read by the interrupt handler (on the evaluating thread).
    std::chrono::steady_clock::time_point deadline{};
    const YoutubeExplode::CancellationToken* cancel = nullptr;
    bool timedOut = false, cancelled = false;

    static int onInterrupt(JSContext*, void* opaque) {
        auto* self = static_cast<Context*>(opaque);
        if (self->cancel && self->cancel->isCancellationRequested()) return self->cancelled = true, 1;
        if (std::chrono::steady_clock::now() > self->deadline) return self->timedOut = true, 1;
        return 0;
    }

    Context() {
        rt = JS_NewRuntime();
        if (!rt) throw std::runtime_error("QuickJS: no runtime");
        JS_SetMemoryLimit(rt, kMemoryLimit);
        JS_SetMaxStackSize(rt, kJsStack);
        JS_SetInterruptHandler(rt, &Context::onInterrupt, this);
        ctx = JS_NewContext(rt);
        if (!ctx) {
            JS_FreeRuntime(rt);
            throw std::runtime_error("QuickJS: no context");
        }
    }
    bool interrupted() const { return timedOut || cancelled; }
    ~Context() {
        if (ctx) JS_FreeContext(ctx);
        if (rt) JS_FreeRuntime(rt);
    }

    // Evaluates `code` as a global script within `limit` (and until `ct` fires); the completion value as a string.
    // Call on the big-stack thread. Throws on an error, a timeout or a cancellation (interrupted() says which).
    std::string eval(const std::string& code, bool wantResult, std::chrono::milliseconds limit,
                     const YoutubeExplode::CancellationToken& ct) {
        JS_UpdateStackTop(rt);   // this thread is not the one before
        deadline = std::chrono::steady_clock::now() + limit;
        cancel = &ct;
        timedOut = cancelled = false;
        JSValue v = JS_Eval(ctx, code.c_str(), code.size(), "<player>", JS_EVAL_TYPE_GLOBAL);
        cancel = nullptr;
        if (JS_IsException(v)) {
            const std::string text = exceptionText(ctx);
            if (cancelled) throw std::runtime_error("QuickJS: the evaluation was cancelled");
            if (timedOut)
                throw std::runtime_error("QuickJS: the evaluation took longer than " + std::to_string(limit.count()) +
                                         " ms");
            throw std::runtime_error(text);
        }
        std::string out;
        if (wantResult)
            if (const char* s = JS_ToCString(ctx, v)) {
                out = s;
                JS_FreeCString(ctx, s);
            }
        JS_FreeValue(ctx, v);
        return out;
    }
};

QuickJsEngine::QuickJsEngine() = default;

QuickJsEngine::~QuickJsEngine() {
    std::lock_guard lock(mutex_);
    kept_.reset();
}

std::string QuickJsEngine::evaluate(const std::string& script) { return run(nullptr, script, {}); }

std::string QuickJsEngine::evaluate(const std::string& setup, const std::string& expression) {
    return run(&setup, expression, {});
}

std::string QuickJsEngine::evaluate(const std::string& script, const YoutubeExplode::CancellationToken& ct) {
    return run(nullptr, script, ct);
}

std::string QuickJsEngine::evaluate(const std::string& setup, const std::string& expression,
                                    const YoutubeExplode::CancellationToken& ct) {
    return run(&setup, expression, ct);
}

void QuickJsEngine::setLimits(std::chrono::milliseconds setup, std::chrono::milliseconds expression) {
    std::lock_guard lock(mutex_);
    setupLimit_ = setup;
    expressionLimit_ = expression;
}

std::string QuickJsEngine::run(const std::string* setup, const std::string& code,
                               const YoutubeExplode::CancellationToken& ct) {
    if (ct.isCancellationRequested()) throw std::runtime_error("QuickJS: the evaluation was cancelled");
    if (gate && !gate()) throw std::runtime_error("JavaScript is only run for Max quality");
    std::lock_guard lock(mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (kept_ && now - lastUse_ > kIdle) kept_.reset();
    lastUse_ = now;
    std::string result;
    std::exception_ptr error;
    runOnBigStack([&] {
        try {
            if (!setup) {   // a one-off script: a context of its own
                Context once;
                result = once.eval(code, true, setupLimit_, ct);
                return;
            }
            const size_t hash = std::hash<std::string>{}(*setup);
            if (!kept_ || keptHash_ != hash || keptSize_ != setup->size()) {
                kept_.reset();
                auto fresh = std::make_unique<Context>();
                fresh->eval(*setup, false, setupLimit_, ct);
                kept_ = std::move(fresh);
                keptHash_ = hash;
                keptSize_ = setup->size();
            }
            try {
                result = kept_->eval(code, true, expressionLimit_, ct);
            } catch (...) {
                if (kept_->interrupted()) kept_.reset();   // stopped mid-way: its state is not to be trusted
                throw;
            }
        } catch (...) {
            error = std::current_exception();
        }
    });
    if (error) std::rethrow_exception(error);
    return result;
}

void QuickJsEngine::trim() {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock) return;   // an evaluation runs: it checks the idle time itself, and the UI thread doesn't wait
    if (kept_ && std::chrono::steady_clock::now() - lastUse_ > kIdle) kept_.reset();
}

bool QuickJsEngine::holdsSetup() const {
    std::lock_guard lock(mutex_);
    return kept_ != nullptr;
}

} // namespace st::youtube
