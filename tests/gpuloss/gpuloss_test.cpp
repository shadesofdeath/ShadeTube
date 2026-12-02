// Developer test for losing the graphics device anywhere (docs/DEVELOPMENT.md 3.3), offline, on a hidden window. The
// device is "removed" by the dev hook SHADETUBE_GPU_LOSS (gfx::Device::simulatedLossAt), set here before the first frame.
//   create    the swap chain of the first frame can't be made (device removed): the device is recreated and the frame
//             drawn, nothing thrown
//   resize    ResizeBuffers finds the device removed (WM_SIZE, inside the window procedure): nothing thrown there, the
//             next frame recreates the device and draws
//   present   Present reports the device removed: recreated, the next frame draws
//   paint     a frame that throws (a widget's paint) never leaves Window::render(): the target is rebuilt, the next
//             frame draws, failedFrames() counts and resets
//   gpuloss_test
#include "gfx/Device.h"
#include "gfx/Text.h"
#include "gfx/Theme.h"
#include "ui/Window.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>

using namespace st;
using namespace st::ui;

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

// Paints a red square; throws from paint while `throws` > 0.
class Probe : public Widget {
public:
    int throws = 0, painted = 0;
    void paint(Canvas& c) override {
        if (throws > 0) {
            --throws;
            throw std::runtime_error("paint failed (test)");
        }
        ++painted;
        c.fillRect({10, 10, 50, 50}, Color::rgb(0xE03020));
    }
};

bool drawn(Window& w, Probe& p) {
    const int before = p.painted;
    w.invalidate();
    w.render();
    return p.painted > before && w.failedFrames() == 0;
}

} // namespace

int wmain() {
    SetConsoleOutputCP(CP_UTF8);
    // The first swap chain, the first ResizeBuffers and the third Present find the device removed.
    SetEnvironmentVariableW(L"SHADETUBE_GPU_LOSS", L"create:1,resize:1,present:3");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto& dev = gfx::Device::get();
    dev.init();
    gfx::Fonts::init();
    gfx::Theme::get().load(false);
    {
        WindowOptions o;
        o.title = L"gpuloss_test";
        o.width = 400;
        o.height = 300;
        o.minWidth = 200;
        o.minHeight = 150;
        Window w(o);
        auto probe = std::make_unique<Probe>();
        Probe& p = *probe;
        w.setRoot(std::move(probe));

        std::printf("\n== create\n");
        uint64_t gen = dev.generation();
        CHECK(drawn(w, p));   // presents #1
        CHECK(dev.generation() == gen + 1);
        CHECK(dev.removedReason() == S_OK);

        std::printf("\n== resize\n");
        gen = dev.generation();
        // WM_SIZE: ResizeBuffers fails inside the window procedure, then the synchronous frame recreates and draws.
        const int painted = p.painted;
        SetWindowPos(w.hwnd(), nullptr, 0, 0, 520, 380, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);   // presents #2
        CHECK(p.painted > painted && w.failedFrames() == 0);
        CHECK(dev.generation() == gen + 1);

        std::printf("\n== present\n");
        gen = dev.generation();
        w.invalidate();
        w.render();   // presents #3: removed
        CHECK(dev.generation() == gen + 1);
        CHECK(w.failedFrames() == 0);
        CHECK(drawn(w, p));
        const auto png = std::filesystem::temp_directory_path() / ("gpuloss_test_" + std::to_string(GetCurrentProcessId()) + ".png");
        CHECK(w.renderToPng(png.wstring()));
        std::error_code ec;
        std::filesystem::remove(png, ec);

        std::printf("\n== paint\n");
        p.throws = 2;
        w.invalidate();
        w.render();   // must not throw
        CHECK(w.failedFrames() == 1);
        w.render();
        CHECK(w.failedFrames() == 2);
        CHECK(drawn(w, p));   // drawn again: the count resets
    }
    dev.shutdown();
    CoUninitialize();
    std::printf("\n%s (%d failure%s)\n", g_failures ? "FAILED" : "PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
