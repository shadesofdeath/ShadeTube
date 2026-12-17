#include "ui/FileDialog.h"

// Native macOS file dialogs using AppKit NSSavePanel and NSOpenPanel.

#include "core/Utf.h"
#include "ui/Window.h"

#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

namespace st::ui::filedialog {

namespace {

NSString* toNSString(const std::wstring& s) {
    const std::string u = toUtf8(s);
    return [NSString stringWithUTF8String:u.c_str()] ?: @"";
}

NSArray<UTType*>* allowedTypesFor(const std::vector<Filter>& filters) {
    NSMutableArray<UTType*>* list = [NSMutableArray array];
    for (const auto& f : filters) {
        for (const auto& pat : f.patterns) {
            const std::string p = toUtf8(pat);
            if (p.empty() || p == "*" || p == "*.*") {
                return nil; // unrestricted wildcard present
            }
            std::string ext = p;
            if (ext.rfind("*.", 0) == 0) ext = ext.substr(2);
            else if (ext.front() == '.') ext = ext.substr(1);
            if (ext.empty() || ext.find_first_of("*?[") != std::string::npos) continue;
            NSString* nsExt = [NSString stringWithUTF8String:ext.c_str()];
            if (UTType* ut = nsExt ? [UTType typeWithFilenameExtension:nsExt] : nil) {
                [list addObject:ut];
            }
        }
    }
    return list.count > 0 ? list : nil;
}

void configurePanel(NSSavePanel* panel, const Options& o) {
    if (!o.title.empty()) panel.title = toNSString(o.title);
    if (!o.acceptLabel.empty()) panel.prompt = toNSString(o.acceptLabel);
    if (!o.folder.empty()) {
        panel.directoryURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:o.folder.c_str()] isDirectory:YES];
    }
    if (NSArray<UTType*>* types = allowedTypesFor(o.filters)) {
        panel.allowedContentTypes = types;
    }
}

} // namespace

std::filesystem::path save(Window*, const Options& options) {
    @autoreleasepool {
        NSSavePanel* panel = [NSSavePanel savePanel];
        configurePanel(panel, options);
        if (!options.fileName.empty()) panel.nameFieldStringValue = toNSString(options.fileName);
        if ([panel runModal] != NSModalResponseOK || !panel.URL || !panel.URL.path) return {};
        std::filesystem::path p(panel.URL.path.UTF8String);
        if (!options.defaultExtension.empty() && !p.has_extension()) {
            p += "." + toUtf8(options.defaultExtension);
        }
        return p;
    }
}

std::vector<std::filesystem::path> open(Window*, const Options& options, bool multiple) {
    std::vector<std::filesystem::path> out;
    @autoreleasepool {
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        configurePanel(panel, options);
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = multiple ? YES : NO;
        if ([panel runModal] != NSModalResponseOK) return out;
        for (NSURL* url in panel.URLs) {
            if (url.path && url.path.UTF8String) out.emplace_back(url.path.UTF8String);
        }
    }
    return out;
}

std::filesystem::path folder(Window*, const Options& options) {
    @autoreleasepool {
        NSOpenPanel* panel = [NSOpenPanel openPanel];
        configurePanel(panel, options);
        panel.canChooseFiles = NO;
        panel.canChooseDirectories = YES;
        panel.canCreateDirectories = YES;
        panel.allowsMultipleSelection = NO;
        if ([panel runModal] != NSModalResponseOK || !panel.URL || !panel.URL.path) return {};
        return std::filesystem::path(panel.URL.path.UTF8String);
    }
}

} // namespace st::ui::filedialog
