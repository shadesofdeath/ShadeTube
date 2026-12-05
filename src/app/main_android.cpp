// ShadeTube entry point on Android: libshadetube.so, loaded by MainActivity (android/app/src/main/java/...). The
// activity starts the app once per process (nativeStart); the app then runs on its own thread, "the UI thread" of the
// native code, with GLib's default main context as on Linux (main_linux.cpp: the same startup and shutdown order).
// Android's main thread only forwards the activity's events, posted to that thread (ui/AndroidWindow.h).
//
// Files: the app's private storage stands in for the XDG folders (files/ -> data and config, cache/ -> cache), so
// core/Paths_linux.cpp places everything there; the music folder (downloads) is the app's external Music folder.
#include "app/App.h"
#include "app/AppContext.h"
#include "app/Instance.h"
#include "app/ProxySettings.h"
#include "app/ThemeStudio.h"
#include "core/Android.h"
#include "core/CrashHandler.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/AndroidWindow.h"
#include "ui/Anim.h"
#include "ui/Controls.h"

#include <android/native_window_jni.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>

namespace {

std::mutex g_startMutex;
std::condition_variable g_startCv;
bool g_started = false;   // the app thread exists
bool g_ready = false;     // its Dispatcher takes posts

// fontconfig has no configuration on Android: the system's fonts, its cache in ours.
void writeFontConfig(const std::filesystem::path& files, const std::filesystem::path& cache) {
    const auto conf = files / "fonts.conf";
    std::ofstream out(conf, std::ios::trunc);
    out << "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n"
           "  <dir>/system/fonts</dir>\n  <dir>/product/fonts</dir>\n"
        << "  <cachedir>" << (cache / "fontconfig").string() << "</cachedir>\n"
        << "  <alias><family>sans-serif</family><prefer><family>Roboto</family></prefer></alias>\n"
           "  <alias><family>monospace</family><prefer><family>Droid Sans Mono</family></prefer></alias>\n"
           "</fontconfig>\n";
    out.close();
    setenv("FONTCONFIG_FILE", conf.c_str(), 1);
}

// CA certificates for OpenSSL (curl uses its default paths, android/triplets): Android's store is a folder of PEM files
// named by OpenSSL's old subject hash, which today's OpenSSL does not look up; one bundle of them all instead.
void writeCaBundle(const std::filesystem::path& files) {
    const auto bundle = files / "cacert.pem";
    std::ofstream out(bundle, std::ios::trunc | std::ios::binary);
    std::error_code ec;
    for (const char* dir : {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"}) {
        bool any = false;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
            std::ifstream in(e.path(), std::ios::binary);
            out << in.rdbuf() << '\n';
            any = true;
        }
        if (any) break;   // the updatable store (Android 14+) replaces the system's
    }
    out.close();
    setenv("SSL_CERT_FILE", bundle.c_str(), 1);
}

void runApp() {
    std::signal(SIGPIPE, SIG_IGN);
    st::crash::install();
    auto& settings = st::Settings::get();
    settings.load();
    st::i18n::init(settings.language);
    g_set_prgname(st::app::instance::appId().c_str());
    g_set_application_name("ShadeTube");
    st::log::init();
    ST_LOG_INFO("app", "ShadeTube starting on Android (density {})", st::android::density());
    st::ui::motion::setReduced(settings.reduceMotion);
    st::ui::setFlatSeek(!settings.seekWave);
    st::app::proxysettings::applySaved();

    auto pool = std::make_unique<st::ThreadPool>(std::clamp(std::thread::hardware_concurrency(), 4u, 8u));
    st::ThreadPool::setShared(pool.get());
    st::Dispatcher::init();
    {
        std::lock_guard lock(g_startMutex);
        g_ready = true;
    }
    g_startCv.notify_all();
    st::app::proxysettings::installNotices();

    int code = 0;
    try {
        st::gfx::Device::get().init();
        st::gfx::Fonts::init();
        const bool light = st::app::resolveLightTheme(settings.theme);
        st::app::themes::startup(light);
        st::app::LaunchOptions options;
        st::app::App a(options);
        code = a.run();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("app", "fatal: {}", e.what());
        code = 1;
    }
    ST_LOG_INFO("app", "exit {}", code);
    st::app::proxysettings::uninstallNotices();
    st::log::shutdown();
    // The app quit ("Çıkış"): the activity goes with it, and the process (a new start begins from scratch).
    st::android::callVoid("finishAndExit", "()V");
    std::fflush(nullptr);
    _exit(code);
}

// Runs `fn` on the UI thread (dropped before the app is up).
void post(std::function<void()> fn) {
    {
        std::lock_guard lock(g_startMutex);
        if (!g_ready) return;
    }
    st::Dispatcher::post(std::move(fn));
}

} // namespace

#define ST_JNI(name) extern "C" JNIEXPORT void JNICALL Java_io_github_shadesofdeath_shadetube_MainActivity_##name

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    st::android::init(vm);
    return JNI_VERSION_1_6;
}

// The activity was created (again: a new activity of the same process keeps the running app).
ST_JNI(nativeStart)(JNIEnv* env, jobject activity, jstring filesDir, jstring cacheDir, jstring musicDir, jstring locale,
                    jfloat density) {
    st::android::setActivity(env, activity);
    st::android::setDensity(density);
    std::unique_lock lock(g_startMutex);
    if (g_started) return;
    g_started = true;
    const std::filesystem::path files = st::android::toUtf8(env, filesDir);
    const std::filesystem::path cache = st::android::toUtf8(env, cacheDir);
    setenv("HOME", files.c_str(), 1);
    setenv("XDG_DATA_HOME", (files / "data").c_str(), 1);
    setenv("XDG_CONFIG_HOME", (files / "config").c_str(), 1);
    setenv("XDG_STATE_HOME", (files / "state").c_str(), 1);
    setenv("XDG_CACHE_HOME", cache.c_str(), 1);
    setenv("XDG_RUNTIME_DIR", (cache / "run").c_str(), 1);
    if (const std::string lang = st::android::toUtf8(env, locale); !lang.empty())
        setenv("LANG", (lang + ".UTF-8").c_str(), 1);
    setenv("GSETTINGS_BACKEND", "memory", 1);
    std::error_code ec;
    std::filesystem::create_directories(cache / "run", ec);
    std::filesystem::create_directories(files / "config", ec);
    // GLib's special folders (g_get_user_special_dir: downloads go to Music/ShadeTube) come from user-dirs.dirs.
    if (const std::string music = st::android::toUtf8(env, musicDir); !music.empty())
        std::ofstream(files / "config" / "user-dirs.dirs", std::ios::trunc) << "XDG_MUSIC_DIR=\"" << music << "\"\n";
    writeFontConfig(files, cache);
    writeCaBundle(files);
    std::thread(runApp).detach();
    g_startCv.wait_for(lock, std::chrono::seconds(10), [] { return g_ready; });
}

ST_JNI(nativeSurface)(JNIEnv* env, jobject, jobject surface, jint width, jint height) {
    ANativeWindow* nw = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    post([nw, width, height] {
        st::ui::androidwin::setSurface(nw, width, height);
        if (nw) ANativeWindow_release(nw);   // setSurface keeps its own reference
    });
}

// surfaceDestroyed must not return before nothing draws on the surface any more.
ST_JNI(nativeSurfaceDestroyed)(JNIEnv*, jobject) {
    auto done = std::make_shared<std::promise<void>>();
    auto f = done->get_future();
    post([done] {
        st::ui::androidwin::setSurface(nullptr, 0, 0);
        done->set_value();
    });
    f.wait_for(std::chrono::seconds(2));
}

ST_JNI(nativeRefreshRate)(JNIEnv*, jobject, jfloat hz) {
    if (hz > 0) st::ui::frame::setRefreshMs(1000.0 / hz);   // atomic: no hop to the app thread
}

ST_JNI(nativeForeground)(JNIEnv*, jobject, jboolean on) {
    post([on] { st::ui::androidwin::setForeground(on); });
}

ST_JNI(nativeTouch)(JNIEnv*, jobject, jint action, jfloat x, jfloat y) {
    post([action, x, y] { st::ui::androidwin::touch(action, x, y); });
}

ST_JNI(nativeKey)(JNIEnv*, jobject, jint keyCode, jint unicodeChar, jint meta, jboolean down) {
    post([=] { st::ui::androidwin::key(keyCode, unicodeChar, meta, down); });
}

ST_JNI(nativeCommitText)(JNIEnv* env, jobject, jstring text) {
    post([t = st::android::toUtf8(env, text)] { st::ui::androidwin::commitText(t); });
}

ST_JNI(nativeDeleteBefore)(JNIEnv*, jobject, jint before) {
    post([before] { st::ui::androidwin::deleteBefore(before); });
}

ST_JNI(nativeBack)(JNIEnv*, jobject) {
    post([] { st::ui::androidwin::back(); });
}

// A link the activity was opened with (shadetube: / Spotify / YouTube, a share).
ST_JNI(nativeOpenLink)(JNIEnv* env, jobject, jstring link) {
    post([l = st::toWide(st::android::toUtf8(env, link))] { st::app::instance::deliverOpenLink(l); });
}
