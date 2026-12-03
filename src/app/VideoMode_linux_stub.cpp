// Video mode on Linux while st_video has no decoder there (video::kAvailable is false): never on, never offered, so
// the player bar, Now Playing, the palette and the shortcuts show no way into it (docs/DEVELOPMENT.md 3.84). Replaces
// VideoMode.cpp / VideoWindow.cpp / OfficialVideo*.cpp in the Linux build until the FFmpeg video decoder lands; then
// this file goes away and VideoWindow gets its GTK side.
#include "app/VideoMode.h"

#include "app/AppContext.h"
#include "app/SettingsWidgets.h"
#include "app/VideoView.h"

namespace st::app {

void initVideoMode() {}   // no hooks: nothing to follow

// Ayarlar › OYNATMA: no video rows (quality, official video) while there is no video mode.
void buildVideoRows(ui::Column*, const std::function<void()>&) {}

namespace videomode {

bool on() { return false; }
void setOn(bool, bool) {}
void toggle(bool) {}
bool offered() { return false; }
bool enabled() { return false; }

void openWindow() {}
void closeWindow() {}
void toggleWindow() {}
bool windowOpen() { return false; }

void attach(VideoView*) {}
void detach(VideoView*) {}
void paint(gfx::Canvas&, const gfx::Rect&, const VideoView&) {}
bool showing() { return false; }
bool hasPicture() { return false; }

void sync() {}

void showMenu(ui::Window*, gfx::Point) {}
bool showsOfficial() { return false; }

} // namespace videomode
} // namespace st::app
