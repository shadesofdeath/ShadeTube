#pragma once
// Gizli oturum on screen (app/PrivateSession is the session itself): the title bar's chip while it runs. The toggles
// (account menu, tray, command palette) are togglePrivateSession() / privateSessionMenuItem() in app/AppContext.h.
#include "gfx/Text.h"
#include "gfx/Types.h"
#include "ui/Anim.h"
#include "ui/Widget.h"

#include <string>

namespace st::app {

// "GİZLİ OTURUM" next to the account chip: a lock and a mono label in a hairline pill. A click opens its menu (when it
// ends, "Gizli oturumu kapat"). Shown only while a private session runs (TitleBar asks visibleNow()).
class PrivateSessionChip : public ui::Widget {
public:
    PrivateSessionChip();
    static bool visibleNow();
    float naturalWidth();
    void paint(gfx::Canvas& c) override;
    bool onMouseDown(const ui::MouseEvent& e) override;
    void onMouseUp(const ui::MouseEvent& e) override;
    void onMouseEnter() override;
    void onMouseLeave() override;
    LPCWSTR cursor() const override { return IDC_HAND; }
    bool activatable() const override { return true; }
    bool onActivate() override;
    std::wstring tooltip() const override;

private:
    void open();
    gfx::Text text_;
    ui::Anim hover_;
    bool pressed_ = false;
};

} // namespace st::app
