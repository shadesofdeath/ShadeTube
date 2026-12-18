#include "app/SystemOpen.h"

#include "core/Log.h"
#include "core/Utf.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>

#include <string>

namespace st::app::sysopen {

namespace {

NSString* ns(std::wstring_view w) {
    const std::string utf = toUtf8(w);
    return [NSString stringWithUTF8String:utf.c_str()] ?: @"";
}

void openUriString(const std::string& uri) {
    if (uri.empty()) return;
    @autoreleasepool {
        NSString* s = [NSString stringWithUTF8String:uri.c_str()];
        NSURL* u = s ? [NSURL URLWithString:s] : nil;
        if (!u) {
            ST_LOG_WARN("open", "invalid URI: {}", uri);
            return;
        }
        if (![[NSWorkspace sharedWorkspace] openURL:u]) {
            ST_LOG_WARN("open", "NSWorkspace openURL failed: {}", uri);
        }
    }
}

bool looksLikeUrl(std::wstring_view s) {
    return s.starts_with(L"http://") || s.starts_with(L"https://") || s.starts_with(L"mailto:") ||
           s.starts_with(L"shadetube:") || s.starts_with(L"file://");
}

} // namespace

void url(std::wstring_view uri) { openUriString(toUtf8(uri)); }
void url(std::string_view uri) { openUriString(std::string(uri)); }

void path(std::wstring_view file) {
    if (file.empty()) return;
    if (looksLikeUrl(file)) {
        url(file);
        return;
    }
    @autoreleasepool {
        NSURL* u = [NSURL fileURLWithPath:ns(file)];
        if (!u || ![[NSWorkspace sharedWorkspace] openURL:u]) {
            ST_LOG_WARN("open", "open file failed: {}", toUtf8(file));
        }
    }
}

void folder(std::wstring_view dir) {
    if (dir.empty()) return;
    @autoreleasepool {
        NSURL* u = [NSURL fileURLWithPath:ns(dir) isDirectory:YES];
        if (!u || ![[NSWorkspace sharedWorkspace] openURL:u]) {
            ST_LOG_WARN("open", "open folder failed: {}", toUtf8(dir));
        }
    }
}

void reveal(std::wstring_view file) {
    if (file.empty()) return;
    @autoreleasepool {
        NSURL* u = [NSURL fileURLWithPath:ns(file)];
        if (!u) return;
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[u]];
    }
}

} // namespace st::app::sysopen
