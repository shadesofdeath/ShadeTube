// macOS part of "Oturum açınca başlat" (see Autostart_linux.cpp): whether System Settings › General › Login Items has the
// launchd agent turned off ("Allow in the Background"), which leaves the agent's file in place.
#include <filesystem>

#import <Foundation/Foundation.h>
#import <ServiceManagement/ServiceManagement.h>

namespace st::app::autostart {

bool loginItemDisabled(const std::filesystem::path& plist) {
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:plist.c_str()]];
    // RequiresApproval: present, but the user (or a profile) hasn't allowed it to run in the background.
    return [SMAppService statusForLegacyURL:url] == SMAppServiceStatusRequiresApproval;
}

} // namespace st::app::autostart
