#include "ui/Platform.h"

// Native macOS desktop settings queries via AppKit NSWorkspace and NSUserDefaults.

#import <AppKit/AppKit.h>

#include <algorithm>

namespace st::ui::sys {

double caretBlinkMs() {
    @autoreleasepool {
        NSUserDefaults* ud = [NSUserDefaults standardUserDefaults];
        const double onMs = [ud doubleForKey:@"NSTextInsertionPointBlinkPeriodOn"];
        const double offMs = [ud doubleForKey:@"NSTextInsertionPointBlinkPeriodOff"];
        if (onMs > 0.0 || offMs > 0.0) {
            return std::max(onMs, offMs);
        }
    }
    return 560.0;
}

double caretTimeoutMs() { return 60000.0; }

int wheelScrollLines() { return 3; }

bool clientAnimations() {
    @autoreleasepool {
        return ![[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceMotion];
    }
}

bool highContrast() {
    @autoreleasepool {
        return [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldIncreaseContrast];
    }
}

bool transparencyEffects() {
    @autoreleasepool {
        return ![[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceTransparency];
    }
}

} // namespace st::ui::sys
