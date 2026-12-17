// ShadeTube native macOS 26 entry point: mirrors main_linux.cpp startup/shutdown lifecycle
// with NSApplication + STAppDelegate (URL scheme handling, Dock reopen, clean termination),
// Unix-socket single-instance forwarding, instance.lock serialization, and --self-test diagnostics.
#include "app/App.h"
#include "app/AppContext.h"
#include "app/Autostart.h"
#include "app/Instance.h"
#include "app/JamCrypto.h"
#include "app/MacHelpers.h"
#include "app/ProxySettings.h"
#include "app/Smtc.h"
#include "app/ThemeStore.h"
#include "app/ThemeStudio.h"
#include "app/WinShell.h"
#include "audio/AudioEngine.h"
#include "audio/Resampler.h"
#include "core/CrashHandler.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Resources.h"
#include "core/Secret.h"
#include "core/Settings.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"
#include "gfx/Bitmap.h"
#include "gfx/Device.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "recognize/Signature.h"
#include "ui/Anim.h"
#include "ui/Controls.h"
#include "ui/Layout.h"
#include "ui/TextBox.h"
#include "ui/Window.h"
#include "video/AudioAlign.h"
#include "video/Available.h"
#include "video/SyncScheduler.h"
#include "video/VideoPlayer.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <string>
#include <sys/file.h>
#include <thread>
#include <unistd.h>
#include <vector>

@interface STAppDelegate : NSObject <NSApplicationDelegate>
@end

@implementation STAppDelegate

- (void)application:(NSApplication*)sender openURLs:(NSArray<NSURL*>*)urls {
    (void)sender;
    for (NSURL* u in urls) {
        if (u.absoluteString.UTF8String) {
            st::app::instance::deliverOpenLink(st::toWide(u.absoluteString.UTF8String));
        }
    }
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    (void)flag;
    st::app::instance::deliverActivate();
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    if (const auto& quit = st::app::ctx().quitApp) {
        quit();
        return NSTerminateCancel;
    }
    return NSTerminateNow;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
    (void)sender;
    return NO;
}

@end

namespace {

std::optional<st::ThemeMode> themeArg(const std::string& v) {
    if (v == "light") return st::ThemeMode::Light;
    if (v == "dark") return st::ThemeMode::Dark;
    if (v == "system") return st::ThemeMode::System;
    return std::nullopt;
}

bool looksLikeLink(const std::string& a) {
    return !a.empty() && a[0] != '-' && a.find(':') != std::string::npos;
}

st::app::LaunchOptions parseArgs(int argc, char* argv[], bool& selfTest) {
    st::app::LaunchOptions o;
    const std::string autostartFlag = st::toUtf8(st::app::autostart::kFlag);
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a.rfind("-psn_", 0) == 0) continue;
        if (a == "--self-test") selfTest = true;
        else if (a == "--preview") o.preview = true;
        else if (a == "--play" && i + 1 < argc) o.previewPlay = argv[++i];
        else if (a == "--download" && i + 1 < argc) o.download = argv[++i];
        else if (a == "--open-link" && i + 1 < argc) o.openLink = st::toWide(argv[++i]);
        else if (a == "--play-episode" && i + 1 < argc) o.playEpisode = argv[++i];
        else if (a == "--route" && i + 1 < argc) o.route = argv[++i];
        else if (a == "--mini") o.mini = true;
        else if (a == "--command" && i + 1 < argc) o.command = st::app::winshell::parseCommand(st::toWide(argv[++i]));
        else if (a == "--crash-test") o.crashTest = true;
        else if (a == autostartFlag) o.autostart = true;
        else if (a == "--palette") o.palette = (i + 1 < argc && argv[i + 1][0] != '-') ? st::toWide(argv[++i]) : std::wstring();
        else if (a == "--restart-after" && i + 1 < argc) o.restartAfterPid = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (a == "--theme" && i + 1 < argc) {
            if (auto m = themeArg(argv[++i])) o.theme = m;
        } else if (a == "--toast-at" && i + 2 < argc) {
            o.toastAtMs = std::atoi(argv[++i]);
            o.toastText = st::toWide(argv[++i]);
        } else if (a == "--theme-at" && i + 2 < argc) {
            o.themeSwitchAtMs = std::atoi(argv[++i]);
            if (auto m = themeArg(argv[++i])) o.themeSwitchTo = *m;
            else o.themeSwitchAtMs = 0;
        } else if (a == "--screenshot" && i + 2 < argc) {
            o.screenshotAfterMs = std::atoi(argv[++i]);
            o.screenshotPath = st::toWide(argv[++i]);
        } else if (looksLikeLink(a) && o.openLink.empty()) {
            o.openLink = st::toWide(a);
        }
    }
    return o;
}

void waitForExit(uint32_t pid) {
    if (!pid || pid == static_cast<uint32_t>(getpid())) return;
    for (int i = 0; i < 150 && kill(static_cast<pid_t>(pid), 0) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int takeInstanceLock(int ms) {
    std::error_code ec;
    std::filesystem::create_directories(st::paths::appData(), ec);
    const std::string path = (st::paths::appData() / "instance.lock").string();
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    for (int waited = 0;; waited += 100) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return fd;
        if (errno != EWOULDBLOCK && errno != EINTR) return fd;
        if (waited >= ms) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    close(fd);
    return -2;
}

void releaseInstanceLock(int fd) {
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    close(fd);
}

void showFatal(const std::string& text) {
    std::fprintf(stderr, "ShadeTube: %s\n", text.c_str());
    @autoreleasepool {
        if (!NSApp) return;
        NSAlert* alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = @"ShadeTube";
        alert.informativeText = [NSString stringWithUTF8String:text.c_str()] ?: @"Unexpected error";
        [alert runModal];
    }
}

int runSelfTest() {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            ST_LOG_ERROR("selftest", "FAILED: {}", name);
            ++failures;
        }
    };

    auto& theme = st::gfx::Theme::get();
    ST_LOG_INFO("mac", "SelfTest: ThemeStore presets={} display='{}' mono='{}'",
                st::app::themes::store().presets().size(),
                st::toUtf8(st::gfx::Fonts::displayFamily()),
                st::toUtf8(st::gfx::Fonts::monoFamily()));
    check(st::app::themes::store().presets().size() >= 8, "ThemeStore 8 presets");

    st::gfx::Text heroText(L"Nocturne Volt", st::gfx::type::hero);
    const auto heroSize = heroText.measure(600.f);
    st::gfx::Text lyricText(L"Synced lyric active line test", st::gfx::type::lyricActive,
                            {st::gfx::TextAlign::Leading, true, true, 2});
    const auto lyricSize = lyricText.measure(360.f);
    st::gfx::Text monoText(L"03:42", st::gfx::type::monoDuration);
    const auto monoSize = monoText.measure(200.f);
    ST_LOG_INFO("mac", "SelfTest: Text hero=({:.1f}x{:.1f}) lyric=({:.1f}x{:.1f}) mono=({:.1f}x{:.1f})",
                heroSize.w, heroSize.h, lyricSize.w, lyricSize.h, monoSize.w, monoSize.h);
    check(heroSize.w > 0 && lyricSize.w > 0 && monoSize.w > 0, "CoreText measurement");

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef testCtx = CGBitmapContextCreate(
        nullptr, 64, 64, 8, 256, cs,
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst));
    CGColorSpaceRelease(cs);
    if (testCtx) {
        CGContextTranslateCTM(testCtx, 0, 64);
        CGContextScaleCTM(testCtx, 1.0, -1.0);
        st::gfx::Icons::draw(testCtx, "play", {4, 4, 24, 24}, theme.accent().base, 2.f);
        st::gfx::Icons::drawColored(testCtx, "logo/logo-mark", {32, 4, 24, 24}, 2.f);
        CGContextRelease(testCtx);
    }
    check(st::gfx::Icons::count() >= 2, "CoreGraphics SVG Icons");

    const uint8_t px[16] = {255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 0, 255, 255, 255, 0, 255};
    if (auto bmp = st::gfx::createBitmap(px, 2, 2, 8)) {
        st::gfx::Pixels imgPx;
        imgPx.bgra.assign(px, px + 16);
        imgPx.width = 2;
        imgPx.height = 2;
        imgPx.stride = 8;
        const auto png = st::gfx::encodePng(imgPx);
        check(!png.empty(), "PNG encode");
    } else {
        check(false, "Bitmap creation");
    }

    if (const auto sealed = st::secret::protect("shadetube-selftest-ok", L"SelfTest")) {
        const auto opened = st::secret::unprotect(*sealed);
        check(opened && *opened == "shadetube-selftest-ok", "Keychain/Secret roundtrip");
    } else {
        check(false, "Keychain/Secret protect");
    }

    {
        st::ui::WindowOptions wo;
        wo.title = L"ShadeTube SelfTest";
        wo.width = 960;
        wo.height = 640;
        wo.customChrome = true;
        wo.themeCorners = true;
        auto win = std::make_unique<st::ui::Window>(wo);
        auto root = std::make_unique<st::ui::Column>(12.f, 24.f, 48.f, 24.f);
        root->add<st::ui::Label>(L"ShadeTube macOS 26 Native UI", st::gfx::type::hero);
        root->add<st::ui::Button>(st::ui::ButtonKind::Primary, L"Play Mix", "play");
        auto* box = root->add<st::ui::TextBox>(st::ui::TextBox::Look::Search, L"Search music...");
        win->setRoot(std::move(root));
        box->focus();
        win->simulateText(L"Nocturne Volt");
        win->paintNow();
        const auto pngPath = (st::paths::appData() / "selftest-ui.png").wstring();
        check(win->renderToPng(pngPath) && box->text() == L"Nocturne Volt", "UI Window renderToPng & TextBox");
    }

    {
        const auto devs = st::audio::AudioEngine::outputDevices();
        st::audio::AudioEngine engine(st::audio::EngineEvents{});
        st::audio::Resampler rs;
        rs.configure(44100, 48000, 2);
        std::vector<float> inPcm(441 * 2, 0.25f), outPcm;
        rs.process(inPcm.data(), 441, outPcm);
        rs.flush(outPcm);
        st::recognize::SignatureGenerator sig;
        std::vector<float> mono16k(16000, 0.1f);
        sig.feed(mono16k);
        const auto encoded = sig.signature().encode();
        ST_LOG_INFO("mac", "SelfTest: Audio devices={} resampled={} sig={} bytes",
                    devs.size(), outPcm.size(), encoded.size());
        check(!outPcm.empty() && !encoded.empty(), "Audio resampler & Shazam signature");
    }

    {
        const auto dec = st::video::optionalDecoders();
        st::video::SyncScheduler sched;
        sched.restart(0);
        const auto pick = sched.pick({{0, 33333}, {33333, 33333}}, 35000, 1.0, 100.0, false);
        std::vector<float> zeroMono(1200, 0.0f);
        const auto feat = st::video::analyzeAudio(zeroMono.data(), zeroMono.size(), 12000);
        ST_LOG_INFO("mac", "SelfTest: Video avail={} vp9={} av1={} pickShow={} featFrames={}",
                    st::video::kAvailable, dec.vp9, dec.av1, pick.show, feat.frames);
        check(st::video::kAvailable && feat.frames > 0, "Video subsystem");
    }

    // Batch 3B-4: JamCrypto AES-256-GCM + ECDH P-256 + Helpers
    {
        const auto key = st::app::jam::randomBytes(st::app::jam::kKeyBytes);
        const auto plain = st::app::jam::asBytes("hello shadetube listen together");
        const auto aad = st::app::jam::asBytes("topic/room-1");
        const auto sealed = st::app::jam::seal(key, plain, aad);
        const auto opened = st::app::jam::open(key, sealed, aad);
        check(opened && opened->size() == plain.size() &&
                  std::memcmp(opened->data(), plain.data(), plain.size()) == 0,
              "JamCrypto AES-256-GCM roundtrip");

        auto tampered = sealed;
        tampered.back() ^= 0xFF;
        check(!st::app::jam::open(key, tampered, aad).has_value(), "JamCrypto AES-GCM tamper rejection");
        check(!st::app::jam::open(key, sealed, st::app::jam::asBytes("wrong-aad")).has_value(),
              "JamCrypto AES-GCM wrong-AAD rejection");

        auto alice = st::app::jam::EcdhKey::generate();
        auto bob = st::app::jam::EcdhKey::generate();
        const auto ka = alice.derive(bob.publicKey(), "handoff");
        const auto kb = bob.derive(alice.publicKey(), "handoff");
        check(ka && kb && ka->size() == 32 && *ka == *kb, "JamCrypto ECDH P-256 shared key");

        const auto h = st::app::jam::sha256("abc");
        const auto hex = st::app::jam::toHex(h);
        const auto fromH = st::app::jam::fromHex(hex);
        const auto b64 = st::app::jam::base64url(h);
        const auto fromB = st::app::jam::fromBase64url(b64);
        check(hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" &&
                  fromH && fromH->size() == 32 && fromB && fromB->size() == 32,
              "JamCrypto SHA-256/Hex/Base64url");
    }

    {
        const std::string k2 = st::app::mac::collationKey(L"Mix 2", "en-US");
        const std::string k10 = st::app::mac::collationKey(L"Mix 10", "en-US");
        const std::string us = st::app::mac::countryName("US");
        ST_LOG_INFO("mac", "SelfTest: collation(2<10)={} countryName(US)='{}'", k2 < k10, us);
        check(!k2.empty() && !k10.empty() && k2 < k10, "CoreServices natural collationKey");
        check(!us.empty(), "Foundation countryName(US)");
    }

    st::gfx::Icons::clear();
    st::gfx::ImageCache::get().clear();
    ST_LOG_INFO("selftest", "Completed with {} failure(s)", failures);
    return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char* argv[]) {
    @autoreleasepool {
        std::signal(SIGPIPE, SIG_IGN);
        st::crash::install();

        bool selfTest = false;
        const auto options = parseArgs(argc, argv, selfTest);
        waitForExit(options.restartAfterPid);

        auto& settings = st::Settings::get();
        settings.load();
        st::i18n::init(settings.language);

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        STAppDelegate* delegate = [[STAppDelegate alloc] init];
        [NSApp setDelegate:delegate];
        [NSApp finishLaunching];

        const std::string appId = st::app::instance::appId();
        const bool unique = !selfTest && !options.preview && options.screenshotAfterMs == 0;
        if (unique) {
            const std::wstring cmdName = options.command != st::app::winshell::Command::None
                                             ? st::app::winshell::commandName(options.command)
                                             : std::wstring{};
            if (st::app::instance::tryForward(options.openLink, cmdName, options.autostart)) {
                return 0;
            }
        }

        int lock = takeInstanceLock(unique ? 20000 : 0);
        if (lock == -2) {
            if (unique) {
                std::fprintf(stderr, "ShadeTube: the previous instance has not finished exiting\n");
                return 0;
            }
            lock = -1;
        }
        if (unique) settings.load();

        st::log::init();
        ST_LOG_INFO("app", "ShadeTube starting (macOS bundle id {}{})", appId, selfTest ? ", --self-test" : "");
        if (options.crashTest) st::crash::crashForTest();
        st::ui::motion::setReduced(settings.reduceMotion);
        st::ui::setFlatSeek(!settings.seekWave);
        st::app::proxysettings::applySaved();

        auto pool = std::make_unique<st::ThreadPool>(std::clamp(std::thread::hardware_concurrency(), 4u, 8u));
        st::ThreadPool::setShared(pool.get());
        st::Dispatcher::init();
        st::app::proxysettings::installNotices();

        std::array<dispatch_source_t, 3> sigSources{};
        if (!selfTest) {
            const int sigs[3] = {SIGTERM, SIGINT, SIGHUP};
            for (size_t i = 0; i < 3; ++i) {
                const int sig = sigs[i];
                std::signal(sig, SIG_IGN);
                dispatch_source_t src =
                    dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, static_cast<uintptr_t>(sig), 0, dispatch_get_main_queue());
                if (src) {
                    dispatch_source_set_event_handler(src, ^{
                        static bool quitting = false;
                        const auto& quit = st::app::ctx().quitApp;
                        if (quitting || !quit) {
                            dispatch_source_cancel(src);
                            std::signal(sig, SIG_DFL);
                            std::raise(sig);
                            return;
                        }
                        quitting = true;
                        ST_LOG_INFO("app", "signal {}: quitting", sig);
                        quit();
                    });
                    dispatch_resume(src);
                    sigSources[i] = src;
                }
            }
        }

        int code = 0;
        bool serverStarted = false;
        try {
            st::gfx::Device::get().init();
            st::gfx::Fonts::init();
            const st::ThemeMode themeMode = options.theme.value_or(settings.theme);
            const bool light = st::app::resolveLightTheme(themeMode);
            ST_LOG_INFO("theme", "{} theme (mode {}{})", light ? "light" : "dark",
                        themeMode == st::ThemeMode::System ? "system" : themeMode == st::ThemeMode::Light ? "light" : "dark",
                        options.theme ? ", --theme" : "");
            st::app::themes::startup(light);

            if (selfTest) {
                code = runSelfTest();
            } else {
                st::app::instance::startServer();
                serverStarted = true;
                st::app::App a(options);
                code = a.run();
            }
        } catch (const std::exception& e) {
            ST_LOG_ERROR("app", "fatal: {}", e.what());
            const std::wstring text =
                st::i18n::format(st::tr(L"ShadeTube beklenmedik bir hata nedeniyle kapanıyor.\n\n{}"), {st::toWide(e.what())});
            showFatal(st::toUtf8(text));
            code = 1;
        }

        if (serverStarted) st::app::instance::stopServer();
        for (dispatch_source_t src : sigSources) {
            if (src) dispatch_source_cancel(src);
        }

        st::app::proxysettings::uninstallNotices();
        st::Dispatcher::shutdown();
        if (!pool->waitIdle(std::chrono::milliseconds(1500)) || st::app::App::servicesKept()) {
            ST_LOG_WARN("app", "exit {}: {} pool task(s) still running; ending the process", code, pool->running());
            st::log::shutdown();
            releaseInstanceLock(lock);
            std::fflush(nullptr);
            _exit(code);
        }
        pool.reset();
        st::ThreadPool::setShared(nullptr);
        st::gfx::Device::get().shutdown();
        ST_LOG_INFO("app", "exit {}", code);
        st::log::shutdown();
        releaseInstanceLock(lock);
        return code;
    }
}
