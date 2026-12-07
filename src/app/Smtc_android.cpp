// Smtc on Android (see Smtc.h): the activity's MediaSession (MainActivity.java, mediaUpdate / mediaClear): the media
// notification, the lock screen, Bluetooth / headset buttons and Android's media controls. While something plays, the
// activity keeps PlaybackService in the foreground so the system lets the app play on in the background.
//
// Buttons arrive on Android's main thread (MainActivity: nativeMediaButton / nativeMediaSeek) and are posted to the UI
// thread, where they reach the one live Smtc (none after its destruction). The cover: its URL, loaded by the activity.
// Volume, shuffle and repeat have no notification controls here.
#include "app/Smtc.h"

#include "core/Android.h"
#include "core/Dispatcher.h"
#include "core/Log.h"

#include <jni.h>

#include <cstdlib>
#include <string>

namespace st::app {

namespace {

Smtc* g_live = nullptr;   // UI thread

std::string coverUrl(const catalog::Track& t) {
    const auto* img = catalog::pickImage(t.album.images, 480);
    if (!img) return {};
    const std::string& u = img->url;
    return u.rfind("https://", 0) == 0 || u.rfind("http://", 0) == 0 ? u : std::string{};
}

std::string joinArtists(const catalog::Track& t) {
    std::string out;
    for (const auto& a : t.artists) {
        if (a.name.empty()) continue;
        if (!out.empty()) out += ", ";
        out += a.name;
    }
    return out;
}

} // namespace

struct Smtc::Impl {
    bool ready = false;
    std::string trackKey, title, artist, album, cover;
    bool playing = false, canPrev = true, canNext = true;
    int64_t position = 0, duration = 0;

    // The session's whole state at once (the activity rebuilds its metadata only when the track changed).
    void push() {
        if (!ready) return;
        JNIEnv* env = android::env();
        jobject act = android::activity();
        if (!env || !act) return;
        jclass cls = env->GetObjectClass(act);
        jmethodID m = env->GetMethodID(cls, "mediaUpdate",
                                       "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ZJJZZ)V");
        if (m) {
            jstring jt = android::newString(env, title), ja = android::newString(env, artist),
                    jal = android::newString(env, album), jc = android::newString(env, cover);
            env->CallVoidMethod(act, m, jt, ja, jal, jc, static_cast<jboolean>(playing), static_cast<jlong>(position),
                                static_cast<jlong>(duration), static_cast<jboolean>(canPrev), static_cast<jboolean>(canNext));
            for (jstring s : {jt, ja, jal, jc}) env->DeleteLocalRef(s);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
    }
};

Smtc::Smtc() : impl_(std::make_unique<Impl>()) {}

Smtc::~Smtc() {
    if (g_live == this) g_live = nullptr;
    if (impl_->ready) android::callVoid("mediaClear", "()V");
}

bool Smtc::init(void*) {
    if (impl_->ready) return true;
    impl_->ready = android::activity() != nullptr;
    if (impl_->ready) g_live = this;
    ST_LOG_INFO("smtc", "media session {}", impl_->ready ? "ready" : "unavailable (no activity)");
    return impl_->ready;
}

bool Smtc::ready() const { return impl_->ready; }

void Smtc::setTrack(const catalog::Track& t) {
    auto& i = *impl_;
    const std::string key = t.id + '\x1f' + t.name;
    if (key == i.trackKey) return;
    i.trackKey = key;
    i.title = t.name;
    i.artist = joinArtists(t);
    i.album = t.album.name;
    i.cover = coverUrl(t);
    i.position = 0;
    i.duration = t.durationMs;
    i.push();
}

void Smtc::setPlaying(bool playing) {
    if (playing == impl_->playing) return;
    impl_->playing = playing;
    impl_->push();
}

void Smtc::setTimeline(int64_t positionMs, int64_t durationMs) {
    auto& i = *impl_;
    // The session extrapolates the position while playing: only a seek (a jump) or a new length is sent.
    const int64_t expected = i.position + (i.playing ? 1000 : 0);
    const bool jumped = std::llabs(positionMs - expected) > 2500;
    i.position = positionMs;
    if (!jumped && durationMs == i.duration) return;
    i.duration = durationMs;
    i.push();
}

void Smtc::setNavigation(bool canPrevious, bool canNext) {
    if (canPrevious == impl_->canPrev && canNext == impl_->canNext) return;
    impl_->canPrev = canPrevious;
    impl_->canNext = canNext;
    impl_->push();
}

void Smtc::clear() {
    auto& i = *impl_;
    i.trackKey.clear();
    i.playing = false;
    if (i.ready) android::callVoid("mediaClear", "()V");
}

void Smtc::setVolume(double) {}   // the system's own volume keys
void Smtc::setShuffle(bool) {}
void Smtc::setLoop(Loop) {}

} // namespace st::app

// ---- from MainActivity's MediaSession callback (Android's main thread) -----------------------------------------------

extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeMediaButton(JNIEnv*, jobject,
                                                                                                        jint button) {
    st::Dispatcher::post([button] {
        auto* s = st::app::g_live;
        if (!s || !s->onButton) return;
        using B = st::app::Smtc::Button;
        static constexpr B kButtons[] = {B::Play, B::Pause, B::Next, B::Previous, B::Stop};
        if (button >= 0 && button < 5) s->onButton(kButtons[button]);
    });
}

extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_nativeMediaSeek(JNIEnv*, jobject,
                                                                                                      jlong positionMs) {
    st::Dispatcher::post([positionMs] {
        if (auto* s = st::app::g_live; s && s->onSeek) s->onSeek(static_cast<int64_t>(positionMs));
    });
}
