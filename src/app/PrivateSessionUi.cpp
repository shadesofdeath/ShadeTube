// Gizli oturum in the app (see PrivateSession.h / PrivateSessionUi.h): startup, the toggles, the title bar chip and its
// row in Ayarlar.
#include "app/PrivateSessionUi.h"

#include "app/AppContext.h"
#include "app/PrivateSession.h"
#include "app/SettingsWidgets.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Settings.h"
#include "core/Utf.h"
#include "gfx/Theme.h"
#include "ui/Popups.h"
#include "ui/Window.h"

#include <algorithm>
#include <cmath>

namespace st::app {

using gfx::accent;
using gfx::colors;
namespace type = gfx::type;

namespace {

privsession::Ends endsSetting() { return privsession::endsFromSetting(Settings::get().privateSessionEnds); }

// "5 sa 12 dk sonra kendiliğinden kapanır" / "Uygulama kapanınca biter".
std::wstring endsText() {
    const auto& s = privsession::state();
    if (s.endsAt <= 0) return tr(L"Uygulama kapanınca biter");
    const int64_t left = std::max<int64_t>(60, s.endsAt - privsession::now());
    const int64_t h = left / 3600, m = (left % 3600 + 59) / 60;
    const std::wstring span = h > 0 ? i18n::format(tr(L"{} sa {} dk"), {std::to_wstring(h), std::to_wstring(m)})
                                    : i18n::format(tr(L"{} dk"), {std::to_wstring(m)});
    return i18n::format(tr(L"{} sonra kendiliğinden kapanır"), {span});
}

void remember() {
    auto& s = Settings::get();
    const int64_t v = privsession::persistValue();
    if (s.privateSessionUntil != v) {
        s.privateSessionUntil = v;
        s.markDirty();
    }
}

} // namespace

void initPrivateSession() {
    const auto& s = Settings::get();
    // "Uygulama kapanınca": nothing survives a restart; six hours: a session still running goes on until its end.
    privsession::init(endsSetting() == privsession::Ends::AtRestart ? 0 : s.privateSessionUntil);
    remember();
    privsession::onChanged([] {
        remember();
        if (ctx().window) ctx().window->invalidate();
    });
    // Every ~2 s: a six-hour session that is over ends (a short note says so).
    ctx().housekeepingHooks.push_back([] {
        if (privsession::tick()) toast(tr(L"Gizli oturum sona erdi: çaldıkların yeniden kaydediliyor"));
    });
    ctx().persistHooks.push_back([] { remember(); });
}

void togglePrivateSession() {
    privsession::toggle(endsSetting());
    if (privsession::active())
        toast(tr(L"Gizli oturum açık: çaldıkların geçmişe, istatistiklere ve scrobble'a yazılmıyor"), false, true);
    else
        toast(tr(L"Gizli oturum kapandı"));
}

ui::MenuItem privateSessionMenuItem() {
    ui::MenuItem m{tr(L"Gizli oturum"), "lock", L"", [] { togglePrivateSession(); }};
    m.checked = privsession::active();
    m.tooltip = m.checked ? endsText()
                          : std::wstring(tr(L"Çaldıkların geçmişe, istatistiklere, Last.fm / ListenBrainz'e, YouTube Music "
                                            L"geçmişine ve Discord'a yazılmaz."));
    return m;
}

// ---- The title bar chip -------------------------------------------------------------------------------------------------

PrivateSessionChip::PrivateSessionChip() : text_(toUpperTr(tr(L"Gizli oturum")), type::monoLabel) { focusable = true; }

bool PrivateSessionChip::visibleNow() { return privsession::active(); }

float PrivateSessionChip::naturalWidth() { return 10 + 12 + 6 + std::ceil(text_.measure().w) + 10; }

void PrivateSessionChip::paint(gfx::Canvas& c) {
    const Rect r = rect();
    const auto& col = colors();
    const float h = hover_;
    c.fillPill(r, accent().tint06);
    if (h > 0.001f) c.fillPill(r, col.overlayHover.mulAlpha(h));
    c.strokePill(r.inset(0.5f), accent().base.mulAlpha(0.45f));
    c.icon("lock", {r.x + 10, r.cy() - 6, 12, 12}, accent().base);
    c.text(text_, {r.x + 10 + 12 + 6, r.y, std::max(0.f, r.w - 38), r.h}, Color::lerp(col.fgSecondary, col.fgPrimary, h),
           gfx::VAlign::Center);
}

bool PrivateSessionChip::onMouseDown(const ui::MouseEvent& e) {
    if (e.button != ui::MouseButton::Left) return false;
    pressed_ = true;
    return true;
}

void PrivateSessionChip::onMouseUp(const ui::MouseEvent& e) {
    const bool was = std::exchange(pressed_, false);
    if (was && rect().contains(e.pos)) open();
}

void PrivateSessionChip::onMouseEnter() { hover_.to(1, ui::motion::microMs(ui::motion::fast)); }

void PrivateSessionChip::onMouseLeave() { hover_.to(0, ui::motion::microMs(ui::motion::fast)); }

bool PrivateSessionChip::onActivate() {
    open();
    return true;
}

std::wstring PrivateSessionChip::tooltip() const {
    return std::wstring(tr(L"Gizli oturum açık: çaldıkların geçmişe, istatistiklere ve scrobble'a yazılmıyor")) + L"\n" + endsText();
}

void PrivateSessionChip::open() {
    if (!ctx().window) return;
    const Rect wr = toWindow(rect());
    ui::MenuItem info{endsText(), "clock", L"", {}};
    info.enabled = false;
    ui::Menu::open(ctx().window, {wr.x, wr.bottom() + 4},
                   {std::move(info), ui::MenuItem::sep(), {tr(L"Gizli oturumu kapat"), "close", L"", [] { togglePrivateSession(); }}});
}

// ---- Ayarlar ----------------------------------------------------------------------------------------------------------

void buildPrivateSessionRows(ui::Column* c, const std::function<void()>&) {
    settingsSubheading(c, tr(L"Gizlilik"));
    auto* row = c->add<SettingRow>(tr(L"Gizli oturum"),
                                   tr(L"Açıkken çaldıkların geçmişe, istatistiklere, önerilere, Last.fm / ListenBrainz'e, YouTube "
                                      L"Music geçmişine ve Discord'a yazılmaz. Hesap menüsünden, tepsiden ya da komut "
                                      L"paletinden açılır."));
    const int selected = endsSetting() == privsession::Ends::AtRestart ? 1 : 0;
    auto* seg = row->control<Segmented>(240.f, std::vector<std::wstring>{tr(L"6 saat sonra biter"), tr(L"Uygulama kapanınca biter")},
                                        selected);
    seg->onChange = [](int i) {
        Settings::get().privateSessionEnds = privsession::settingValue(i == 1 ? privsession::Ends::AtRestart : privsession::Ends::AfterHours);
        remember();
        Settings::get().markDirty();
    };
}

} // namespace st::app
