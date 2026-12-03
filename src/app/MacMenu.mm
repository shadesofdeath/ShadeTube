// The macOS menu bar (see MacMenu.h). (About lives in Settings, as on the other platforms.) "Quit ShadeTube" (⌘Q) takes the app's own way out (AppContext::quitApp: the
// settings, the queue and the window placement saved), as the tray's and the title bar's quit do; "Settings…" (⌘,)
// opens the Settings page. Hide / Hide Others / Show All, Minimize, Zoom and Bring All to Front are AppKit's.
#include "app/MacMenu.h"

#include "app/AppContext.h"
#include "app/Commands.h"
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Utf.h"
#include "ui/Window.h"

#import <AppKit/AppKit.h>

@interface STMenuTarget : NSObject
@end

@implementation STMenuTarget
- (void)quit:(id)sender {
    st::Dispatcher::post([] {
        if (const auto& quit = st::app::ctx().quitApp) quit();
    });
}
- (void)settings:(id)sender {
    st::Dispatcher::post([] {
        if (auto* w = st::app::ctx().window) w->show();
        st::app::commands::run("settings");
    });
}
@end

namespace st::app::mac {

namespace {
NSString* ns(const std::wstring& s) { return [NSString stringWithUTF8String:toUtf8(s).c_str()] ?: @""; }
STMenuTarget* g_target = nil;
} // namespace

void installMenu() {
    g_target = [STMenuTarget new];
    NSMenu* bar = [[NSMenu alloc] initWithTitle:@""];

    NSMenuItem* appItem = [[NSMenuItem alloc] initWithTitle:@"ShadeTube" action:nil keyEquivalent:@""];
    NSMenu* app = [[NSMenu alloc] initWithTitle:@"ShadeTube"];
    auto item = [&](NSMenu* menu, NSString* title, SEL action, NSString* key, id target) {
        NSMenuItem* it = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
        it.target = target;
        [menu addItem:it];
        return it;
    };
    item(app, [ns(tr(L"Ayarlar")) stringByAppendingString:@"…"], @selector(settings:), @",", g_target);
    [app addItem:[NSMenuItem separatorItem]];
    item(app, ns(tr(L"ShadeTube'u gizle")), @selector(hide:), @"h", NSApp);
    item(app, ns(tr(L"Diğerlerini gizle")), @selector(hideOtherApplications:), @"h", NSApp).keyEquivalentModifierMask =
        NSEventModifierFlagCommand | NSEventModifierFlagOption;
    item(app, ns(tr(L"Tümünü göster")), @selector(unhideAllApplications:), @"", NSApp);
    [app addItem:[NSMenuItem separatorItem]];
    item(app, ns(tr(L"ShadeTube'dan çık")), @selector(quit:), @"q", g_target);   // "Quit", as macOS names it (not "Çıkış": "Exit")
    appItem.submenu = app;
    [bar addItem:appItem];

    NSMenuItem* windowItem = [[NSMenuItem alloc] initWithTitle:ns(tr(L"Pencere")) action:nil keyEquivalent:@""];
    NSMenu* window = [[NSMenu alloc] initWithTitle:ns(tr(L"Pencere"))];
    item(window, ns(tr(L"Küçült")), @selector(performMiniaturize:), @"m", nil);
    item(window, ns(tr(L"Yakınlaştır")), @selector(performZoom:), @"", nil);
    [window addItem:[NSMenuItem separatorItem]];
    item(window, ns(tr(L"Tümünü öne getir")), @selector(arrangeInFront:), @"", NSApp);
    windowItem.submenu = window;
    [bar addItem:windowItem];

    NSApp.mainMenu = bar;
    NSApp.windowsMenu = window;
}

} // namespace st::app::mac
