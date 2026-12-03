// macOS window chrome for the self-drawn title bar (ui/Window_gtk.cpp, customChrome): the system's own traffic lights
// (close / minimize / zoom-fullscreen) over the top left corner of the content, in place of the title bar's caption
// buttons. The NSWindow GTK made keeps a full-size content view with a transparent, title-less title bar; an empty
// compact toolbar makes that bar 38 pt high, so the buttons sit centered in the app's 40 px title bar.
// The buttons go through AppKit: close asks GTK's close-request (the app's own close: hide to tray / quit), minimize and
// zoom / full screen are the system's.
#include "ui/MacChrome.h"

#include "core/Log.h"

#import <AppKit/AppKit.h>
#include <gdk/macos/gdkmacos.h>

namespace st::ui::mac {

bool showTrafficLights(GdkSurface* surface) {
    if (!surface || !GDK_IS_MACOS_SURFACE(surface)) return false;
    NSWindow* win = (__bridge NSWindow*)gdk_macos_surface_get_native_window(GDK_MACOS_SURFACE(surface));
    if (!win) return false;
    win.styleMask |= NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                     NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView;
    win.titlebarAppearsTransparent = YES;
    win.titleVisibility = NSWindowTitleHidden;
    if (!win.toolbar) {
        NSToolbar* toolbar = [[NSToolbar alloc] initWithIdentifier:@"st.titlebar"];
        toolbar.showsBaselineSeparator = NO;
        win.toolbar = toolbar;
    }
    win.toolbarStyle = NSWindowToolbarStyleUnifiedCompact;
    for (NSWindowButton b : {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton})
        [[win standardWindowButton:b] setHidden:NO];
    return true;
}

bool performMenuKeyEquivalent(unsigned keyval, GdkModifierType state) {
    NSMenu* menu = NSApp.mainMenu;
    const gunichar ch = gdk_keyval_to_unicode(gdk_keyval_to_lower(keyval));
    if (!menu || !ch) return false;
    NSEventModifierFlags flags = NSEventModifierFlagCommand;
    if (state & GDK_SHIFT_MASK) flags |= NSEventModifierFlagShift;
    if (state & GDK_ALT_MASK) flags |= NSEventModifierFlagOption;
    if (state & GDK_CONTROL_MASK) flags |= NSEventModifierFlagControl;
    const unichar c = static_cast<unichar>(ch);
    NSString* chars = [NSString stringWithCharacters:&c length:1];
    NSEvent* ev = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:flags timestamp:0
                               windowNumber:NSApp.keyWindow.windowNumber context:nil characters:chars
                charactersIgnoringModifiers:chars isARepeat:NO keyCode:0];
    return ev && [menu performKeyEquivalent:ev];
}

} // namespace st::ui::mac
