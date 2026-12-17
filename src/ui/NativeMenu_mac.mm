#include "ui/NativeMenu.h"

// Native macOS context popup menu using AppKit NSMenu.

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "gfx/Icons.h"
#include "gfx/Theme.h"
#include "ui/Window.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <string>
#include <vector>

@interface STPopupMenuTarget : NSObject
@property(nonatomic, assign) int pickedId;
@property(nonatomic, assign) int pickedActionIndex;
- (void)menuItemPicked:(NSMenuItem*)sender;
@end

@implementation STPopupMenuTarget
- (void)menuItemPicked:(NSMenuItem*)sender {
    if ([sender.representedObject isKindOfClass:[NSNumber class]]) {
        self.pickedId = [(NSNumber*)sender.representedObject intValue];
    }
    self.pickedActionIndex = static_cast<int>(sender.tag);
}
@end

namespace st::ui::nativemenu {

namespace {

bool applyAccel(NSMenuItem* mi, const std::string& accel) {
    if (accel.empty()) return false;
    NSEventModifierFlags mask = 0;
    size_t pos = 0;
    while (pos < accel.size() && accel[pos] == '<') {
        const size_t close = accel.find('>', pos + 1);
        if (close == std::string::npos) break;
        const std::string mod = accel.substr(pos + 1, close - pos - 1);
        if (mod == "Control" || mod == "Primary" || mod == "Meta") mask |= NSEventModifierFlagCommand;
        else if (mod == "Shift") mask |= NSEventModifierFlagShift;
        else if (mod == "Alt" || mod == "Option") mask |= NSEventModifierFlagOption;
        pos = close + 1;
    }
    const std::string key = accel.substr(pos);
    if (!key.empty()) {
        NSString* nsKey = [NSString stringWithUTF8String:key.c_str()].lowercaseString;
        if (nsKey && nsKey.length == 1) {
            mi.keyEquivalent = nsKey;
            mi.keyEquivalentModifierMask = mask;
            return true;
        }
    }
    return false;
}

bool applyHintAsShortcut(NSMenuItem* mi, const std::wstring& hint) {
    if (hint.empty()) return false;
    std::string utf8 = toUtf8(hint);
    NSEventModifierFlags mask = 0;
    // Parse "Ctrl+L", "Shift+Ctrl+Q", "⌘L", "⌥⌘K", etc.
    for (;;) {
        if (utf8.rfind("Ctrl+", 0) == 0) {
            mask |= NSEventModifierFlagCommand;
            utf8.erase(0, 5);
        } else if (utf8.rfind("Shift+", 0) == 0) {
            mask |= NSEventModifierFlagShift;
            utf8.erase(0, 6);
        } else if (utf8.rfind("Alt+", 0) == 0 || utf8.rfind("Opt+", 0) == 0) {
            mask |= NSEventModifierFlagOption;
            utf8.erase(0, 4);
        } else if (utf8.rfind("\xE2\x87\xA7", 0) == 0) { // ⇧
            mask |= NSEventModifierFlagShift;
            utf8.erase(0, 3);
        } else if (utf8.rfind("\xE2\x8C\xA5", 0) == 0) { // ⌥
            mask |= NSEventModifierFlagOption;
            utf8.erase(0, 3);
        } else if (utf8.rfind("\xE2\x8C\x98", 0) == 0) { // ⌘
            mask |= NSEventModifierFlagCommand;
            utf8.erase(0, 3);
        } else {
            break;
        }
    }
    if (mask != 0 && utf8.size() == 1 && static_cast<unsigned char>(utf8[0]) < 128) {
        NSString* key = [NSString stringWithUTF8String:utf8.c_str()].lowercaseString;
        if (key.length == 1) {
            mi.keyEquivalent = key;
            mi.keyEquivalentModifierMask = mask;
            return true;
        }
    }
    return false;
}

NSImage* renderMenuIcon(const std::string& name, const gfx::Color& tint, bool isTemplate, float backingScale) {
    if (name.empty()) return nil;
    constexpr int kDip = 16;
    const float sc = std::max(1.f, backingScale);
    const int px = static_cast<int>(std::lround(kDip * sc));
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    const CGBitmapInfo info = static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
                              static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedFirst);
    CGContextRef cg = CGBitmapContextCreate(nullptr, static_cast<size_t>(px), static_cast<size_t>(px),
                                            8, static_cast<size_t>(px) * 4, cs, info);
    CGColorSpaceRelease(cs);
    if (!cg) return nil;
    CGContextTranslateCTM(cg, 0, px);
    CGContextScaleCTM(cg, sc, -sc);
    gfx::Icons::draw(cg, name, {0.f, 0.f, static_cast<float>(kDip), static_cast<float>(kDip)},
                     isTemplate ? gfx::Color{0, 0, 0, 1} : tint, sc);
    CGImageRef cgImg = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    if (!cgImg) return nil;
    NSImage* img = [[NSImage alloc] initWithCGImage:cgImg size:NSMakeSize(kDip, kDip)];
    CGImageRelease(cgImg);
    [img setTemplate:(isTemplate ? YES : NO)];
    return img;
}

void populateMenu(NSMenu* menu, const std::vector<Item>& items, STPopupMenuTarget* target,
                  std::vector<std::function<void()>>& actions, float backingScale) {
    const auto& col = gfx::colors();
    for (const Item& item : items) {
        if (item.id <= 0 && !item.action && item.submenu.empty() && item.label.empty()) {
            [menu addItem:[NSMenuItem separatorItem]];
            continue;
        }
        const std::string utf8 = toUtf8(item.label);
        NSString* title = [NSString stringWithUTF8String:utf8.c_str()] ?: @"";
        NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title action:@selector(menuItemPicked:) keyEquivalent:@""];
        mi.target = target;
        mi.enabled = item.enabled ? YES : NO;
        if (item.id > 0) mi.representedObject = @(item.id);
        if (item.action) {
            actions.push_back(item.action);
            mi.tag = static_cast<NSInteger>(actions.size());
        } else {
            mi.tag = 0;
        }
        if (item.checkable || item.radio || item.checked) {
            mi.state = item.checked ? NSControlStateValueOn : NSControlStateValueOff;
        }
        const bool shortcutApplied = applyAccel(mi, item.accel) || applyHintAsShortcut(mi, item.shortcutHint);
        if (!shortcutApplied && !item.shortcutHint.empty()) {
            const std::string hintUtf8 = toUtf8(item.shortcutHint);
            NSString* hintStr = [NSString stringWithUTF8String:hintUtf8.c_str()] ?: @"";
            if (hintStr.length > 0) {
                NSMutableAttributedString* attr = [[NSMutableAttributedString alloc] init];
                NSColor* baseCol = item.destructive
                    ? [NSColor colorWithSRGBRed:col.error.r green:col.error.g blue:col.error.b alpha:1.0]
                    : [NSColor labelColor];
                [attr appendAttributedString:[[NSAttributedString alloc]
                    initWithString:title
                        attributes:@{NSForegroundColorAttributeName : baseCol}]];
                [attr appendAttributedString:[[NSAttributedString alloc]
                    initWithString:[NSString stringWithFormat:@"  ·  %@", hintStr]
                        attributes:@{NSForegroundColorAttributeName : [NSColor secondaryLabelColor]}]];
                mi.attributedTitle = attr;
            }
        } else if (item.destructive) {
            NSColor* errCol = [NSColor colorWithSRGBRed:col.error.r green:col.error.g blue:col.error.b alpha:1.0];
            mi.attributedTitle = [[NSAttributedString alloc]
                initWithString:title
                    attributes:@{NSForegroundColorAttributeName : errCol}];
        }
        if (!item.icon.empty()) {
            mi.image = renderMenuIcon(item.icon, col.error, !item.destructive, backingScale);
        }
        if (!item.tooltip.empty()) {
            const std::string tipUtf8 = toUtf8(item.tooltip);
            mi.toolTip = [NSString stringWithUTF8String:tipUtf8.c_str()];
        }
        if (!item.submenu.empty()) {
            NSMenu* sub = [[NSMenu alloc] initWithTitle:title];
            sub.autoenablesItems = NO;
            populateMenu(sub, item.submenu, target, actions, backingScale);
            mi.submenu = sub;
            mi.action = nil;
        }
        [menu addItem:mi];
    }
}

} // namespace

void popup(Window* window, gfx::Point anchor, const std::vector<Item>& items, std::function<void(int id)> chosen) {
    NSWindow* nsWin = window ? (__bridge NSWindow*)window->nativeWindow() : nil;
    NSView* view = nsWin ? nsWin.contentView : nil;
    if (!view) {
        if (chosen) Dispatcher::post([fn = std::move(chosen)] { fn(0); });
        return;
    }
    const float z = window->zoom();
    const float backing = window->dpiScale();
    const NSPoint pt = NSMakePoint(std::round(anchor.x * z), std::round(anchor.y * z));
    std::vector<Item> copy = items;

    Dispatcher::post([view, pt, backing, items = std::move(copy), chosen = std::move(chosen)]() mutable {
        int picked = 0;
        int pickedActionIdx = 0;
        std::vector<std::function<void()>> actions;
        @autoreleasepool {
            NSMenu* menu = [[NSMenu alloc] initWithTitle:@""];
            menu.autoenablesItems = NO;
            STPopupMenuTarget* target = [[STPopupMenuTarget alloc] init];
            populateMenu(menu, items, target, actions, backing);
            const NSPoint viewPt = view.isFlipped
                ? pt
                : NSMakePoint(pt.x, view.bounds.size.height - pt.y);
            [menu popUpMenuPositioningItem:nil atLocation:viewPt inView:view];
            picked = target.pickedId;
            pickedActionIdx = target.pickedActionIndex;
        }
        try {
            if (chosen) chosen(picked);
            if (pickedActionIdx > 0 && static_cast<size_t>(pickedActionIdx - 1) < actions.size()) {
                if (actions[static_cast<size_t>(pickedActionIdx - 1)]) {
                    actions[static_cast<size_t>(pickedActionIdx - 1)]();
                }
            }
        } catch (const std::exception& e) {
            ST_LOG_ERROR("ui", "menu handler failed: {}", e.what());
        }
    });
}

} // namespace st::ui::nativemenu
