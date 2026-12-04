// macOS notifications (see MacNotify.h): UNUserNotificationCenter with one category per set of buttons.
#include "app/MacNotify.h"

#include "core/Dispatcher.h"
#include "core/Log.h"

#import <Foundation/Foundation.h>
#import <UserNotifications/UserNotifications.h>

#include <atomic>
#include <format>
#include <fstream>
#include <memory>

namespace {

constexpr const char* kTag = "notify";
NSString* const kTargetKey = @"target";

using Handler = std::function<void(const std::string&, const std::string&)>;
std::shared_ptr<Handler>& handler() {
    static std::shared_ptr<Handler> h;
    return h;
}

std::string str(NSString* s) { return s ? std::string(s.UTF8String) : std::string(); }
NSString* ns(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

} // namespace

// The center's delegate (it holds it weakly: kept alive by delegate()). A click on the body or a button comes here on
// a system queue and goes to the UI thread; banners also show while the app is frontmost (the song notifier already
// leaves out a song whose window is in view).
@interface STNotifyDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation STNotifyDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    completionHandler(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList);
}

- (void)userNotificationCenter:(UNUserNotificationCenter*)center
    didReceiveNotificationResponse:(UNNotificationResponse*)response
             withCompletionHandler:(void (^)(void))completionHandler {
    NSString* id = response.actionIdentifier;
    std::string action;
    if ([id isEqualToString:UNNotificationDismissActionIdentifier]) {
        completionHandler();
        return;
    }
    if (![id isEqualToString:UNNotificationDefaultActionIdentifier]) action = str(id);
    std::string target = str(response.notification.request.content.userInfo[kTargetKey]);
    if (auto h = handler()) st::Dispatcher::post([h, action, target] { (*h)(action, target); });
    completionHandler();
}
@end

namespace st::app::macnotify {

namespace {

STNotifyDelegate* delegate() {
    static STNotifyDelegate* d = [STNotifyDelegate new];
    return d;
}

UNUserNotificationCenter* center() {
    UNUserNotificationCenter* c = [UNUserNotificationCenter currentNotificationCenter];
    if (c.delegate != delegate()) c.delegate = delegate();
    return c;
}

// One category per button set ("next", "next+like"), its labels as of now (the UI language can change).
NSMutableDictionary<NSString*, UNNotificationCategory*>* categories() {
    static NSMutableDictionary<NSString*, UNNotificationCategory*>* c = [NSMutableDictionary new];
    return c;
}

NSString* categoryFor(const std::vector<Button>& buttons) {
    if (buttons.empty()) return nil;
    NSMutableArray<UNNotificationAction*>* actions = [NSMutableArray array];
    std::string key;
    for (const auto& b : buttons) {
        key += (key.empty() ? "" : "+") + b.action;
        [actions addObject:[UNNotificationAction actionWithIdentifier:ns(b.action) title:ns(b.label) options:UNNotificationActionOptionNone]];
    }
    NSString* id = ns(key);
    UNNotificationCategory* existing = categories()[id];
    bool same = existing && existing.actions.count == actions.count;
    for (NSUInteger i = 0; same && i < actions.count; ++i) same = [existing.actions[i].title isEqualToString:actions[i].title];
    if (!same) {
        categories()[id] = [UNNotificationCategory categoryWithIdentifier:id actions:actions intentIdentifiers:@[]
                                                                  options:UNNotificationCategoryOptionNone];
        [center() setNotificationCategories:[NSSet setWithArray:categories().allValues]];
    }
    return id;
}

// A copy of the cover with the extension its bytes say (the attachment's type comes from it), or nil.
UNNotificationAttachment* attachment(const std::filesystem::path& image) {
    if (image.empty()) return nil;
    std::ifstream in(image, std::ios::binary);
    char magic[4] = {};
    in.read(magic, sizeof magic);
    if (!in) return nil;
    const bool png = magic[0] == '\x89' && magic[1] == 'P' && magic[2] == 'N' && magic[3] == 'G';
    const bool jpeg = magic[0] == '\xFF' && magic[1] == '\xD8';
    if (!png && !jpeg) return nil;
    static std::atomic<unsigned> serial{0};
    const auto copy = image.parent_path() / std::format("mac-{}.{}", serial++, png ? "png" : "jpg");
    std::error_code ec;
    std::filesystem::copy_file(image, copy, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) return nil;
    NSError* error = nil;
    UNNotificationAttachment* a = [UNNotificationAttachment attachmentWithIdentifier:@"cover"
                                                                                 URL:[NSURL fileURLWithPath:ns(copy.string())]
                                                                             options:nil
                                                                               error:&error];
    if (!a) {
        ST_LOG_INFO(kTag, "cover not attached: {}", str(error.localizedDescription));
        std::filesystem::remove(copy, ec);
    }
    return a;
}

// UI thread: the notification waiting for the answer to the authorization request, and whether one is out.
UNNotificationRequest* __strong& pending() {
    static UNNotificationRequest* r = nil;
    return r;
}
bool& asking() {
    static bool a = false;
    return a;
}

// The cover copy of a notification that was never shown (a shown one's file is in the system's store by then).
void dropFiles(UNNotificationRequest* r) {
    for (UNNotificationAttachment* a in r.content.attachments)
        if (a.URL.isFileURL) [NSFileManager.defaultManager removeItemAtURL:a.URL error:nil];
}

} // namespace

bool available() {
    static const bool bundled = NSBundle.mainBundle.bundleIdentifier != nil;
    return bundled;
}

void show(const std::string& id, const std::string& title, const std::string& body, const std::filesystem::path& image,
          const std::vector<Button>& buttons, const std::string& target) {
    if (!available()) return;
    UNMutableNotificationContent* content = [UNMutableNotificationContent new];
    content.title = ns(title);
    content.body = ns(body);
    content.userInfo = @{kTargetKey : ns(target)};
    if (NSString* category = categoryFor(buttons)) content.categoryIdentifier = category;
    if (UNNotificationAttachment* a = attachment(image)) content.attachments = @[ a ];
    UNNotificationRequest* request = [UNNotificationRequest requestWithIdentifier:ns(id) content:content trigger:nil];
    // One authorization request at a time: macOS answers a second one with "not allowed" while its prompt is open.
    // Until the answer only the latest notification waits (a newer song replaces it).
    if (pending()) dropFiles(pending());
    pending() = request;
    if (asking()) return;
    asking() = true;
    // The first call shows macOS's permission prompt; later ones answer at once with the user's choice (which can
    // change in System Settings, so it is asked every time).
    [center() requestAuthorizationWithOptions:UNAuthorizationOptionAlert
                            completionHandler:^(BOOL granted, NSError* error) {
                                std::string why = error ? ": " + str(error.localizedDescription) : std::string();
                                st::Dispatcher::post([granted, why] {
                                    asking() = false;
                                    UNNotificationRequest* r = pending();
                                    pending() = nil;
                                    if (!r) return;
                                    if (!granted) {
                                        ST_LOG_INFO(kTag, "notifications not allowed{}", why);
                                        dropFiles(r);
                                        return;
                                    }
                                    [center() addNotificationRequest:r
                                               withCompletionHandler:^(NSError* addError) {
                                                   if (!addError) return;
                                                   ST_LOG_WARN(kTag, "notification not shown: {}", str(addError.localizedDescription));
                                                   dropFiles(r);
                                               }];
                                });
                            }];
}

void withdraw(const std::string& id) {
    if (!available()) return;
    if (pending() && [pending().identifier isEqualToString:ns(id)]) {
        dropFiles(pending());
        pending() = nil;
    }
    NSArray<NSString*>* ids = @[ ns(id) ];
    [center() removePendingNotificationRequestsWithIdentifiers:ids];
    [center() removeDeliveredNotificationsWithIdentifiers:ids];
}

void setHandler(std::function<void(const std::string&, const std::string&)> h) {
    handler() = h ? std::make_shared<Handler>(std::move(h)) : nullptr;
    if (available()) center();   // the delegate in place for a click on a notification left from before
}

} // namespace st::app::macnotify
