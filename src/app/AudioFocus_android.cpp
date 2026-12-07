// Headphones on Android (see AudioFocus.h): AudioRoute.java reports whether the sound goes to something personal (wired /
// USB headphones, a headset, Bluetooth audio) or out loud. That is the "default device" of the rules: unplugging moves
// it from the personal one to the speaker (a pause, Settings::pauseOnDeviceLoss), plugging back in returns it (a resume
// with Settings::resumeOnDeviceReturn). Calls and other players: audio focus, in Media.java.
#include "app/AudioFocus.h"

#include "core/Android.h"
#include "core/Log.h"

#include <jni.h>

#include <mutex>

namespace st::app::audiofocus {

namespace {

std::mutex g_mutex;
std::function<void(const Watcher::Event&)>* g_sink = nullptr;   // the live watcher's

Device route(bool personal) { return personal ? Device{L"android:personal", true} : Device{L"android:speaker", false}; }

bool personalNow() {
    JNIEnv* env = android::env();
    if (!env) return false;
    jclass cls = env->FindClass("io/github/shadesofdeath/shadetube/AudioRoute");
    if (!cls) {
        env->ExceptionClear();
        return false;
    }
    jmethodID m = env->GetStaticMethodID(cls, "personal", "()Z");
    const bool on = m && env->CallStaticBooleanMethod(cls, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return on;
}

} // namespace

struct Watcher::Impl {
    std::function<void(const Event&)> sink;
};

Watcher::Watcher(std::function<void(const Event&)> sink, std::wstring, bool) : impl_(std::make_unique<Impl>()) {
    impl_->sink = std::move(sink);
    const bool personal = personalNow();
    ST_LOG_INFO("audiofocus", "sound goes to {}", personal ? "headphones" : "the speaker");
    if (impl_->sink) impl_->sink({Event::Kind::Init, route(personal), false});
    std::lock_guard lock(g_mutex);
    g_sink = &impl_->sink;
}

Watcher::~Watcher() {
    std::lock_guard lock(g_mutex);
    if (g_sink == &impl_->sink) g_sink = nullptr;
}

void Watcher::setPreferred(std::wstring) {}   // one output: Android routes the sound itself
void Watcher::setOptOut(bool) {}
bool Watcher::running() const { return true; }

} // namespace st::app::audiofocus

// AudioRoute.java (Android's main thread): the route changed. The sink posts to the UI thread.
extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeAudioRoute(JNIEnv*, jclass,
                                                                                                       jboolean personal) {
    using namespace st::app::audiofocus;
    ST_LOG_INFO("audiofocus", "sound moved to {}", personal ? "headphones" : "the speaker");
    std::lock_guard lock(g_mutex);
    if (g_sink && *g_sink) (*g_sink)({Watcher::Event::Kind::DefaultChanged, route(personal), false});
}
