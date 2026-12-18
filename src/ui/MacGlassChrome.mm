#include "ui/MacGlassChrome.h"

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace st::ui::mac {

namespace {

NSColor* toNSColor(const gfx::Color& c) {
    return [NSColor colorWithSRGBRed:c.r green:c.g blue:c.b alpha:c.a];
}

std::string cfToStdString(CFStringRef s) {
    if (!s) return "error";
    const CFIndex len = CFStringGetLength(s);
    const CFIndex maxSize = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string out(static_cast<size_t>(std::max<CFIndex>(maxSize, 1)), '\0');
    if (CFStringGetCString(s, out.data(), maxSize, kCFStringEncodingUTF8)) {
        out.resize(std::strlen(out.c_str()));
        return out;
    }
    return "error";
}

std::filesystem::path findFontsDir() {
    @autoreleasepool {
        NSBundle* bundle = [NSBundle mainBundle];
        if (bundle.resourcePath) {
            std::filesystem::path p = std::filesystem::path(bundle.resourcePath.UTF8String) / "assets/fonts";
            std::error_code ec;
            if (std::filesystem::is_directory(p, ec)) return p;
        }
    }
    const auto exe = paths::executable();
    if (!exe.empty()) {
        for (const auto& rel : {"../Resources/assets/fonts", "assets/fonts"}) {
            std::error_code ec;
            auto p = exe.parent_path() / rel;
            if (std::filesystem::is_directory(p, ec)) return p;
        }
    }
    return {};
}

} // namespace

bool registerBundledFonts() {
    const auto dir = findFontsDir();
    if (dir.empty()) {
        ST_LOG_WARN("fonts", "assets/fonts directory not found in bundle");
        return false;
    }
    int registered = 0;
    @autoreleasepool {
        for (const char* name : {"BricolageGrotesque.ttf", "JetBrainsMono.ttf"}) {
            const auto path = dir / name;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec)) continue;
            NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
            CFErrorRef err = nullptr;
            if (CTFontManagerRegisterFontsForURL((__bridge CFURLRef)url, kCTFontManagerScopeProcess, &err)) {
                ++registered;
            } else if (err) {
                CFStringRef desc = CFErrorCopyDescription(err);
                ST_LOG_WARN("fonts", "CTFontManagerRegisterFontsForURL failed for {}: {}", name, cfToStdString(desc));
                if (desc) CFRelease(desc);
                CFRelease(err);
            }
        }
    }
    ST_LOG_INFO("fonts", "Registered {} bundled font(s) from {}", registered, dir.string());
    return registered > 0;
}

} // namespace st::ui::mac

@interface STGlassWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, copy) void (^onResizeBlock)(NSSize size);
@end

@implementation STGlassWindowDelegate
- (void)windowDidResize:(NSNotification*)notification {
    if (!self.onResizeBlock) return;
    NSWindow* win = notification.object;
    if (win.contentView) {
        self.onResizeBlock(win.contentView.bounds.size);
    }
}
@end

namespace st::ui::mac {

struct GlassWindowHost::Impl {
    NSWindow* window = nil;
    STGlassWindowDelegate* delegate = nil;
    NSView* rootView = nil;
    NSView* canvasLayerView = nil;
    NSGlassEffectContainerView* glassContainer = nil;
    NSView* glassContentHost = nil;
    std::array<NSGlassEffectView*, 4> slots{};
    std::function<void(gfx::Size)> onResize;
};

GlassWindowHost::GlassWindowHost(const std::wstring& title, float width, float height, float minWidth, float minHeight)
    : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        const NSRect rect = NSMakeRect(0, 0, width, height);
        const NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                       NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                                       NSWindowStyleMaskFullSizeContentView;
        NSWindow* win = [[NSWindow alloc] initWithContentRect:rect styleMask:mask backing:NSBackingStoreBuffered defer:NO];
        const std::string utf8 = st::toUtf8(title);
        win.title = [NSString stringWithUTF8String:utf8.c_str()] ?: @"ShadeTube";
        win.minSize = NSMakeSize(minWidth, minHeight);
        win.titlebarAppearsTransparent = YES;
        win.titleVisibility = NSWindowTitleHidden;
        win.releasedWhenClosed = NO;

        NSToolbar* toolbar = [[NSToolbar alloc] initWithIdentifier:@"shadetube.unified.toolbar"];
        win.toolbar = toolbar;
        win.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;

        for (NSWindowButton b : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
            [[win standardWindowButton:b] setHidden:NO];
        }

        NSView* root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
        root.wantsLayer = YES;
        root.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        NSView* canvas = [[NSView alloc] initWithFrame:root.bounds];
        canvas.wantsLayer = YES;
        canvas.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:canvas];

        NSGlassEffectContainerView* container = [[NSGlassEffectContainerView alloc] initWithFrame:root.bounds];
        container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        container.spacing = 12.0;

        NSView* containerContent = [[NSView alloc] initWithFrame:container.bounds];
        containerContent.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        container.contentView = containerContent;

        for (size_t i = 0; i < impl_->slots.size(); ++i) {
            NSGlassEffectView* glass = [[NSGlassEffectView alloc] initWithFrame:NSZeroRect];
            glass.hidden = YES;
            glass.style = NSGlassEffectViewStyleRegular;
            glass.cornerRadius = 16.0;
            NSView* inner = [[NSView alloc] initWithFrame:NSZeroRect];
            inner.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            glass.contentView = inner;
            [containerContent addSubview:glass];
            impl_->slots[i] = glass;
        }

        [root addSubview:container];
        win.contentView = root;
        [win center];

        STGlassWindowDelegate* del = [[STGlassWindowDelegate alloc] init];
        auto* rawImpl = impl_.get();
        del.onResizeBlock = ^(NSSize sz) {
            if (rawImpl && rawImpl->onResize) {
                rawImpl->onResize({static_cast<float>(sz.width), static_cast<float>(sz.height)});
            }
        };
        win.delegate = del;

        impl_->window = win;
        impl_->delegate = del;
        impl_->rootView = root;
        impl_->canvasLayerView = canvas;
        impl_->glassContainer = container;
        impl_->glassContentHost = containerContent;
    }
}

GlassWindowHost::~GlassWindowHost() { close(); }

void GlassWindowHost::show() {
    @autoreleasepool {
        [impl_->window makeKeyAndOrderFront:nil];
    }
}

void GlassWindowHost::close() {
    @autoreleasepool {
        if (impl_->window) {
            impl_->window.delegate = nil;
            [impl_->window close];
            impl_->window = nil;
        }
        impl_->delegate = nil;
    }
}

void* GlassWindowHost::nativeWindow() const { return (__bridge void*)impl_->window; }

void GlassWindowHost::applyTheme(const gfx::Palette& palette, bool light) {
    @autoreleasepool {
        if (!impl_->window) return;
        impl_->window.appearance = [NSAppearance appearanceNamed:(light ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua)];
        NSColor* bg = toNSColor(palette.bgBase);
        impl_->window.backgroundColor = bg;
        impl_->canvasLayerView.layer.backgroundColor = bg.CGColor;
    }
}

void GlassWindowHost::setSlot(GlassSlot slot, const GlassSlotSpec& spec) {
    @autoreleasepool {
        const size_t idx = static_cast<size_t>(slot);
        if (idx >= impl_->slots.size()) return;
        NSGlassEffectView* glass = impl_->slots[idx];
        const CGFloat totalH = impl_->rootView.bounds.size.height;
        // Convert top-down ShadeTube DIP rect into AppKit bottom-up coordinates.
        const NSRect flipped = NSMakeRect(spec.frame.x, totalH - (spec.frame.y + spec.frame.h), spec.frame.w, spec.frame.h);
        glass.frame = flipped;
        glass.cornerRadius = spec.cornerRadius;
        glass.style = (spec.style == GlassStyle::Clear) ? NSGlassEffectViewStyleClear : NSGlassEffectViewStyleRegular;
        glass.tintColor = (spec.tint.a > 0.001f) ? toNSColor(spec.tint) : nil;
        glass.hidden = !spec.visible;
    }
}

void GlassWindowHost::setContainerSpacing(float spacing) {
    @autoreleasepool {
        impl_->glassContainer.spacing = spacing;
    }
}

void GlassWindowHost::setOnResize(std::function<void(gfx::Size)> onResize) {
    impl_->onResize = std::move(onResize);
}

gfx::Size GlassWindowHost::contentSize() const {
    @autoreleasepool {
        const NSSize sz = impl_->rootView.bounds.size;
        return {static_cast<float>(sz.width), static_cast<float>(sz.height)};
    }
}

struct GlassOverlayController::Impl {
    NSWindow* window = nil;
    NSView* rootView = nil;
    NSView* backdropView = nil;
    NSGlassEffectContainerView* glassContainer = nil;
    NSView* glassContentHost = nil;
    NSView* foregroundView = nil;
    std::array<NSGlassEffectView*, 4> slots{};
};

GlassOverlayController::GlassOverlayController(void* nsWindow, void* foregroundView, float widthPt, float heightPt)
    : impl_(std::make_unique<Impl>()) {
    @autoreleasepool {
        NSWindow* win = (__bridge NSWindow*)nsWindow;
        NSView* fg = (__bridge NSView*)foregroundView;
        if (!win || !fg) return;

        const NSRect bounds = NSMakeRect(0, 0, std::max(1.f, widthPt), std::max(1.f, heightPt));
        NSView* root = [[NSView alloc] initWithFrame:bounds];
        root.wantsLayer = YES;
        root.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

        NSView* backdrop = [[NSView alloc] initWithFrame:bounds];
        backdrop.wantsLayer = YES;
        backdrop.layer.opaque = YES;
        backdrop.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:backdrop];

        NSGlassEffectContainerView* container = [[NSGlassEffectContainerView alloc] initWithFrame:bounds];
        container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        container.spacing = 12.0;

        NSView* containerContent = [[NSView alloc] initWithFrame:bounds];
        containerContent.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        container.contentView = containerContent;

        for (size_t i = 0; i < impl_->slots.size(); ++i) {
            NSGlassEffectView* glass = [[NSGlassEffectView alloc] initWithFrame:NSZeroRect];
            glass.hidden = YES;
            glass.style = NSGlassEffectViewStyleRegular;
            glass.cornerRadius = 16.0;
            NSView* inner = [[NSView alloc] initWithFrame:NSZeroRect];
            inner.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            glass.contentView = inner;
            [containerContent addSubview:glass];
            impl_->slots[i] = glass;
        }
        [root addSubview:container];

        fg.frame = bounds;
        fg.wantsLayer = YES;
        fg.layer.opaque = NO;
        fg.layer.backgroundColor = nil;
        fg.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [root addSubview:fg];

        win.contentView = root;

        impl_->window = win;
        impl_->rootView = root;
        impl_->backdropView = backdrop;
        impl_->glassContainer = container;
        impl_->glassContentHost = containerContent;
        impl_->foregroundView = fg;
    }
}

GlassOverlayController::~GlassOverlayController() {
    @autoreleasepool {
        impl_->slots.fill(nil);
        impl_->foregroundView = nil;
        impl_->glassContentHost = nil;
        impl_->glassContainer = nil;
        impl_->backdropView = nil;
        impl_->rootView = nil;
        impl_->window = nil;
    }
}

void GlassOverlayController::applyTheme(const gfx::Palette& palette, bool light) {
    @autoreleasepool {
        if (!impl_->window) return;
        NSColor* bg = toNSColor(palette.bgBase);
        if (impl_->rootView && impl_->rootView.layer) {
            impl_->rootView.layer.backgroundColor = bg.CGColor;
        }
        if (impl_->backdropView && impl_->backdropView.layer) {
            impl_->backdropView.layer.backgroundColor = bg.CGColor;
        }
        if (impl_->foregroundView && impl_->foregroundView.layer) {
            impl_->foregroundView.layer.opaque = NO;
            impl_->foregroundView.layer.backgroundColor = nil;
        }
        (void)light;
    }
}

void GlassOverlayController::setBackdropCGImage(const void* cgImage, double contentsScale, int pxW, int pxH) {
    @autoreleasepool {
        if (!impl_->backdropView || !impl_->backdropView.layer) return;
        CGImageRef img = static_cast<CGImageRef>(const_cast<void*>(cgImage));
        CALayer* layer = impl_->backdropView.layer;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.contentsScale = contentsScale;
        layer.contents = (__bridge id)img;
        const NSSize sz = impl_->backdropView.bounds.size;
        const int pw = std::max(1, static_cast<int>(std::lround(sz.width * contentsScale)));
        const int ph = std::max(1, static_cast<int>(std::lround(sz.height * contentsScale)));
        layer.magnificationFilter = (pxW == pw && pxH == ph) ? kCAFilterNearest : kCAFilterLinear;
        [CATransaction commit];
    }
}

void GlassOverlayController::setBackdropIOSurface(const void* ioSurface, double contentsScale, int pxW, int pxH) {
    @autoreleasepool {
        if (!impl_->backdropView || !impl_->backdropView.layer) return;
        IOSurfaceRef surf = static_cast<IOSurfaceRef>(const_cast<void*>(ioSurface));
        CALayer* layer = impl_->backdropView.layer;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        layer.contentsScale = contentsScale;
        layer.contents = (__bridge id)surf;
        const NSSize sz = impl_->backdropView.bounds.size;
        const int pw = std::max(1, static_cast<int>(std::lround(sz.width * contentsScale)));
        const int ph = std::max(1, static_cast<int>(std::lround(sz.height * contentsScale)));
        layer.magnificationFilter = (pxW == pw && pxH == ph) ? kCAFilterNearest : kCAFilterLinear;
        [CATransaction commit];
    }
}

void GlassOverlayController::setSlot(GlassSlot slot, const GlassSlotSpec& spec, float zoom) {
    @autoreleasepool {
        const size_t idx = static_cast<size_t>(slot);
        if (idx >= impl_->slots.size() || !impl_->rootView) return;
        NSGlassEffectView* glass = impl_->slots[idx];
        const CGFloat z = std::max(0.5f, zoom);
        const CGFloat totalH = impl_->rootView.bounds.size.height;
        const bool show = spec.visible && spec.frame.w > 1.f && spec.frame.h > 1.f;
        const CGFloat x = spec.frame.x * z;
        const CGFloat w = std::max<CGFloat>(0.0, spec.frame.w * z);
        const CGFloat h = std::max<CGFloat>(0.0, spec.frame.h * z);
        const CGFloat y = totalH - (spec.frame.y + spec.frame.h) * z;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (show) {
            glass.frame = NSMakeRect(x, y, w, h);
            glass.cornerRadius = spec.cornerRadius * z;
            glass.style = (spec.style == GlassStyle::Clear) ? NSGlassEffectViewStyleClear : NSGlassEffectViewStyleRegular;
            glass.tintColor = (spec.tint.a > 0.001f) ? toNSColor(spec.tint) : nil;
        }
        glass.hidden = !show;
        [CATransaction commit];
    }
}

void GlassOverlayController::setContainerSpacing(float spacingPt) {
    @autoreleasepool {
        if (impl_->glassContainer) impl_->glassContainer.spacing = spacingPt;
    }
}

void showConfirmSheet(void* nsWindow, const std::wstring& title, const std::wstring& body,
                      const std::wstring& okLabel, const std::wstring& cancelLabel,
                      bool destructive, std::function<void(bool accepted)> done) {
    @autoreleasepool {
        NSWindow* win = (__bridge NSWindow*)nsWindow;
        if (!win) {
            if (done) Dispatcher::post([fn = std::move(done)] { fn(false); });
            return;
        }
        NSAlert* alert = [[NSAlert alloc] init];
        alert.alertStyle = destructive ? NSAlertStyleCritical : NSAlertStyleInformational;
        const std::string tUtf8 = st::toUtf8(title);
        const std::string bUtf8 = st::toUtf8(body);
        const std::string okUtf8 = st::toUtf8(okLabel);
        const std::string cancelUtf8 = st::toUtf8(cancelLabel);
        alert.messageText = [NSString stringWithUTF8String:tUtf8.c_str()] ?: @"";
        if (!bUtf8.empty()) {
            alert.informativeText = [NSString stringWithUTF8String:bUtf8.c_str()] ?: @"";
        }
        NSButton* okBtn = [alert addButtonWithTitle:[NSString stringWithUTF8String:okUtf8.c_str()] ?: @"OK"];
        NSButton* cancelBtn = [alert addButtonWithTitle:[NSString stringWithUTF8String:cancelUtf8.c_str()] ?: @"Cancel"];
        if (destructive) {
            okBtn.hasDestructiveAction = YES;
            okBtn.keyEquivalent = @"";
            cancelBtn.keyEquivalent = @"\r";
        } else {
            okBtn.keyEquivalent = @"\r";
            cancelBtn.keyEquivalent = @"\033";
        }
        auto cb = std::make_shared<std::function<void(bool)>>(std::move(done));
        [alert beginSheetModalForWindow:win
                      completionHandler:^(NSModalResponse resp) {
                          const bool ok = (resp == NSAlertFirstButtonReturn);
                          if (cb && *cb) {
                              Dispatcher::post([cb, ok] {
                                  if (*cb) (*cb)(ok);
                              });
                          }
                      }];
    }
}

} // namespace st::ui::mac
