#include "ui/Window.h"

// Native macOS Window backed by AppKit (NSWindow + flipped NSView + NSTextInputClient + NSDraggingDestination)
// and CoreGraphics ping-pong 32bpp premultiplied BGRA frame buffers presented to CALayer with CADisplayLink pacing.

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Bitmap.h"
#include "gfx/Icons.h"
#include "gfx/ImageCache.h"
#include "gfx/Theme.h"
#include "ui/Acrylic.h"
#include "ui/Anim.h"
#include "ui/Layout.h"
#include "ui/Micro.h"

#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace st::ui {

namespace {

constexpr uintptr_t kMkShift = 0x0004, kMkControl = 0x0008;
constexpr double kPxPerNotch = 60.0;

double threadCpuMs() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
}

bool frameStatsOn() {
    static const bool on = std::getenv("SHADETUBE_FRAME_STATS") != nullptr;
    return on;
}

bool shown(const Widget* w) {
    for (; w; w = w->parent())
        if (!w->visible()) return false;
    return true;
}

std::wstring& classNameStorage() {
    static std::wstring name = L"ShadeTube.Window";
    return name;
}

std::vector<Window*>& allWindows() {
    static std::vector<Window*> list;
    return list;
}

NSEventModifierFlags g_mods = 0;
unsigned g_buttons = 0;

NSEventModifierFlags normalizeMods(NSEventModifierFlags m) {
    if (m & NSEventModifierFlagCommand) m |= NSEventModifierFlagControl;
    return m;
}

uintptr_t keysFor(NSEventModifierFlags m) {
    uintptr_t k = 0;
    if (m & NSEventModifierFlagShift) k |= kMkShift;
    if (m & NSEventModifierFlagControl) k |= kMkControl;
    return k;
}

MouseButton buttonFor(NSInteger buttonNumber, bool rightButton = false) {
    if (rightButton || buttonNumber == 1) return MouseButton::Right;
    if (buttonNumber == 2) return MouseButton::Middle;
    if (buttonNumber == 3) return MouseButton::Back;
    if (buttonNumber == 4) return MouseButton::Forward;
    return MouseButton::Left;
}

unsigned bitForButton(NSInteger buttonNumber) {
    return 1u << static_cast<unsigned>(std::clamp<NSInteger>(buttonNumber, 0, 31));
}

wchar_t translateKeyCode(unsigned short keyCode, UInt32 modifierKeyState) {
    TISInputSourceRef src = TISCopyCurrentKeyboardLayoutInputSource();
    if (!src) return 0;
    CFDataRef layoutData = static_cast<CFDataRef>(TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData));
    const UCKeyboardLayout* layout = layoutData ? reinterpret_cast<const UCKeyboardLayout*>(CFDataGetBytePtr(layoutData)) : nullptr;
    wchar_t out = 0;
    if (layout) {
        UInt32 deadKeyState = 0;
        UniChar chars[8]{};
        UniCharCount actualLen = 0;
        const OSStatus st = UCKeyTranslate(layout, keyCode, kUCKeyActionDown, modifierKeyState,
                                           LMGetKbdType(), kUCKeyTranslateNoDeadKeysBit,
                                           &deadKeyState, 8, &actualLen, chars);
        if (st == noErr && actualLen > 0) {
            out = static_cast<wchar_t>(chars[0]);
        }
    }
    CFRelease(src);
    return out;
}

UINT vkFor(NSEvent* event) {
    const unsigned short kc = event.keyCode;
    switch (kc) {
    case kVK_Delete: return VK_BACK;
    case kVK_ForwardDelete: return VK_DELETE;
    case kVK_Tab: return VK_TAB;
    case kVK_Return:
    case kVK_ANSI_KeypadEnter: return VK_RETURN;
    case kVK_Escape: return VK_ESCAPE;
    case kVK_Space: return VK_SPACE;
    case kVK_PageUp: return VK_PRIOR;
    case kVK_PageDown: return VK_NEXT;
    case kVK_End: return VK_END;
    case kVK_Home: return VK_HOME;
    case kVK_LeftArrow: return VK_LEFT;
    case kVK_UpArrow: return VK_UP;
    case kVK_RightArrow: return VK_RIGHT;
    case kVK_DownArrow: return VK_DOWN;
    case kVK_Help: return VK_INSERT;
    case kVK_Shift:
    case kVK_RightShift: return VK_SHIFT;
    case kVK_Control:
    case kVK_RightControl:
    case kVK_Command:
    case kVK_RightCommand: return VK_CONTROL;
    case kVK_Option:
    case kVK_RightOption: return VK_MENU;
    case kVK_CapsLock: return VK_CAPITAL;
    case kVK_F1: return VK_F1;
    case kVK_F2: return VK_F2;
    case kVK_F3: return VK_F3;
    case kVK_F4: return VK_F4;
    case kVK_F5: return VK_F5;
    case kVK_F6: return VK_F6;
    case kVK_F7: return VK_F7;
    case kVK_F8: return VK_F8;
    case kVK_F9: return VK_F9;
    case kVK_F10: return VK_F10;
    case kVK_F11: return VK_F11;
    case kVK_F12: return VK_F12;
    case kVK_F13: return VK_F13;
    case kVK_F14: return VK_F14;
    case kVK_F15: return VK_F15;
    case kVK_F16: return VK_F16;
    case kVK_F17: return VK_F17;
    case kVK_F18: return VK_F18;
    case kVK_F19: return VK_F19;
    case kVK_F20: return VK_F20;
    case kVK_ANSI_Keypad0: return VK_NUMPAD0;
    case kVK_ANSI_Keypad1: return VK_NUMPAD1;
    case kVK_ANSI_Keypad2: return VK_NUMPAD2;
    case kVK_ANSI_Keypad3: return VK_NUMPAD3;
    case kVK_ANSI_Keypad4: return VK_NUMPAD4;
    case kVK_ANSI_Keypad5: return VK_NUMPAD5;
    case kVK_ANSI_Keypad6: return VK_NUMPAD6;
    case kVK_ANSI_Keypad7: return VK_NUMPAD7;
    case kVK_ANSI_Keypad8: return VK_NUMPAD8;
    case kVK_ANSI_Keypad9: return VK_NUMPAD9;
    case kVK_ANSI_KeypadMultiply: return VK_MULTIPLY;
    case kVK_ANSI_KeypadPlus: return VK_ADD;
    case kVK_ANSI_KeypadMinus: return VK_SUBTRACT;
    case kVK_ANSI_KeypadDecimal: return VK_DECIMAL;
    case kVK_ANSI_KeypadDivide: return VK_DIVIDE;
    case kVK_ANSI_Minus: return VK_OEM_MINUS;
    case kVK_ANSI_Equal: return VK_OEM_PLUS;
    case kVK_ANSI_LeftBracket: return VK_OEM_4;
    case kVK_ANSI_RightBracket: return VK_OEM_6;
    case kVK_ANSI_Semicolon: return VK_OEM_1;
    case kVK_ANSI_Quote: return VK_OEM_7;
    case kVK_ANSI_Grave: return VK_OEM_3;
    case kVK_ANSI_Backslash: return VK_OEM_5;
    case kVK_ANSI_Comma: return VK_OEM_COMMA;
    case kVK_ANSI_Period: return VK_OEM_PERIOD;
    case kVK_ANSI_Slash: return VK_OEM_2;
    case kVK_ISO_Section: return VK_OEM_102;
    default: break;
    }
    const wchar_t ch = translateKeyCode(kc, 0);
    if (ch >= L'a' && ch <= L'z') return static_cast<UINT>(ch - L'a' + L'A');
    if ((ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) return static_cast<UINT>(ch);
    switch (kc) {
    case kVK_ANSI_A: return 'A'; case kVK_ANSI_B: return 'B'; case kVK_ANSI_C: return 'C'; case kVK_ANSI_D: return 'D';
    case kVK_ANSI_E: return 'E'; case kVK_ANSI_F: return 'F'; case kVK_ANSI_G: return 'G'; case kVK_ANSI_H: return 'H';
    case kVK_ANSI_I: return 'I'; case kVK_ANSI_J: return 'J'; case kVK_ANSI_K: return 'K'; case kVK_ANSI_L: return 'L';
    case kVK_ANSI_M: return 'M'; case kVK_ANSI_N: return 'N'; case kVK_ANSI_O: return 'O'; case kVK_ANSI_P: return 'P';
    case kVK_ANSI_Q: return 'Q'; case kVK_ANSI_R: return 'R'; case kVK_ANSI_S: return 'S'; case kVK_ANSI_T: return 'T';
    case kVK_ANSI_U: return 'U'; case kVK_ANSI_V: return 'V'; case kVK_ANSI_W: return 'W'; case kVK_ANSI_X: return 'X';
    case kVK_ANSI_Y: return 'Y'; case kVK_ANSI_Z: return 'Z';
    case kVK_ANSI_0: return '0'; case kVK_ANSI_1: return '1'; case kVK_ANSI_2: return '2'; case kVK_ANSI_3: return '3';
    case kVK_ANSI_4: return '4'; case kVK_ANSI_5: return '5'; case kVK_ANSI_6: return '6'; case kVK_ANSI_7: return '7';
    case kVK_ANSI_8: return '8'; case kVK_ANSI_9: return '9';
    default: return 0;
    }
}

NSCursor* cursorFor(LPCWSTR id) {
    switch (reinterpret_cast<uintptr_t>(id)) {
    case 32513: return [NSCursor IBeamCursor];
    case 32515: return [NSCursor crosshairCursor];
    case 32644: return [NSCursor resizeLeftRightCursor];
    case 32645: return [NSCursor resizeUpDownCursor];
    case 32646: return [NSCursor closedHandCursor];
    case 32648: return [NSCursor operationNotAllowedCursor];
    case 32649: return [NSCursor pointingHandCursor];
    default: return [NSCursor arrowCursor];
    }
}

struct FrameBuffer {
    struct Slot {
        IOSurfaceRef surface = nullptr;
        int w = 0, h = 0, stride = 0;

        Slot() = default;
        ~Slot() { reset(); }
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
        Slot(Slot&& o) noexcept : surface(o.surface), w(o.w), h(o.h), stride(o.stride) {
            o.surface = nullptr;
            o.w = o.h = o.stride = 0;
        }
        Slot& operator=(Slot&& o) noexcept {
            if (this != &o) {
                reset();
                surface = o.surface;
                w = o.w;
                h = o.h;
                stride = o.stride;
                o.surface = nullptr;
                o.w = o.h = o.stride = 0;
            }
            return *this;
        }
        void reset() {
            if (surface) {
                CFRelease(surface);
                surface = nullptr;
            }
            w = h = stride = 0;
        }
    };

    static CGColorSpaceRef srgbSpace() {
        static CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        return cs;
    }

    static IOSurfaceRef createSurface(int nw, int nh, int& outStride) {
        size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, static_cast<size_t>(nw) * 4);
        if (bpr == 0 || bpr == static_cast<size_t>(-1)) {
            bpr = (static_cast<size_t>(nw) * 4 + 63u) & ~size_t(63u);
        }
        constexpr uint32_t kBgRa = (uint32_t('B') << 24) | (uint32_t('G') << 16) | (uint32_t('R') << 8) | uint32_t('A');
        NSDictionary* props = @{
            (__bridge NSString*)kIOSurfaceWidth : @(nw),
            (__bridge NSString*)kIOSurfaceHeight : @(nh),
            (__bridge NSString*)kIOSurfaceBytesPerElement : @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow : @(bpr),
            (__bridge NSString*)kIOSurfacePixelFormat : @(kBgRa),
        };
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surf) return nullptr;
        static CFPropertyListRef csPlist = CGColorSpaceCopyPropertyList(srgbSpace());
        if (csPlist) IOSurfaceSetValue(surf, kIOSurfaceColorSpace, csPlist);
        outStride = static_cast<int>(IOSurfaceGetBytesPerRow(surf));
        return surf;
    }

    std::array<Slot, 4> pool{};
    int current = -1;
    int w = 0, h = 0, stride = 0;

    bool valid() const {
        return w > 0 && h > 0 && current >= 0 && current < static_cast<int>(pool.size()) &&
               pool[static_cast<size_t>(current)].surface != nullptr;
    }
    IOSurfaceRef currentSurface() const { return valid() ? pool[static_cast<size_t>(current)].surface : nullptr; }
    size_t byteCount() const { return static_cast<size_t>(stride) * static_cast<size_t>(h); }

    int pickWritableSlotIndex(int nw, int nh, int avoidIdx) {
        for (int pass = 0; pass < 3; ++pass) {
            for (int i = 0; i < static_cast<int>(pool.size()); ++i) {
                if (i == avoidIdx) continue;
                auto& s = pool[static_cast<size_t>(i)];
                if (pass == 0) {
                    if (s.surface && s.w == nw && s.h == nh && !IOSurfaceIsInUse(s.surface)) return i;
                } else if (pass == 1) {
                    if (!s.surface || !IOSurfaceIsInUse(s.surface)) {
                        if (!s.surface || s.w != nw || s.h != nh) {
                            s.reset();
                            int ns = 0;
                            s.surface = createSurface(nw, nh, ns);
                            if (!s.surface) return -1;
                            s.w = nw;
                            s.h = nh;
                            s.stride = ns;
                        }
                        return i;
                    }
                } else {
                    if (s.w != nw || s.h != nh || !s.surface) {
                        s.reset();
                        int ns = 0;
                        s.surface = createSurface(nw, nh, ns);
                        if (!s.surface) return -1;
                        s.w = nw;
                        s.h = nh;
                        s.stride = ns;
                    }
                    return i;
                }
            }
        }
        return -1;
    }

    static void copySurfaceBytes(IOSurfaceRef src, int srcW, int srcH, int srcStride, IOSurfaceRef dst, int dstStride) {
        if (!src || !dst) return;
        if (IOSurfaceLock(src, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return;
        if (IOSurfaceLock(dst, 0, nullptr) != kIOReturnSuccess) {
            IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, nullptr);
            return;
        }
        const auto* sp = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(src));
        auto* dp = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(dst));
        if (sp && dp) {
            if (srcStride == dstStride) {
                std::memcpy(dp, sp, static_cast<size_t>(srcStride) * static_cast<size_t>(srcH));
            } else {
                const size_t rowBytes = static_cast<size_t>(srcW) * 4;
                for (int y = 0; y < srcH; ++y) {
                    std::memcpy(dp + static_cast<size_t>(y) * dstStride,
                                sp + static_cast<size_t>(y) * srcStride, rowBytes);
                }
            }
        }
        IOSurfaceUnlock(dst, 0, nullptr);
        IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, nullptr);
    }

    void alloc(int nw, int nh) {
        nw = std::max(1, nw);
        nh = std::max(1, nh);
        const int next = pickWritableSlotIndex(nw, nh, current);
        if (next < 0) return;
        current = next;
        w = nw;
        h = nh;
        stride = pool[static_cast<size_t>(current)].stride;
    }

    void ensureWritable(bool preserveContents) {
        if (!valid()) return;
        IOSurfaceRef prev = currentSurface();
        const int prevStride = stride;
        const int next = pickWritableSlotIndex(w, h, current);
        if (next < 0) return;
        if (preserveContents && prev) {
            copySurfaceBytes(prev, w, h, prevStride, pool[static_cast<size_t>(next)].surface,
                             pool[static_cast<size_t>(next)].stride);
        }
        current = next;
        stride = pool[static_cast<size_t>(current)].stride;
    }

    void ensureWritableIfInUse() {
        if (!valid()) return;
        if (IOSurfaceIsInUse(currentSurface())) ensureWritable(true);
    }

    void copyFrom(const FrameBuffer& src) {
        if (!src.valid()) return;
        alloc(src.w, src.h);
        if (!valid()) return;
        copySurfaceBytes(src.currentSurface(), src.w, src.h, src.stride, currentSurface(), stride);
    }

    bool copyPixels(std::vector<uint8_t>& out, int& outStride) const {
        IOSurfaceRef surf = currentSurface();
        if (!surf) return false;
        if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return false;
        const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surf));
        const size_t bytes = byteCount();
        out.resize(bytes);
        if (base && bytes > 0) std::memcpy(out.data(), base, bytes);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        outStride = stride;
        return base != nullptr;
    }

    void clear() {
        for (auto& s : pool) s.reset();
        current = -1;
        w = h = stride = 0;
    }
};

struct LockedContext {
    IOSurfaceRef surf = nullptr;
    CGContextRef cg = nullptr;
    LockedContext() = default;
    explicit LockedContext(FrameBuffer& fb) {
        surf = fb.currentSurface();
        if (!surf) return;
        if (IOSurfaceLock(surf, 0, nullptr) != kIOReturnSuccess) {
            surf = nullptr;
            return;
        }
        void* base = IOSurfaceGetBaseAddress(surf);
        const CGBitmapInfo info =
            static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
        cg = base ? CGBitmapContextCreate(base, static_cast<size_t>(fb.w), static_cast<size_t>(fb.h), 8,
                                          static_cast<size_t>(fb.stride), FrameBuffer::srgbSpace(), info)
                  : nullptr;
        if (!cg) {
            IOSurfaceUnlock(surf, 0, nullptr);
            surf = nullptr;
            return;
        }
        CGContextTranslateCTM(cg, 0, fb.h);
        CGContextScaleCTM(cg, 1.0, -1.0);
    }
    ~LockedContext() { finish(); }
    LockedContext(const LockedContext&) = delete;
    LockedContext& operator=(const LockedContext&) = delete;
    void finish() {
        if (cg) {
            CGContextFlush(cg);
            CGContextRelease(cg);
            cg = nullptr;
        }
        if (surf) {
            IOSurfaceUnlock(surf, 0, nullptr);
            surf = nullptr;
        }
    }
};

} // namespace

} // namespace st::ui

@interface STMacWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) st::ui::Window* owner;
@end

@interface STMacContentView : NSView <NSTextInputClient, NSDraggingDestination>
@property(nonatomic, assign) st::ui::Window* owner;
- (void)onDisplayLink:(CADisplayLink*)link;
@end

namespace st::ui {

struct Window::Mac {
    NSWindow* window = nil;
    STMacContentView* view = nil;
    STMacWindowDelegate* delegate = nil;
    CADisplayLink* displayLink = nil;
    std::unique_ptr<mac::GlassOverlayController> glass;
    FrameBuffer image;
    FrameBuffer spare;
    FrameBuffer backdropImage;
    mutable std::vector<uint8_t> backdropSnapshot;
    mutable int backdropSnapshotW = 0, backdropSnapshotH = 0, backdropSnapshotStride = 0;
    mutable bool backdropSnapshotValid = false;
    bool lastFull = true;
    std::vector<Rect> lastAreas;
    bool partialWanted = false;
    bool backdropAnimating = false;
    bool foregroundAnimating = false;
    bool fgPresented = true;
    bool destroyed = false;
    bool firstShow = true;
    bool pointerInside = false;
    double px = 0, py = 0;
    bool captured = false;
    uint64_t holdTimerId = 0;
    bool hoverPending = false;
    std::set<UINT> keysDown;
    bool preediting = false;
    std::wstring markedText;
    LPCWSTR cursorId = IDC_ARROW;
    double linkTargetMs = 0;
    NSTimer* dragMenuTimer = nil;
    double paintCpu = 0;

    struct Stats {
        double since = 0, lastAt = 0;
        std::vector<double> cpu, paint;
        int partial = 0, clips = 0;
        int bdCount = 0, fgCount = 0;
        double bdAlloc = 0, bdClear = 0, bdPaint = 0, bdFlush = 0, bdGlassSet = 0, fgTotal = 0, presentMs = 0;
    } stats;
};

struct WindowMacAccess {
    static double surfaceScale(const Window& w) {
        if (w.mac_ && w.mac_->window) {
            const CGFloat s = w.mac_->window.backingScaleFactor;
            if (s > 0.0) return static_cast<double>(s);
        }
        if (NSScreen* main = [NSScreen mainScreen]) {
            const CGFloat s = main.backingScaleFactor;
            if (s > 0.0) return static_cast<double>(s);
        }
        return 1.0;
    }

    static void updateCursor(Window& w) {
        if (!w.mac_) return;
        Widget* t = w.capture_ ? w.capture_ : w.hover_;
        LPCWSTR cid = t ? t->cursor() : IDC_ARROW;
        w.mac_->cursorId = cid;
        [cursorFor(cid) set];
    }

    static void present(Window& w) {
        auto& m = *w.mac_;
        IOSurfaceRef surf = m.image.currentSurface();
        if (!m.view || !surf) return;
        const double ss = surfaceScale(w);
        CALayer* layer = m.view.layer;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (w.nativeGlass()) {
            layer.opaque = NO;
            layer.backgroundColor = nil;
        }
        layer.contentsScale = ss;
        layer.contents = (__bridge id)surf;
        const int pw = std::max(1, static_cast<int>(std::lround(m.view.bounds.size.width * ss)));
        const int ph = std::max(1, static_cast<int>(std::lround(m.view.bounds.size.height * ss)));
        layer.magnificationFilter = (m.image.w == pw && m.image.h == ph) ? kCAFilterNearest : kCAFilterLinear;
        [CATransaction commit];
    }

    static void drawNow(Window& w, bool forceFull) {
        auto& m = *w.mac_;
        if (!m.view) return;
        const NSSize sz = m.view.bounds.size;
        if (sz.width <= 0 || sz.height <= 0) return;
        const double ss = surfaceScale(w);
        const int pw = std::max(1, static_cast<int>(std::lround(sz.width * ss)));
        const int ph = std::max(1, static_cast<int>(std::lround(sz.height * ss)));
        const bool stale = !m.image.valid() || m.image.w != pw || m.image.h != ph;
        const double now = frame::realNow();
        if (forceFull) {
            w.dirty_ = true;
            w.dirtyBackdrop_ = true;
            w.dirtyForeground_ = true;
        }
        const bool full = forceFull || stale || w.dirty_ || w.animating_ || w.layoutDirty_ || now >= w.wakeAt_;
        const bool wantFgPartial = !forceFull && !stale && !w.dirtyForeground_ && !m.foregroundAnimating &&
                                   !w.layoutDirty_ && now < w.wakeAt_ && now >= w.areaWakeAt_;
        if (stale || ((full || now >= w.areaWakeAt_) && now >= w.retryAt_)) {
            const double t0 = threadCpuMs();
            m.partialWanted = wantFgPartial;
            m.fgPresented = false;
            w.paintNow();
            const double cpu = threadCpuMs() - t0;
            m.paintCpu = cpu;
            const double tp0 = frameStatsOn() ? threadCpuMs() : 0.0;
            if (m.fgPresented) present(w);
            if (frameStatsOn()) m.stats.presentMs += (m.fgPresented ? (threadCpuMs() - tp0) : 0.0);
            if (w.onFramePainted) w.onFramePainted(cpu);
            if (frameStatsOn()) noteStats(w, cpu);
        }
        syncDisplayLink(w);
    }

    static void noteStats(Window& w, double cpu) {
        auto& s = w.mac_->stats;
        const double now = frame::realNow();
        if (!s.cpu.empty() && now - s.lastAt > 1000) logStats(w);
        if (s.cpu.empty()) s.since = now;
        s.cpu.push_back(cpu);
        s.paint.push_back(w.mac_->paintCpu);
        s.lastAt = now;
        if (now - s.since >= 5000) logStats(w);
    }

    static void logStats(Window& w) {
        auto& m = *w.mac_;
        auto& s = m.stats;
        if (s.cpu.empty()) return;
        std::vector<double> c = s.cpu;
        std::sort(c.begin(), c.end());
        double sum = 0;
        for (double v : c) sum += v;
        const double n = static_cast<double>(c.size());
        ST_LOG_INFO("ui", "frames \"{}\": {} in {:.1f} s ({} partial, {} clips), mean {:.2f} p95 {:.2f} max {:.2f} ms, {}x{} px | bd={} (alloc {:.2f} clear {:.2f} paint {:.2f} flush {:.2f} glass {:.2f}) fg={} ({:.2f}) present {:.2f}",
                    m.window && m.window.title.UTF8String ? m.window.title.UTF8String : "",
                    c.size(), (s.lastAt - s.since) / 1000.0, s.partial, s.clips,
                    sum / n, c[std::min(c.size() - 1, c.size() * 95 / 100)], c.back(), m.image.w, m.image.h,
                    s.bdCount, s.bdAlloc / n, s.bdClear / n, s.bdPaint / n, s.bdFlush / n, s.bdGlassSet / n,
                    s.fgCount, s.fgTotal / n, s.presentMs / n);
        s = Window::Mac::Stats{};
    }

    static void syncDisplayLink(Window& w) {
        auto& m = *w.mac_;
        if (!m.displayLink) return;
        const double now = frame::realNow();
        const double soon = w.period_ * 1.5;
        const bool wakeSoon = (w.wakeAt_ - now <= soon) || (w.areaWakeAt_ - now <= soon);
        const bool wantLink = w.isShown() && !w.cloaked_ && (w.animating_ || w.dirty_ || wakeSoon);
        m.displayLink.paused = wantLink ? NO : YES;
    }

    static void onDisplayLink(Window& w, CADisplayLink* link) {
        auto& m = *w.mac_;
        if (link.duration > 0.002 && link.duration < 0.060) {
            w.period_ = link.duration * 1000.0;
            frame::setRefreshMs(w.period_);
        }
        const double leadMs = std::clamp((link.targetTimestamp - CACurrentMediaTime()) * 1000.0, 0.0, 60.0);
        m.linkTargetMs = frame::realNow() + leadMs;
        if (w.needsFrame()) {
            drawNow(w, false);
        } else {
            syncDisplayLink(w);
        }
        m.linkTargetMs = 0;
    }

    static void schedulePumpTimer();

    static void beforeWaiting() {
        const std::vector<Window*> windows = allWindows();
        for (Window* w : windows) {
            if (std::find(allWindows().begin(), allWindows().end(), w) == allWindows().end()) continue;
            if (w->needsFrame()) {
                w->render();
            } else if (w->mac_) {
                syncDisplayLink(*w);
            }
        }
        schedulePumpTimer();
    }

    static void ensurePump() {
        static bool installed = false;
        if (installed) return;
        installed = true;
        CFRunLoopObserverRef obs = CFRunLoopObserverCreateWithHandler(
            kCFAllocatorDefault, kCFRunLoopBeforeWaiting, true, 0,
            ^(CFRunLoopObserverRef, CFRunLoopActivity) {
                beforeWaiting();
            });
        CFRunLoopAddObserver(CFRunLoopGetMain(), obs, kCFRunLoopCommonModes);
        CFRelease(obs);
    }

    // ---- Input dispatch ----

    static Point eventPoint(Window& w, NSEvent* event) {
        auto& m = *w.mac_;
        if (!m.view) return {};
        const NSPoint pt = [m.view convertPoint:event.locationInWindow fromView:nil];
        m.px = pt.x;
        m.py = pt.y;
        return {static_cast<float>(pt.x / w.zoom_), static_cast<float>(pt.y / w.zoom_)};
    }

    static void pointerMoved(Window& w, uintptr_t keys) {
        auto& m = *w.mac_;
        const Point p{static_cast<float>(m.px / w.zoom_), static_cast<float>(m.py / w.zoom_)};
        w.setOccluded(false);
        w.simulatedHover_ = false;
        if (w.hold_.owned()) return;
        if (w.hold_.pending() && !w.hold_.move(p)) {
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        if (w.capture_) {
            w.capture_->onMouseMove(w.makeEvent(w.capture_, p, MouseButton::Left, keys));
            Widget* hit = w.hitTest(p);
            if (w.capture_) w.capture_->hovered_ = (hit == w.capture_);
        } else {
            Widget* hit = w.hitTest(p);
            w.updateHover(hit);
            if (w.hover_) w.hover_->onMouseMove(w.makeEvent(w.hover_, p, MouseButton::Left, keys));
        }
    }

    static void mouseDown(Window& w, NSEvent* event, MouseButton b) {
        auto& m = *w.mac_;
        g_mods = normalizeMods(event.modifierFlags);
        g_buttons |= bitForButton(event.buttonNumber);
        const Point p = eventPoint(w, event);
        m.pointerInside = true;
        w.setOccluded(false);
        const bool dbl = (event.clickCount >= 2 && (event.clickCount % 2) == 0);

        if (w.options_.customChrome && !w.fullscreen_ && m.window && !w.capture_) {
            Widget* hit = w.hitTest(p);
            if (hit && hit->isDragRegion) {
                if (b == MouseButton::Left) {
                    if (dbl) {
                        if (w.onDragRegionDoubleClick) w.onDragRegionDoubleClick();
                        else if (w.options_.resizable) w.toggleMaximize();
                    } else {
                        [m.window performWindowDragWithEvent:event];
                    }
                    return;
                }
                if (b == MouseButton::Right) {
                    if (w.onDragRegionMenu) w.onDragRegionMenu(p);
                    return;
                }
            }
        }

        if (m.window && m.view && m.window.firstResponder != m.view) {
            [m.window makeFirstResponder:m.view];
        }

        if (w.hold_.owned()) return;
        if (w.hold_.pending()) {
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        const uintptr_t keys = keysFor(g_mods);
        Widget* hit = w.hitTest(p);
        w.updateHover(hit);
        w.tipWidget_ = nullptr;
        w.focusVisible_ = false;
        w.navStart_ = hit;
        w.lost_ = {};
        if (w.focus_ && hit != w.focus_) w.setFocus(nullptr);
        bool handled = false;
        for (Widget* t = hit; t && !handled; t = t->parent_) {
            if (!t->enabled_) continue;
            MouseEvent e = w.makeEvent(t, p, b, keys);
            e.clicks = dbl && (b == MouseButton::Left || b == MouseButton::Right || b == MouseButton::Middle) ? 2 : 1;
            w.pressing_ = t;
            const bool took = t->onMouseDown(e);
            const bool gone = !w.pressing_;
            w.pressing_ = nullptr;
            if (gone) {
                handled = true;
                break;
            }
            if (took) {
                handled = true;
                w.capture_ = t;
                t->pressed_ = true;
                m.captured = true;
                if (t->focusable && t->window() == &w) w.setFocus(t);
            }
        }
        if (!handled && (b == MouseButton::Back || b == MouseButton::Forward) && w.onNavButton) w.onNavButton(b);
        if (b == MouseButton::Left && !dbl && w.onHold && w.capture_ && !(keys & (kMkControl | kMkShift)) &&
            !(g_mods & NSEventModifierFlagOption)) {
            w.hold_.delayMs = w.holdDelayMs;
            w.hold_.slop = w.holdSlop;
            w.hold_.press(p, frame::realNow());
            w.holdWidget_ = w.capture_;
            w.startHoldTimer(w.holdDelayMs);
        }
        w.invalidate();
        updateCursor(w);
    }

    static void mouseUp(Window& w, NSEvent* event, MouseButton b) {
        auto& m = *w.mac_;
        g_mods = normalizeMods(event.modifierFlags);
        g_buttons &= ~bitForButton(event.buttonNumber);
        const Point p = eventPoint(w, event);
        if (w.hold_.owned()) {
            if (b != MouseButton::Left) return;
            const bool ended = w.hold_.taken();
            w.hold_.release();
            w.releasePressed();
            m.captured = false;
            w.updateHover(w.hitTest(p));
            if (ended && w.onHoldEnd) {
                const auto fn = w.onHoldEnd;
                fn();
            }
            w.invalidate();
            updateCursor(w);
            return;
        }
        if (w.hold_.pending()) {
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
        }
        if (Widget* t = w.capture_) {
            w.capture_ = nullptr;
            t->pressed_ = false;
            m.captured = false;
            t->onMouseUp(w.makeEvent(t, p, b, keysFor(g_mods)));
            w.updateHover(w.hitTest(p));
        }
        w.invalidate();
        updateCursor(w);
    }

    static void captureLost(Window& w) {
        auto& m = *w.mac_;
        m.captured = false;
        if (w.hold_.state() != HoldGesture::State::Idle) {
            const bool ended = w.hold_.taken(), owned = w.hold_.owned();
            w.hold_.cancel();
            w.holdWidget_ = nullptr;
            w.stopHoldTimer();
            if (Widget* t = owned ? w.capture_ : nullptr) {
                w.capture_ = nullptr;
                t->pressed_ = false;
                t->onMouseUp(w.makeEvent(t, {-1e6f, -1e6f}, MouseButton::Left, 0));
            }
            if (ended && w.onHoldEnd) {
                const auto fn = w.onHoldEnd;
                fn();
            }
        }
        if (w.capture_) {
            w.capture_->pressed_ = false;
            w.capture_ = nullptr;
            w.invalidate();
        }
    }

    static void scrollWheel(Window& w, NSEvent* event) {
        g_mods = normalizeMods(event.modifierFlags);
        double dx = 0, dy = 0;
        if (event.hasPreciseScrollingDeltas) {
            dx = event.scrollingDeltaX / kPxPerNotch;
            dy = event.scrollingDeltaY / kPxPerNotch;
        } else {
            dy = event.scrollingDeltaY != 0.0 ? event.scrollingDeltaY / 3.0 : event.deltaY;
            dx = event.scrollingDeltaX != 0.0 ? event.scrollingDeltaX / 3.0 : event.deltaX;
        }
        if (dx == 0.0 && dy == 0.0) return;
        const float wy = static_cast<float>(dy);
        const float wx = static_cast<float>(-dx);
        if (wy != 0.f && (g_mods & NSEventModifierFlagControl) && w.onCtrlWheel && w.onCtrlWheel(wy)) return;
        const Point p = eventPoint(w, event);
        wheel(w, p, wy, wx, keysFor(g_mods));
    }

    static void wheel(Window& w, Point p, float wy, float wx, uintptr_t keys) {
        for (Widget* t = w.hitTest(p); t; t = t->parent_) {
            if (t->enabled_ && t->onWheel(wy, wx, w.makeEvent(t, p, MouseButton::Middle, keys))) {
                t->invalidate();
                return;
            }
        }
        w.invalidate();
    }

    static void typeChar(Window& w, uint32_t ch) {
        Widget* f = w.inScope(w.focus_) && shown(w.focus_) ? w.focus_ : nullptr;
        if (!f) return;
        if (ch >= 32 || ch == 8 || ch == 13 || ch == 27 || ch == 1 || ch == 3 || ch == 22 || ch == 24 || ch == 26) {
            f->onChar(static_cast<wchar_t>(ch));
            w.invalidate();
        }
    }

    static bool keyDown(Window& w, NSEvent* event) {
        auto& m = *w.mac_;
        g_mods = normalizeMods(event.modifierFlags);
        if ((event.modifierFlags & NSEventModifierFlagCommand) && NSApp.mainMenu &&
            [NSApp.mainMenu performKeyEquivalent:event]) {
            return true;
        }
        KeyEvent e;
        e.vk = vkFor(event);
        e.ctrl = (g_mods & NSEventModifierFlagControl) != 0;
        e.shift = (g_mods & NSEventModifierFlagShift) != 0;
        e.alt = (g_mods & NSEventModifierFlagOption) != 0;
        e.repeat = event.ARepeat != NO;
        if (!e.ctrl && !e.alt && event.characters && event.characters.length > 0) {
            const uint32_t uc = [event.characters characterAtIndex:0];
            if (uc >= 32 && uc != 127 && !(uc >= 0xF700 && uc <= 0xF8FF)) e.ch = uc;
        }
        w.setOccluded(false);
        if (e.vk == VK_ESCAPE && w.hold_.taken()) {
            w.endHold();
            return true;
        }
        if (m.preediting) return false;
        const bool activationKey = e.vk == VK_RETURN || e.vk == VK_SPACE;
        bool handled = false;
        if (e.repeat && activationKey && e.vk == w.consumedVk_) {
            handled = true;
        } else if (e.vk) {
            try {
                handled = w.dispatchKey(e);
            } catch (const std::exception& ex) {
                ST_LOG_ERROR("ui", "key handler failed: {}", ex.what());
                handled = true;
            }
            if (activationKey && !e.repeat) w.consumedVk_ = handled ? e.vk : 0;
        }
        w.invalidate();
        if (handled) return true;
        uint32_t ctl = 0;
        if (e.vk == VK_BACK) ctl = e.ctrl ? 127 : 8;
        else if (e.vk == VK_RETURN) ctl = 13;
        else if (e.vk == VK_ESCAPE) ctl = 27;
        else if (e.ctrl && !e.alt && e.vk >= 'A' && e.vk <= 'Z') ctl = e.vk - 'A' + 1;
        if (ctl) {
            try {
                typeChar(w, ctl);
            } catch (const std::exception& ex) {
                ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
            }
            return true;
        }
        if (e.vk == VK_TAB) return true;
        return false;
    }

    static void keyUp(Window& w, NSEvent* event) {
        auto& m = *w.mac_;
        g_mods = normalizeMods(event.modifierFlags);
        const UINT vk = vkFor(event);
        m.keysDown.erase(vk);
        if (vk == w.consumedVk_) w.consumedVk_ = 0;
    }

    static void flagsChanged(Window& w, NSEvent* event) {
        g_mods = normalizeMods(event.modifierFlags);
        (void)w;
    }

    static std::vector<std::wstring> dropPaths(id<NSDraggingInfo> info) {
        std::vector<std::wstring> out;
        NSPasteboard* pb = [info draggingPasteboard];
        NSArray<NSURL*>* urls = [pb readObjectsForClasses:@[[NSURL class]]
                                                  options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
        for (NSURL* u in urls) {
            if (u.path && u.path.UTF8String) out.push_back(toWide(u.path.UTF8String));
        }
        return out;
    }

    static void windowDidResize(Window& w) {
        w.resized();
        w.invalidate();
        drawNow(w, true);
    }

    static void windowDidChangeBackingProperties(Window& w) {
        st::gfx::Icons::clear();
        w.resized();
        w.invalidate();
        drawNow(w, true);
    }

    static void windowDidBecomeKey(Window& w) {
        w.active_ = true;
        w.setOccluded(false);
        w.invalidate();
    }

    static void windowDidResignKey(Window& w) {
        w.active_ = false;
        w.consumedVk_ = 0;
        if (w.mac_) {
            w.mac_->keysDown.clear();
            if (w.mac_->captured) captureLost(w);
        }
        w.invalidate();
    }

    static void windowDidEnterFullScreen(Window& w) {
        w.fullscreen_ = true;
        w.scheduleLayout();
        w.invalidate();
    }

    static void windowDidExitFullScreen(Window& w) {
        w.fullscreen_ = false;
        w.scheduleLayout();
        w.invalidate();
    }

    static void windowDidChangeOcclusionState(Window& w) {
        if (!w.mac_ || !w.mac_->window) return;
        const BOOL visible = (w.mac_->window.occlusionState & NSWindowOcclusionStateVisible) != 0;
        w.setCloaked(!visible);
    }

    static void windowWillClose(Window& w) {
        if (w.mac_) {
            w.mac_->destroyed = true;
            if (w.mac_->displayLink) {
                [w.mac_->displayLink invalidate];
                w.mac_->displayLink = nil;
            }
            w.mac_->view.owner = nil;
        }
        if (w.onDestroyed) w.onDestroyed();
    }

    static LPCWSTR currentCursorId(const Window& w) {
        return w.mac_ ? w.mac_->cursorId : IDC_ARROW;
    }

    static void mouseEntered(Window& w, NSEvent* event) {
        if (!w.mac_) return;
        w.mac_->pointerInside = true;
        if (w.onPointerInside) w.onPointerInside(true);
        eventPoint(w, event);
        pointerMoved(w, keysFor(normalizeMods(event.modifierFlags)));
        updateCursor(w);
    }

    static void mouseExited(Window& w) {
        if (!w.mac_) return;
        w.mac_->pointerInside = false;
        if (!w.capture_ && !w.simulatedHover_) w.updateHover(nullptr);
        if (w.onPointerInside) w.onPointerInside(false);
    }

    static void mouseMoved(Window& w, NSEvent* event) {
        if (!w.mac_) return;
        g_mods = normalizeMods(event.modifierFlags);
        w.mac_->pointerInside = true;
        eventPoint(w, event);
        pointerMoved(w, keysFor(g_mods));
        updateCursor(w);
    }

    static void imeInsertText(Window& w, const std::wstring& text) {
        if (!w.mac_) return;
        w.mac_->preediting = false;
        w.mac_->markedText.clear();
        try {
            for (wchar_t ch : text) typeChar(w, static_cast<uint32_t>(ch));
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "char handler failed: {}", e.what());
        }
    }

    static void imeSetMarkedText(Window& w, std::wstring text) {
        if (!w.mac_) return;
        w.mac_->markedText = std::move(text);
        w.mac_->preediting = !w.mac_->markedText.empty();
        w.placeImeWindows();
    }

    static void imeUnmarkText(Window& w) {
        if (!w.mac_) return;
        w.mac_->preediting = false;
        w.mac_->markedText.clear();
    }

    static NSRange imeMarkedRange(const Window& w) {
        if (!w.mac_ || w.mac_->markedText.empty()) return NSMakeRange(NSNotFound, 0);
        return NSMakeRange(0, w.mac_->markedText.size());
    }

    static BOOL imeHasMarkedText(const Window& w) {
        return w.mac_ && w.mac_->preediting;
    }

    static NSRect imeCaretRect(const Window& w, NSView* view) {
        if (!view || !view.window) return NSZeroRect;
        Widget* f = w.inScope(w.focus_) ? w.focus_ : nullptr;
        Rect r{};
        if (!f || !f->caretRect(r)) return [view.window convertRectToScreen:NSMakeRect(0, 0, 1, 16)];
        const float z = w.zoom();
        const NSRect inView = NSMakeRect(r.x * z, r.y * z, std::max(1.f, r.w * z), std::max(1.f, r.h * z));
        const NSRect inWin = [view convertRect:inView toView:nil];
        return [view.window convertRectToScreen:inWin];
    }
};

void WindowMacAccess::schedulePumpTimer() {
    static CFRunLoopTimerRef g_timer = nullptr;
    double wake = 1e300;
    for (Window* w : allWindows()) {
        if (!w->needsFrame()) wake = std::min(wake, w->nextWakeMs());
    }
    if (g_timer) {
        CFRunLoopTimerInvalidate(g_timer);
        CFRelease(g_timer);
        g_timer = nullptr;
    }
    if (wake >= 1e299) return;
    const double delaySec = std::clamp((wake - frame::realNow()) / 1000.0, 0.001, 60.0);
    g_timer = CFRunLoopTimerCreateWithHandler(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + delaySec, 0.0, 0, 0,
        ^(CFRunLoopTimerRef) {
            WindowMacAccess::beforeWaiting();
        });
    CFRunLoopAddTimer(CFRunLoopGetMain(), g_timer, kCFRunLoopCommonModes);
}

} // namespace st::ui

@implementation STMacWindowDelegate

- (void)windowDidResize:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidResize(*self.owner);
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidChangeBackingProperties(*self.owner);
}

- (void)windowDidBecomeKey:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidBecomeKey(*self.owner);
}

- (void)windowDidResignKey:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidResignKey(*self.owner);
}

- (void)windowWillMiniaturize:(NSNotification*)notification {
    (void)notification;
    if (self.owner && self.owner->onMinimizeChanged) self.owner->onMinimizeChanged(true);
}

- (void)windowDidDeminiaturize:(NSNotification*)notification {
    (void)notification;
    if (!self.owner) return;
    if (self.owner->onMinimizeChanged) self.owner->onMinimizeChanged(false);
    self.owner->invalidate();
}

- (void)windowDidEnterFullScreen:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidEnterFullScreen(*self.owner);
}

- (void)windowDidExitFullScreen:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidExitFullScreen(*self.owner);
}

- (void)windowDidChangeOcclusionState:(NSNotification*)notification {
    (void)notification;
    if (self.owner) st::ui::WindowMacAccess::windowDidChangeOcclusionState(*self.owner);
}

- (BOOL)windowShouldClose:(NSWindow*)sender {
    (void)sender;
    if (!self.owner) return YES;
    if (self.owner->onCloseRequested) {
        self.owner->onCloseRequested();
        return NO;
    }
    return YES;
}

- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    if (!self.owner) return;
    auto* w = self.owner;
    self.owner = nil;
    st::ui::WindowMacAccess::windowWillClose(*w);
}

@end

@implementation STMacContentView

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }

- (void)onDisplayLink:(CADisplayLink*)link {
    if (self.owner) st::ui::WindowMacAccess::onDisplayLink(*self.owner, link);
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea* area in [self.trackingAreas copy]) {
        [self removeTrackingArea:area];
    }
    const NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved |
                                       NSTrackingActiveAlways | NSTrackingInVisibleRect;
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil]];
}

- (void)resetCursorRects {
    [self discardCursorRects];
    if (self.owner) {
        [self addCursorRect:self.bounds cursor:st::ui::cursorFor(st::ui::WindowMacAccess::currentCursorId(*self.owner))];
    }
}

- (void)mouseEntered:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseEntered(*self.owner, event);
}

- (void)mouseExited:(NSEvent*)event {
    (void)event;
    if (self.owner) st::ui::WindowMacAccess::mouseExited(*self.owner);
}

- (void)mouseMoved:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseMoved(*self.owner, event);
}

- (void)mouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)rightMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }
- (void)otherMouseDragged:(NSEvent*)event { [self mouseMoved:event]; }

- (void)mouseDown:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseDown(*self.owner, event, st::ui::MouseButton::Left);
}

- (void)mouseUp:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseUp(*self.owner, event, st::ui::MouseButton::Left);
}

- (void)rightMouseDown:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseDown(*self.owner, event, st::ui::MouseButton::Right);
}

- (void)rightMouseUp:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseUp(*self.owner, event, st::ui::MouseButton::Right);
}

- (void)otherMouseDown:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseDown(*self.owner, event, st::ui::buttonFor(event.buttonNumber));
}

- (void)otherMouseUp:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::mouseUp(*self.owner, event, st::ui::buttonFor(event.buttonNumber));
}

- (void)scrollWheel:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::scrollWheel(*self.owner, event);
}

- (void)magnifyWithEvent:(NSEvent*)event {
    if (self.owner && self.owner->onCtrlWheel && event.magnification != 0.0) {
        self.owner->onCtrlWheel(static_cast<float>(event.magnification * 4.0));
    }
}

- (void)keyDown:(NSEvent*)event {
    if (!self.owner) return;
    if (st::ui::WindowMacAccess::keyDown(*self.owner, event)) return;
    [self interpretKeyEvents:@[event]];
}

- (void)keyUp:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::keyUp(*self.owner, event);
}

- (void)flagsChanged:(NSEvent*)event {
    if (self.owner) st::ui::WindowMacAccess::flagsChanged(*self.owner, event);
}

- (void)doCommandBySelector:(SEL)selector {
    (void)selector;
}

// ---- NSTextInputClient ----

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
    (void)replacementRange;
    if (!self.owner) return;
    NSString* str = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString*)string string] : (NSString*)string;
    const std::wstring wtext = (str && str.UTF8String) ? st::toWide(str.UTF8String) : std::wstring();
    if (!wtext.empty()) st::ui::WindowMacAccess::imeInsertText(*self.owner, wtext);
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange {
    (void)selectedRange;
    (void)replacementRange;
    if (!self.owner) return;
    NSString* str = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString*)string string] : (NSString*)string;
    const std::wstring wtext = (str && str.UTF8String) ? st::toWide(str.UTF8String) : std::wstring();
    st::ui::WindowMacAccess::imeSetMarkedText(*self.owner, wtext);
}

- (void)unmarkText {
    if (self.owner) st::ui::WindowMacAccess::imeUnmarkText(*self.owner);
}

- (NSRange)selectedRange { return NSMakeRange(NSNotFound, 0); }

- (NSRange)markedRange {
    return self.owner ? st::ui::WindowMacAccess::imeMarkedRange(*self.owner) : NSMakeRange(NSNotFound, 0);
}

- (BOOL)hasMarkedText {
    return self.owner ? st::ui::WindowMacAccess::imeHasMarkedText(*self.owner) : NO;
}

- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    (void)range;
    if (actualRange) *actualRange = NSMakeRange(NSNotFound, 0);
    return nil;
}

- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText { return @[]; }

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    (void)range;
    if (actualRange) *actualRange = NSMakeRange(0, 0);
    return self.owner ? st::ui::WindowMacAccess::imeCaretRect(*self.owner, self) : NSZeroRect;
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    (void)point;
    return 0;
}

// ---- NSDraggingDestination ----

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    return [self draggingUpdated:sender];
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    if (!self.owner || !self.owner->onFilesDropped) return NSDragOperationNone;
    const NSPoint pt = [self convertPoint:sender.draggingLocation fromView:nil];
    const st::ui::Point pos{static_cast<float>(pt.x / self.owner->zoom()), static_cast<float>(pt.y / self.owner->zoom())};
    if (self.owner->onFilesDragOver) {
        self.owner->onFilesDragOver(st::ui::WindowMacAccess::dropPaths(sender), pos, true);
    }
    self.owner->invalidate();
    return NSDragOperationCopy;
}

- (void)draggingExited:(id<NSDraggingInfo>)sender {
    (void)sender;
    if (!self.owner) return;
    if (self.owner->onFilesDragOver) self.owner->onFilesDragOver({}, {}, false);
    self.owner->invalidate();
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    if (!self.owner || !self.owner->onFilesDropped) return NO;
    const auto paths = st::ui::WindowMacAccess::dropPaths(sender);
    if (paths.empty()) {
        if (self.owner->onFilesDragOver) self.owner->onFilesDragOver({}, {}, false);
        return NO;
    }
    const NSPoint pt = [self convertPoint:sender.draggingLocation fromView:nil];
    const st::ui::Point pos{static_cast<float>(pt.x / self.owner->zoom()), static_cast<float>(pt.y / self.owner->zoom())};
    try {
        self.owner->onFilesDropped(paths, pos);
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "drop handler failed: {}", e.what());
    }
    if (self.owner->onFilesDragOver) self.owner->onFilesDragOver({}, {}, false);
    self.owner->invalidate();
    return YES;
}

@end

namespace st::ui {

void Window::setClassName(std::wstring name) {
    if (!name.empty()) classNameStorage() = std::move(name);
}

const std::wstring& Window::className() { return classNameStorage(); }

const std::vector<Window*>& Window::all() { return allWindows(); }

void* Window::nativeWindow() const { return mac_ ? (__bridge void*)mac_->window : nullptr; }

Window::Window(const WindowOptions& options) : mac_(std::make_unique<Mac>()), options_(options) {
    zoom_ = std::clamp(options.zoom, 0.5f, 3.f);
    themeCorners_ = options.themeCorners;
    tipMaterial_ = std::make_unique<Acrylic>();
    allWindows().push_back(this);

    @autoreleasepool {
        int w = options.width, h = options.height;
        int monW = 0, monH = 0;
        if (NSScreen* screen = [NSScreen mainScreen]) {
            const NSRect vis = screen.visibleFrame;
            monW = static_cast<int>(vis.size.width);
            monH = static_cast<int>(vis.size.height);
        }
        if (monW > 0 && (w > monW * 95 / 100 || h > monH * 95 / 100)) {
            w = std::max(std::min(w, monW * 92 / 100), std::min(options.minWidth, monW));
            h = std::max(std::min(h, monH * 92 / 100), std::min(options.minHeight, monH));
        }

        NSWindowStyleMask mask = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
        if (!options.toolWindow) mask |= NSWindowStyleMaskMiniaturizable;
        if (options.resizable) mask |= NSWindowStyleMaskResizable;
        if (options.customChrome) mask |= NSWindowStyleMaskFullSizeContentView;

        const NSRect rect = NSMakeRect(0, 0, w, h);
        NSWindow* win = [[NSWindow alloc] initWithContentRect:rect styleMask:mask backing:NSBackingStoreBuffered defer:NO];
        const std::string titleUtf8 = toUtf8(options.title);
        win.title = [NSString stringWithUTF8String:titleUtf8.c_str()] ?: @"ShadeTube";
        win.releasedWhenClosed = NO;

        if (options.resizable) {
            int minW = static_cast<int>(options.minWidth * zoom_), minH = static_cast<int>(options.minHeight * zoom_);
            if (monW > 0) {
                minW = std::min(minW, std::max(options.minWidth, monW));
                minH = std::min(minH, std::max(options.minHeight, monH));
            }
            win.minSize = NSMakeSize(minW, minH);
        } else {
            win.minSize = NSMakeSize(w, h);
            win.maxSize = NSMakeSize(w, h);
        }
        if (options.topmost) win.level = NSFloatingWindowLevel;

        if (options.customChrome) {
            win.titlebarAppearsTransparent = YES;
            win.titleVisibility = NSWindowTitleHidden;
            if (!options.toolWindow) {
                NSToolbar* toolbar = [[NSToolbar alloc] initWithIdentifier:@"st.titlebar"];
                win.toolbar = toolbar;
                win.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
                for (NSWindowButton b : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
                    [[win standardWindowButton:b] setHidden:NO];
                }
                macTrafficLights_ = true;
            } else {
                for (NSWindowButton b : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton}) {
                    [[win standardWindowButton:b] setHidden:YES];
                }
            }
        }

        STMacContentView* view = [[STMacContentView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        view.owner = this;
        view.wantsLayer = YES;
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [view registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
        win.contentView = view;

        if (options.customChrome && !options.toolWindow) {
            nativeGlass_ = true;
            mac_->glass = std::make_unique<mac::GlassOverlayController>(
                (__bridge void*)win, (__bridge void*)view, static_cast<float>(w), static_cast<float>(h));
        }

        if (options.x == CW_USEDEFAULT || options.y == CW_USEDEFAULT) {
            [win center];
        } else {
            [win setFrameTopLeftPoint:NSMakePoint(options.x, options.y)];
        }

        STMacWindowDelegate* del = [[STMacWindowDelegate alloc] init];
        del.owner = this;
        win.delegate = del;

        CADisplayLink* link = [view displayLinkWithTarget:view selector:@selector(onDisplayLink:)];
        link.paused = YES;
        [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];

        mac_->window = win;
        mac_->view = view;
        mac_->delegate = del;
        mac_->displayLink = link;

        applyTheme();
        if (options.backdrop) setBackdrop(true);
        scale_ = static_cast<float>(WindowMacAccess::surfaceScale(*this)) * zoom_;
        widthDip_ = w / zoom_;
        heightDip_ = h / zoom_;
        noteChange(clientRect());
        scheduleLayout();
        WindowMacAccess::ensurePump();
    }
}

Window::~Window() {
    if (frameStatsOn() && mac_) WindowMacAccess::logStats(*this);
    onHoldEnd = nullptr;
    hold_.cancel();
    stopHoldTimer();
    overlays_.clear();
    exiting_.clear();
    root_.reset();
    graveyard_.clear();
    std::erase(allWindows(), this);
    @autoreleasepool {
        if (mac_) {
            if (mac_->displayLink) {
                [mac_->displayLink invalidate];
                mac_->displayLink = nil;
            }
            if (mac_->view) {
                mac_->view.owner = nil;
            }
            if (mac_->delegate) {
                mac_->delegate.owner = nil;
            }
            mac_->glass.reset();
            if (mac_->window && !mac_->destroyed) {
                onDestroyed = nullptr;
                mac_->window.delegate = nil;
                [mac_->window close];
            }
            mac_->window = nil;
            mac_->view = nil;
            mac_->delegate = nil;
        }
    }
}

void Window::setCloaked(bool on) {
    if (on == cloaked_) return;
    cloaked_ = on;
    if (!on) invalidate();
    if (mac_) WindowMacAccess::syncDisplayLink(*this);
}

void Window::setOccluded(bool on) {
    if (on == occluded_) return;
    occluded_ = on;
    if (!on) invalidate();
}

void Window::visibilityChanged() {
    for (Window* w : allWindows()) {
        w->occluded_ = false;
        w->invalidate();
    }
}

bool Window::coveredByOthers() const { return false; }

bool Window::userCanSee() const { return isShown() && !cloaked_ && !occluded_; }

void Window::frameNow() {
    setOccluded(false);
    dirty_ = true;
    WindowMacAccess::drawNow(*this, true);
}

void Window::placeImeWindows() {
    if (!mac_ || !mac_->view || !mac_->window) return;
    [[NSTextInputContext currentInputContext] invalidateCharacterCoordinates];
}

void Window::show(int cmd) {
    if (!mac_ || !mac_->window || mac_->destroyed) return;
    @autoreleasepool {
        NSWindow* win = mac_->window;
        switch (cmd) {
        case SW_HIDE:
            [win orderOut:nil];
            mac_->image.clear();
            mac_->spare.clear();
            mac_->backdropImage.clear();
            mac_->lastFull = true;
            WindowMacAccess::syncDisplayLink(*this);
            return;
        case SW_MINIMIZE:
        case SW_SHOWMINIMIZED:
        case SW_SHOWMINNOACTIVE:
            [win miniaturize:nil];
            return;
        case SW_SHOWMAXIMIZED:
            if (!win.zoomed) [win zoom:nil];
            [win makeKeyAndOrderFront:nil];
            break;
        case SW_RESTORE:
            if (win.miniaturized) [win deminiaturize:nil];
            if (win.zoomed) [win zoom:nil];
            [win makeKeyAndOrderFront:nil];
            break;
        case SW_SHOWNA:
        case SW_SHOWNOACTIVATE:
            [win orderFront:nil];
            break;
        default:
            if (mac_->firstShow && options_.maximized && !win.zoomed) [win zoom:nil];
            [win makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
            break;
        }
        mac_->firstShow = false;
        if (mac_->view) [win makeFirstResponder:mac_->view];
        frameNow();
    }
}

void Window::close() {
    if (!mac_ || !mac_->window || mac_->destroyed) return;
    @autoreleasepool {
        [mac_->window performClose:nil];
    }
}

void Window::applyTheme() {
    if (!mac_ || !mac_->window) return;
    @autoreleasepool {
        const bool light = gfx::Theme::get().isLight();
        mac_->window.appearance = [NSAppearance appearanceNamed:(light ? NSAppearanceNameAqua : NSAppearanceNameDarkAqua)];
        const auto bg = gfx::colors().bgBase;
        NSColor* nsBg = [NSColor colorWithSRGBRed:bg.r green:bg.g blue:bg.b alpha:1.0];
        mac_->window.backgroundColor = nsBg;
        if (mac_->glass) {
            mac_->glass->applyTheme(gfx::colors(), light);
        } else if (mac_->view && mac_->view.layer) {
            mac_->view.layer.backgroundColor = nsBg.CGColor;
        }
    }
    noteChange(clientRect());
    scheduleLayout();
    invalidate();
}

void Window::setGlassSlot(mac::GlassSlot slot, const mac::GlassSlotSpec& spec) {
    if (mac_ && mac_->glass) {
        mac_->glass->setSlot(slot, spec, zoom_);
    }
}

bool Window::backdropPixels(const uint8_t*& pixels, int& width, int& height, int& stride) const {
    if (!mac_ || !mac_->backdropImage.valid()) return false;
    if (!mac_->backdropSnapshotValid) {
        if (!mac_->backdropImage.copyPixels(mac_->backdropSnapshot, mac_->backdropSnapshotStride)) return false;
        mac_->backdropSnapshotW = mac_->backdropImage.w;
        mac_->backdropSnapshotH = mac_->backdropImage.h;
        mac_->backdropSnapshotValid = true;
    }
    pixels = mac_->backdropSnapshot.data();
    width = mac_->backdropSnapshotW;
    height = mac_->backdropSnapshotH;
    stride = mac_->backdropSnapshotStride;
    return true;
}

void Window::applyCorners() {
    if (!themeCorners_) return;
    invalidate();
}

void Window::cornersChanged() {
    for (Window* w : allWindows()) w->applyCorners();
}

Window::BackdropAvailability Window::backdropAvailability() { return BackdropAvailability::Available; }

void Window::setBackdrop(bool on) {
    backdropWanted_ = on;
    updateBackdrop();
}

bool Window::backdropLive() const { return false; }

void Window::updateBackdrop() { backdropOn_ = false; }

bool Window::isShown() const {
    if (!mac_ || !mac_->window || mac_->destroyed) return false;
    return mac_->window.visible == YES && !isMinimized();
}

bool Window::needsFrame() const {
    if (!isShown() || cloaked_) return false;
    const double now = frame::realNow();
    if (now < retryAt_) return false;
    return dirty_ || animating_ || now >= wakeAt_ || now >= areaWakeAt_;
}

double Window::nextWakeMs() const {
    if (!isShown() || cloaked_) return 1e300;
    const double now = frame::realNow();
    if (now < retryAt_) return retryAt_;
    return std::min(wakeAt_, areaWakeAt_);
}

bool Window::isMaximized() const {
    return mac_ && mac_->window && mac_->window.zoomed == YES;
}

bool Window::isMinimized() const {
    return mac_ && mac_->window && mac_->window.miniaturized == YES;
}

void Window::minimize() {
    if (mac_ && mac_->window) [mac_->window miniaturize:nil];
}

void Window::toggleMaximize() {
    if (mac_ && mac_->window) [mac_->window zoom:nil];
}

void Window::setFullscreen(bool on) {
    if (!mac_ || !mac_->window || on == fullscreen_) return;
    const bool isNowFull = (mac_->window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (on != isNowFull) [mac_->window toggleFullScreen:nil];
    fullscreen_ = on;
    ST_LOG_INFO("ui", "window {} full screen", on ? "enters" : "leaves");
    invalidate();
}

float Window::cornerRadius() const {
    if (!mac_ || !mac_->window || fullscreen_ || isMaximized()) return 0.f;
    return (themeCorners_ ? static_cast<float>(gfx::Theme::get().cornerRadius()) : 10.f) / zoom_;
}

double Window::frameTime() {
    const double now = frame::realNow();
    if (mac_ && mac_->linkTargetMs > 0.0) {
        const double period = period_ > 0.0 ? period_ : (1000.0 / 60.0);
        double t = mac_->linkTargetMs;
        if (t < lastFrameAt_ + period * 0.5) t = std::min(lastFrameAt_ + period, t + period);
        return lastFrameAt_ = t;
    }
    return lastFrameAt_ = now;
}

void Window::render() {
    graveyard_.clear();
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    if (!mac_ || !mac_->view || !isShown()) return;
    WindowMacAccess::drawNow(*this, false);
}

void Window::paintNow() {
    graveyard_.clear();
    std::erase_if(exiting_, [](const std::unique_ptr<Widget>& w) {
        auto* layer = dynamic_cast<OverlayLayer*>(w.get());
        return !layer || !layer->exiting();
    });
    try {
        paintFrame();
        if (failedFrames_ > 0) ST_LOG_INFO("ui", "frames drawn again after {} failed", failedFrames_);
        failedFrames_ = 0;
        retryAt_ = 0;
    } catch (const std::exception& e) {
        ++failedFrames_;
        const double delay = std::min(2000.0, 50.0 * static_cast<double>(1 << std::min(failedFrames_ - 1, 6)));
        retryAt_ = frame::realNow() + delay;
        dirty_ = dirtyBackdrop_ = dirtyForeground_ = true;
        if (failedFrames_ <= 3 || failedFrames_ % 50 == 0)
            ST_LOG_ERROR("ui", "frame failed ({} in a row, next try in {:.0f} ms): {}", failedFrames_, delay, e.what());
    }
}

void Window::paintFrame() {
    auto& m = *mac_;
    const bool partialWanted = std::exchange(m.partialWanted, false);
    frame::begin(frameTime());
    const double now = frame::realNow();
    const double dueWake = wakeAt_, dueAreaWake = areaWakeAt_;
    const bool wakeDue = now >= dueWake;
    const std::vector<Rect> dueAreas = wakeAreas_;
    if (wakeDue) wakeAt_ = 1e300;
    if (now >= areaWakeAt_) {
        areaWakeAt_ = 1e300;
        wakeAreas_.clear();
    }
    runLayout();
    const bool preReq = frame::consumeRequest();
    const int pw = std::max(1, static_cast<int>(std::lround(widthDip_ * scale_)));
    const int ph = std::max(1, static_cast<int>(std::lround(heightDip_ * scale_)));

    bool partial = false;
    std::vector<Rect> areas;
    if (partialWanted && !dueAreas.empty() && !dirtyForeground_ && !m.foregroundAnimating && !layoutDirty_ &&
        overlays_.empty() && exiting_.empty() && m.image.valid() && m.spare.valid() && m.image.w == pw &&
        m.image.h == ph && m.spare.w == pw && m.spare.h == ph) {
        for (const Rect& a : dueAreas) {
            const int x0 = std::clamp(static_cast<int>(std::floor((a.x - 2) * scale_)), 0, pw);
            const int y0 = std::clamp(static_cast<int>(std::floor((a.y - 2) * scale_)), 0, ph);
            const int x1 = std::clamp(static_cast<int>(std::ceil((a.right() + 2) * scale_)), 0, pw);
            const int y1 = std::clamp(static_cast<int>(std::ceil((a.bottom() + 2) * scale_)), 0, ph);
            if (x1 > x0 && y1 > y0)
                addDirtyArea(areas, {static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1 - x0),
                                     static_cast<float>(y1 - y0)});
        }
        partial = !areas.empty();
    }

    gfx::ImageCache::get().beginFrame();
    const bool accentAnimating = gfx::Theme::get().tick(frame::now());
    const bool twoPassGlass = nativeGlass_ && static_cast<bool>(onPaintBackdrop);
    const bool staleFg = !m.image.valid() || m.image.w != pw || m.image.h != ph;
    const bool staleBd = twoPassGlass && (!m.backdropImage.valid() || m.backdropImage.w != pw || m.backdropImage.h != ph);
    const bool paintBackdrop = twoPassGlass && (staleBd || dirtyBackdrop_ || m.backdropAnimating || wakeDue);
    const bool paintForeground = !twoPassGlass || partial || staleFg || dirtyForeground_ || m.foregroundAnimating ||
                                 !overlays_.empty() || !exiting_.empty() || accentAnimating || wakeDue;

    struct PassReset {
        GlassRenderPass& p;
        ~PassReset() { p = GlassRenderPass::Composite; }
    } passReset{glassPass_};

    bool bdReq = false;
    if (paintBackdrop) {
        const double tb0 = frameStatsOn() ? threadCpuMs() : 0.0;
        if (staleBd) {
            m.backdropImage.alloc(pw, ph);
        } else {
            m.backdropImage.ensureWritable(false);
        }
        m.backdropSnapshotValid = false;
        const double tb1 = frameStatsOn() ? threadCpuMs() : 0.0;
        LockedContext blc(m.backdropImage);
        if (blc.cg) {
            glassPass_ = GlassRenderPass::Backdrop;
            double tb2 = 0.0, tb3 = 0.0;
            {
                Canvas bc(blc.cg, scale_, {pw / scale_, ph / scale_});
                bc.setTranslucent(false);
                bc.clear(bc.surface());
                tb2 = frameStatsOn() ? threadCpuMs() : 0.0;
                onPaintBackdrop(bc);
                tb3 = frameStatsOn() ? threadCpuMs() : 0.0;
            }
            glassPass_ = GlassRenderPass::Composite;
            blc.finish();
            const double tb4 = frameStatsOn() ? threadCpuMs() : 0.0;
            if (IOSurfaceRef bsurf = m.backdropImage.currentSurface(); bsurf && m.glass) {
                m.glass->setBackdropIOSurface(bsurf, WindowMacAccess::surfaceScale(*this), pw, ph);
            }
            const double tb5 = frameStatsOn() ? threadCpuMs() : 0.0;
            if (frameStatsOn()) {
                ++m.stats.bdCount;
                m.stats.bdAlloc += (tb1 - tb0);
                m.stats.bdClear += (tb2 - tb1);
                m.stats.bdPaint += (tb3 - tb2);
                m.stats.bdFlush += (tb4 - tb3);
                m.stats.bdGlassSet += (tb5 - tb4);
            }
        }
        bdReq = frame::consumeRequest();
        dirtyBackdrop_ = false;
        m.backdropAnimating = bdReq;
    }

    bool fgReq = false;
    if (paintForeground) {
        const double tf0 = frameStatsOn() ? threadCpuMs() : 0.0;
        std::vector<Rect> clips;
        if (partial) {
            if (m.lastFull) {
                if (m.image.valid() && m.image.w == pw && m.image.h == ph) {
                    m.spare.copyFrom(m.image);
                    clips = areas;
                } else {
                    partial = false;
                }
            } else {
                clips = areas;
                for (const Rect& a : m.lastAreas) addDirtyArea(clips, a);
            }
        }

        std::swap(m.image, m.spare);
        if (!m.image.valid() || m.image.w != pw || m.image.h != ph) {
            partial = false;
            m.image.alloc(pw, ph);
        } else if (!partial) {
            m.image.ensureWritable(false);
        } else {
            m.image.ensureWritableIfInUse();
        }
        LockedContext flc(m.image);
        CGContextRef cg = flc.cg;
        if (!cg) {
            m.lastFull = true;
            wakeAt_ = std::min(wakeAt_, dueWake);
            areaWakeAt_ = std::min(areaWakeAt_, dueAreaWake);
            throw std::runtime_error("frame CGContext could not be created");
        }

        if (!partial) clips.assign(1, Rect{0, 0, static_cast<float>(pw), static_cast<float>(ph)});
        for (const Rect& clip : clips) {
            if (partial) {
                CGContextSaveGState(cg);
                CGContextClipToRect(cg, CGRectMake(clip.x, clip.y, clip.w, clip.h));
            }
            {
                Canvas c(cg, scale_, {pw / scale_, ph / scale_});
                c.setTranslucent(false);
                if (partial) c.pushClip({clip.x / scale_, clip.y / scale_, clip.w / scale_, clip.h / scale_});
                glassPass_ = twoPassGlass ? GlassRenderPass::Foreground : GlassRenderPass::Composite;
                c.clear(twoPassGlass ? Color{0, 0, 0, 0} : c.surface());
                paintLayers(c);
                paintFocusRing(c);
                paintTooltip(c);
                glassPass_ = GlassRenderPass::Composite;
                if (partial) c.popClip();
            }
            if (partial) CGContextRestoreGState(cg);
        }
        flc.finish();

        m.fgPresented = true;
        m.lastFull = !partial;
        m.lastAreas = partial ? std::move(areas) : std::vector<Rect>{};
        if (partial) {
            ++m.stats.partial;
            m.stats.clips += static_cast<int>(clips.size());
        }
        fgReq = frame::consumeRequest();
        dirtyForeground_ = false;
        m.foregroundAnimating = fgReq || preReq;
        if (frameStatsOn()) {
            ++m.stats.fgCount;
            m.stats.fgTotal += (threadCpuMs() - tf0);
        }
    }

    animating_ = (twoPassGlass ? (m.backdropAnimating || m.foregroundAnimating) : (fgReq || preReq)) || accentAnimating;
    dirty_ = dirtyBackdrop_ || dirtyForeground_;
    if (layoutDirty_) {
        dirty_ = true;
        dirtyBackdrop_ = true;
        dirtyForeground_ = true;
    }
}

bool Window::renderToPng(const std::wstring& path) {
    const float s = scale();
    const int w = std::max(1, static_cast<int>(std::lround(widthDip_ * s)));
    const int h = std::max(1, static_cast<int>(std::lround(heightDip_ * s)));
    ST_LOG_INFO("ui", "renderToPng {}x{} px", w, h);
    FrameBuffer fb;
    fb.alloc(w, h);
    LockedContext lc(fb);
    if (!lc.cg) return false;

    frame::begin();
    runLayout();
    {
        Canvas c(lc.cg, s, {w / s, h / s});
        c.setTranslucent(false);
        c.clear(c.surface());
        paintLayers(c);
        paintFocusRing(c);
        paintTooltip(c);
    }
    lc.finish();

    gfx::Pixels px;
    px.width = w;
    px.height = h;
    if (!fb.copyPixels(px.bgra, px.stride)) return false;
    const bool ok = gfx::savePng(px, path);
    if (!ok) ST_LOG_ERROR("ui", "renderToPng: PNG write failed");
    return ok;
}

float Window::dpiScale() const {
    return static_cast<float>(WindowMacAccess::surfaceScale(*this));
}

void Window::setZoom(float zoom) {
    zoom = std::clamp(zoom, 0.5f, 3.f);
    if (zoom == zoom_) return;
    zoom_ = zoom;
    gfx::Icons::clear();
    tipWidget_ = nullptr;
    tipText_.clear();
    tip_.shown = false;
    if (mac_ && mac_->window && options_.resizable) {
        mac_->window.minSize = NSMakeSize(options_.minWidth * zoom_, options_.minHeight * zoom_);
    }
    resized();
    invalidate();
}

void Window::simulateKey(const KeyEvent& e) {
    const NSEventModifierFlags saved = g_mods;
    g_mods = (g_mods & ~(NSEventModifierFlagControl | NSEventModifierFlagCommand | NSEventModifierFlagShift |
                         NSEventModifierFlagOption)) |
             (e.ctrl ? NSEventModifierFlagControl : 0) | (e.shift ? NSEventModifierFlagShift : 0) |
             (e.alt ? NSEventModifierFlagOption : 0);
    bool handled = false;
    try {
        handled = dispatchKey(e);
        uint32_t ch = 0;
        if (handled) ch = 0;
        else if (e.vk == VK_BACK) ch = e.ctrl ? 127 : 8;
        else if (e.vk == VK_RETURN) ch = 13;
        else if (e.vk == VK_ESCAPE) ch = 27;
        else if (e.ctrl && !e.alt && e.vk >= 'A' && e.vk <= 'Z') ch = e.vk - 'A' + 1;
        else if (e.ch >= 32 && e.ch != 127 && !e.ctrl && !e.alt) ch = e.ch;
        if (ch) WindowMacAccess::typeChar(*this, ch);
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "key handler failed: {}", ex.what());
    }
    g_mods = saved;
    invalidate();
}

void Window::simulateWheel(Point windowPos, float dy, float dx) {
    try {
        WindowMacAccess::wheel(*this, windowPos, dy, dx, 0);
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "wheel handler failed: {}", ex.what());
    }
}

void Window::simulateText(std::wstring_view text) {
    try {
        for (const wchar_t ch : text) WindowMacAccess::typeChar(*this, static_cast<uint32_t>(ch));
    } catch (const std::exception& ex) {
        ST_LOG_ERROR("ui", "char handler failed: {}", ex.what());
    }
    invalidate();
}

void Window::resizeClient(float widthDip, float heightDip) {
    if (!mac_ || !mac_->window) return;
    const NSSize sz = NSMakeSize(std::max(1.f, std::round(widthDip * zoom_)),
                                 std::max(1.f, std::round(heightDip * zoom_)));
    if (!options_.resizable) {
        mac_->window.minSize = sz;
        mac_->window.maxSize = sz;
    }
    [mac_->window setContentSize:sz];
}

void Window::resized() {
    if (mac_ && mac_->view && mac_->view.bounds.size.width > 0) {
        const double ss = WindowMacAccess::surfaceScale(*this);
        const NSSize sz = mac_->view.bounds.size;
        scale_ = static_cast<float>(ss) * zoom_;
        widthDip_ = static_cast<float>(sz.width) / zoom_;
        heightDip_ = static_cast<float>(sz.height) / zoom_;
    } else {
        scale_ = zoom_;
        widthDip_ = options_.width / zoom_;
        heightDip_ = options_.height / zoom_;
    }
    noteChange(clientRect());
    scheduleLayout();
}

void Window::refreshHover() {
    if (!mac_ || !mac_->pointerInside || mac_->hoverPending) return;
    mac_->hoverPending = true;
    Dispatcher::post([this] {
        if (std::find(allWindows().begin(), allWindows().end(), this) == allWindows().end()) return;
        if (!mac_) return;
        mac_->hoverPending = false;
        if (mac_->pointerInside) {
            WindowMacAccess::pointerMoved(*this, keysFor(g_mods));
            WindowMacAccess::updateCursor(*this);
        }
    });
}

MouseEvent Window::makeEvent(Widget* target, Point windowPos, MouseButton b, uintptr_t keys) const {
    MouseEvent e;
    e.windowPos = windowPos;
    e.pos = target ? target->fromWindow(windowPos) : windowPos;
    e.button = b;
    e.ctrl = (keys & kMkControl) != 0;
    e.shift = (keys & kMkShift) != 0;
    e.alt = (g_mods & NSEventModifierFlagOption) != 0;
    return e;
}

void Window::releaseMouseCapture() {
    if (mac_ && mac_->captured) WindowMacAccess::captureLost(*this);
}

void Window::startHoldTimer(double ms) {
    stopHoldTimer();
    if (!mac_) return;
    mac_->holdTimerId = Dispatcher::postDelayed(
        std::chrono::milliseconds(static_cast<long long>(std::max(1.0, ms))),
        [this] {
            if (std::find(allWindows().begin(), allWindows().end(), this) == allWindows().end()) return;
            if (mac_) mac_->holdTimerId = 0;
            holdTimer();
        });
}

void Window::stopHoldTimer() {
    if (mac_ && mac_->holdTimerId) {
        Dispatcher::cancelDelayed(mac_->holdTimerId);
        mac_->holdTimerId = 0;
    }
}

namespace sys {

bool keyDown(UINT vk) {
    switch (vk) {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL: return (g_mods & NSEventModifierFlagControl) != 0;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT: return (g_mods & NSEventModifierFlagShift) != 0;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU: return (g_mods & NSEventModifierFlagOption) != 0;
    case VK_LWIN:
    case VK_RWIN: return (g_mods & NSEventModifierFlagCommand) != 0;
    case VK_LBUTTON: return (g_buttons & (1u << 0)) != 0;
    case VK_RBUTTON: return (g_buttons & (1u << 1)) != 0;
    case VK_MBUTTON: return (g_buttons & (1u << 2)) != 0;
    case VK_XBUTTON1: return (g_buttons & (1u << 3)) != 0;
    case VK_XBUTTON2: return (g_buttons & (1u << 4)) != 0;
    default: return false;
    }
}

wchar_t keyChar(UINT vk, bool shift) {
    if (!shift && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))) return static_cast<wchar_t>(vk);
    unsigned short kc = 0xFFFF;
    switch (vk) {
    case VK_OEM_MINUS: kc = kVK_ANSI_Minus; break;
    case VK_OEM_PLUS: kc = kVK_ANSI_Equal; break;
    case VK_OEM_4: kc = kVK_ANSI_LeftBracket; break;
    case VK_OEM_6: kc = kVK_ANSI_RightBracket; break;
    case VK_OEM_1: kc = kVK_ANSI_Semicolon; break;
    case VK_OEM_7: kc = kVK_ANSI_Quote; break;
    case VK_OEM_3: kc = kVK_ANSI_Grave; break;
    case VK_OEM_5: kc = kVK_ANSI_Backslash; break;
    case VK_OEM_COMMA: kc = kVK_ANSI_Comma; break;
    case VK_OEM_PERIOD: kc = kVK_ANSI_Period; break;
    case VK_OEM_2: kc = kVK_ANSI_Slash; break;
    case VK_OEM_102: kc = kVK_ISO_Section; break;
    case 'A': kc = kVK_ANSI_A; break; case 'B': kc = kVK_ANSI_B; break; case 'C': kc = kVK_ANSI_C; break;
    case 'D': kc = kVK_ANSI_D; break; case 'E': kc = kVK_ANSI_E; break; case 'F': kc = kVK_ANSI_F; break;
    case 'G': kc = kVK_ANSI_G; break; case 'H': kc = kVK_ANSI_H; break; case 'I': kc = kVK_ANSI_I; break;
    case 'J': kc = kVK_ANSI_J; break; case 'K': kc = kVK_ANSI_K; break; case 'L': kc = kVK_ANSI_L; break;
    case 'M': kc = kVK_ANSI_M; break; case 'N': kc = kVK_ANSI_N; break; case 'O': kc = kVK_ANSI_O; break;
    case 'P': kc = kVK_ANSI_P; break; case 'Q': kc = kVK_ANSI_Q; break; case 'R': kc = kVK_ANSI_R; break;
    case 'S': kc = kVK_ANSI_S; break; case 'T': kc = kVK_ANSI_T; break; case 'U': kc = kVK_ANSI_U; break;
    case 'V': kc = kVK_ANSI_V; break; case 'W': kc = kVK_ANSI_W; break; case 'X': kc = kVK_ANSI_X; break;
    case 'Y': kc = kVK_ANSI_Y; break; case 'Z': kc = kVK_ANSI_Z; break;
    case '0': kc = kVK_ANSI_0; break; case '1': kc = kVK_ANSI_1; break; case '2': kc = kVK_ANSI_2; break;
    case '3': kc = kVK_ANSI_3; break; case '4': kc = kVK_ANSI_4; break; case '5': kc = kVK_ANSI_5; break;
    case '6': kc = kVK_ANSI_6; break; case '7': kc = kVK_ANSI_7; break; case '8': kc = kVK_ANSI_8; break;
    case '9': kc = kVK_ANSI_9; break;
    default: break;
    }
    if (kc == 0xFFFF) return 0;
    const wchar_t ch = translateKeyCode(kc, shift ? (shiftKey >> 8) : 0);
    return ch > L' ' ? ch : 0;
}

} // namespace sys

} // namespace st::ui
