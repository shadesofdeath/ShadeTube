// Tray on macOS (see Tray.h): an NSStatusItem in the menu bar, the ShadeTube mark as a template image (it follows the
// menu bar's light / dark look). A click opens its menu: play / pause, next, previous, private session, show, support,
// quit, the same items as the Linux tray (app/StatusNotifier). balloon() is only logged for now (UserNotifications
// needs a signed bundle).
#include "app/Tray.h"

#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>

#include <atomic>

using st::app::Tray;

@interface STTrayTarget : NSObject <NSMenuDelegate>
@property(nonatomic, assign) Tray* tray;
@property(nonatomic, copy) void (^onCommand)(NSInteger);
@property(nonatomic, copy) void (^onMenuWillOpen)(NSMenu*);
@end

@implementation STTrayTarget
- (void)pick:(NSMenuItem*)item { if (self.onCommand) self.onCommand(item.tag); }
- (void)menuWillOpen:(NSMenu*)menu { if (self.onMenuWillOpen) self.onMenuWillOpen(menu); }
@end

namespace st::app {

namespace {

std::atomic<int> g_shown{0};

// The logo mark as a template image: a disc whose right half is lighter, a ring hole and the center dot.
NSImage* markImage() {
    NSImage* img = [NSImage imageWithSize:NSMakeSize(18, 18) flipped:NO drawingHandler:^BOOL(NSRect) {
        const NSRect disc = NSMakeRect(1.5, 1.5, 15, 15);
        [[NSColor colorWithWhite:0 alpha:1] setFill];
        NSBezierPath* left = [NSBezierPath bezierPath];
        [left appendBezierPathWithArcWithCenter:NSMakePoint(9, 9) radius:7.5 startAngle:90 endAngle:270];
        [left closePath];
        [left fill];
        [[NSColor colorWithWhite:0 alpha:0.45] setFill];
        NSBezierPath* right = [NSBezierPath bezierPath];
        [right appendBezierPathWithArcWithCenter:NSMakePoint(9, 9) radius:7.5 startAngle:270 endAngle:450];
        [right closePath];
        [right fill];
        // The hole through both halves, then the dot.
        [[NSGraphicsContext currentContext] setCompositingOperation:NSCompositingOperationClear];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(9 - 2.4, 9 - 2.4, 4.8, 4.8)] fill];
        [[NSGraphicsContext currentContext] setCompositingOperation:NSCompositingOperationSourceOver];
        [[NSColor colorWithWhite:0 alpha:1] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(9 - 0.9, 9 - 0.9, 1.8, 1.8)] fill];
        (void)disc;
        return YES;
    }];
    [img setTemplate:YES];   // (`template` is a C++ keyword in ObjC++)
    return img;
}

NSString* ns(const std::wstring& s) { return [NSString stringWithUTF8String:toUtf8(s).c_str()] ?: @""; }

} // namespace

bool Tray::shownInDesktop() { return g_shown.load() > 0; }

struct Tray::Impl {
    NSStatusItem* item = nil;
    STTrayTarget* target = nil;
    NSMenu* menu = nil;
};

Tray::Tray(bool) : impl_(std::make_unique<Impl>()), accent_(0xDDFF47) {
    tip_ = L"ShadeTube";
    Impl& d = *impl_;
    d.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
    if (!d.item) {
        ST_LOG_WARN("tray", "no status item: no menu bar icon");
        return;
    }
    d.item.button.image = markImage();
    d.item.button.toolTip = @"ShadeTube";
    d.target = [STTrayTarget new];
    d.target.tray = this;
    d.target.onCommand = ^(NSInteger tag) {
        run([this, tag] {
            if (onCommand) onCommand(static_cast<Command>(tag));
        });
    };
    d.menu = [[NSMenu alloc] initWithTitle:@"ShadeTube"];
    d.menu.autoenablesItems = NO;
    d.menu.delegate = d.target;
    // The items are rebuilt right before the menu opens (menuState: playing, a track, the private session).
    d.target.onMenuWillOpen = ^(NSMenu* m) {
        MenuState s = menuState ? menuState() : MenuState{};
        [m removeAllItems];
        auto add = [&](const std::wstring& title, Command c, bool enabled, NSString* key) {
            NSMenuItem* it = [[NSMenuItem alloc] initWithTitle:ns(title) action:@selector(pick:) keyEquivalent:key ?: @""];
            it.target = impl_->target;
            it.tag = static_cast<NSInteger>(c);
            it.enabled = enabled;
            [m addItem:it];
            return it;
        };
        add(s.playing ? tr(L"Duraklat") : tr(L"Oynat"), Command::TogglePlay, s.hasTrack, nil);
        add(tr(L"Sonraki"), Command::Next, s.hasTrack, nil);
        add(tr(L"Önceki"), Command::Previous, s.hasTrack, nil);
        [m addItem:[NSMenuItem separatorItem]];
        add(tr(L"Gizli oturum"), Command::PrivateSession, true, nil).state = s.privateSession ? NSControlStateValueOn : NSControlStateValueOff;
        [m addItem:[NSMenuItem separatorItem]];
        add(tr(L"ShadeTube'u göster"), Command::Show, true, nil);
        add(tr(L"ShadeTube'a destek ol"), Command::Support, true, nil);
        [m addItem:[NSMenuItem separatorItem]];
        add(tr(L"Çıkış"), Command::Quit, true, @"q");
    };
    d.item.menu = d.menu;
    added_ = true;
    ++g_shown;
}

Tray::~Tray() {
    Impl& d = *impl_;
    if (d.item) [[NSStatusBar systemStatusBar] removeStatusItem:d.item];
    d.item = nil;
    if (added_) --g_shown;
}

void Tray::run(const std::function<void()>& fn) const {
    try {
        fn();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("tray", "command threw: {}", e.what());
    } catch (...) {
        ST_LOG_ERROR("tray", "command threw");
    }
}

void Tray::setTooltip(const std::wstring& tip) {
    if (tip == tip_) return;
    tip_ = tip;
    if (impl_->item) impl_->item.button.toolTip = ns(tip);
}

void Tray::balloon(const std::wstring& title, const std::wstring&, bool) {
    ST_LOG_INFO("tray", "notification not shown (macOS): {}", toUtf8(title));
}

void Tray::setDarkMenus(bool) {}   // the system draws the menu
void Tray::setAccent(uint32_t rgb) { accent_ = rgb; }   // a template image follows the menu bar, not the accent

} // namespace st::app
