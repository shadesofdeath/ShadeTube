#pragma once
// Kenar ışığı on screen (see app/EdgeLight.h): the main window's Shell paints it last, over the whole tree (under the
// overlays: menus, dialogs, toasts). Not in the mini player or the video window: their roots don't paint it.
#include "app/EdgeLight.h"

namespace st::gfx {
class Canvas;
}
namespace st::ui {
class Window;
}

namespace st::app {

class EdgeLightView {
public:
    // Steps the light to this frame (frame::now()) with what decides it (the setting, the player, the window, the
    // motion switches), draws the beam along `window`'s edge in the accent colour, and while it runs or fades asks for
    // the next frame in edgelight::kFrameMs (~20 fps) for just the areas it covers (ui::Window::invalidateAfterShown(ms,
    // area): Linux repaints only those; Windows whole frames, which the seek wave asks for sooner while it flows).
    void paint(gfx::Canvas& c, ui::Window& window);

private:
    edgelight::Light light_;
};

} // namespace st::app
