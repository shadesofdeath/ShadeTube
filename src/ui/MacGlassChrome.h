#pragma once
// Native macOS 26 window host, Liquid Glass chrome surfaces (AppKit NSGlassEffectView / NSGlassEffectContainerView),
// transparent unified titlebar with native traffic lights, and CoreText custom font registration.
#include "gfx/Theme.h"
#include "gfx/Types.h"

#include <functional>
#include <memory>
#include <string>

namespace st::ui::mac {

// Registers bundled variable/mono fonts (BricolageGrotesque.ttf, JetBrainsMono.ttf) with CoreText.
bool registerBundledFonts();

enum class GlassSlot {
    Sidebar,
    PlayerBar,
    TopChrome,
    Popover,
};

enum class GlassStyle {
    Regular,
    Clear,
};

struct GlassSlotSpec {
    gfx::Rect frame;
    float cornerRadius = 16.f;
    GlassStyle style = GlassStyle::Regular;
    gfx::Color tint{0, 0, 0, 0};
    bool visible = false;
};

class GlassWindowHost {
public:
    GlassWindowHost(const std::wstring& title, float width, float height, float minWidth = 960.f, float minHeight = 600.f);
    ~GlassWindowHost();
    GlassWindowHost(const GlassWindowHost&) = delete;
    GlassWindowHost& operator=(const GlassWindowHost&) = delete;

    void show();
    void close();
    void* nativeWindow() const;

    void applyTheme(const gfx::Palette& palette, bool light);
    void setSlot(GlassSlot slot, const GlassSlotSpec& spec);
    void setContainerSpacing(float spacing);
    void setOnResize(std::function<void(gfx::Size)> onResize);

    gfx::Size contentSize() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Attaches a 3-layer AppKit + Liquid Glass compositing host to an existing NSWindow and foreground NSView:
//   back:   backdropView (CALayer presenting the scrollable page backdrop CGImage)
//   middle: NSGlassEffectContainerView + 4 NSGlassEffectView slots (Sidebar, PlayerBar, TopChrome, Popover)
//   front:  foregroundView (transparent CALayer for chrome controls, wave, EdgeLight, and overlays)
class GlassOverlayController {
public:
    GlassOverlayController(void* nsWindow, void* foregroundView, float widthPt, float heightPt);
    ~GlassOverlayController();
    GlassOverlayController(const GlassOverlayController&) = delete;
    GlassOverlayController& operator=(const GlassOverlayController&) = delete;

    void applyTheme(const gfx::Palette& palette, bool light);
    void setBackdropCGImage(const void* cgImage, double contentsScale, int pxW, int pxH);
    void setBackdropIOSurface(const void* ioSurface, double contentsScale, int pxW, int pxH);
    void setSlot(GlassSlot slot, const GlassSlotSpec& spec, float zoom);
    void setContainerSpacing(float spacingPt);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Presents a native AppKit NSAlert confirmation sheet attached to `nsWindow`.
// Calls `done(true)` when confirmed or `done(false)` when cancelled.
void showConfirmSheet(void* nsWindow, const std::wstring& title, const std::wstring& body,
                      const std::wstring& okLabel, const std::wstring& cancelLabel,
                      bool destructive, std::function<void(bool accepted)> done);

} // namespace st::ui::mac
