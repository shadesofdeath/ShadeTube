#pragma once
// Ayarlar › Görünüm › "Köşe yuvarlaklığı": one value, 0..16 px in whole steps, sets every corner radius of the UI
// (gfx::Radii) and the windows' own corners. Pure: no device, no window (theme_test).
//
// The value v: 0 is the old Keskin (all square), 2 Varsayılan (the tokens' radius.*), 8 Yuvarlak. Each field keeps the
// proportion Yuvarlak gives it at 8 (surface / menu / toast v, dialog 1.5 v, art / tooltip / field 0.75 v, badge
// 0.5 v, scrollbar thumb 3/8 v): exactly so from 8 up; from 0 to 2 the tokens grow from 0, from 2 to 8 each field goes
// linearly from its token to its Yuvarlak value (the fields with proportion 1 are thus v all the way). Pills and
// circles (buttons, switches, chips) never change.
#include <algorithm>

namespace st::gfx {

// Corner radii in DIPs: the tokens' radius.* at the default value (2). Read them at paint time (gfx::radii()); they
// change live with the value.
struct Radii {
    float surface = 2;          // radius.surface: cards, panels, tiles, row highlights, the focus ring of a Rect
    float art = 2;              // radius.art: cover art, artwork placeholders and their skeletons
    float badge = 2;            // radius.badge: small tags, counts, text skeleton bars
    float tooltip = 2;          // radius.tooltip
    float menu = 2;             // radius.menu
    float dialog = 2;           // radius.dialog (also the command palette)
    float toast = 2;            // radius.toast (and other small floating notes: zoom badge, drag label)
    float field = 2;            // radius.field: text fields (TextBox Look::Field)
    float scrollbarThumb = 1;   // radius.scrollbarThumb
};

namespace corners {

inline constexpr int kMin = 0, kMax = 16;
inline constexpr int kSharp = 0, kDefault = 2, kRound = 8;   // the three styles before the slider

inline int clamp(int v) { return std::clamp(v, kMin, kMax); }

// The radii at value v (clamped to 0..16); `tokens` are the tokens' radius.* (the value 2).
inline Radii radiiFor(int v, const Radii& tokens) {
    v = clamp(v);
    if (v == kSharp) return {0, 0, 0, 0, 0, 0, 0, 0, 0};
    const auto field = [v](float token, float proportion) {
        const float x = static_cast<float>(v);
        if (v <= kDefault) return token * x / kDefault;
        if (v >= kRound) return proportion * x;
        return token + (proportion * kRound - token) * (x - kDefault) / (kRound - kDefault);
    };
    Radii r;
    r.surface = field(tokens.surface, 1.f);
    r.art = field(tokens.art, 0.75f);
    r.badge = field(tokens.badge, 0.5f);
    r.tooltip = field(tokens.tooltip, 0.75f);
    r.menu = field(tokens.menu, 1.f);
    r.dialog = field(tokens.dialog, 1.5f);
    r.toast = field(tokens.toast, 1.f);
    r.field = field(tokens.field, 0.75f);
    r.scrollbarThumb = field(tokens.scrollbarThumb, 0.375f);
    return r;
}

// Windows 11 rounds a window with one of three radii only (DWMWA_WINDOW_CORNER_PREFERENCE): 0 -> DWMWCP_DONOTROUND
// (1), 1..5 -> DWMWCP_ROUNDSMALL (3: 4 px at 96 DPI), 6 and up -> DWMWCP_ROUND (2: 8 px, the system's largest).
inline int dwmPreference(int v) {
    v = clamp(v);
    return v == 0 ? 1 : v <= 5 ? 3 : 2;
}
// The radius (px at 96 DPI) that preference gives the window.
inline float dwmRadius(int v) {
    const int p = dwmPreference(v);
    return p == 1 ? 0.f : p == 3 ? 4.f : 8.f;
}

} // namespace corners
} // namespace st::gfx
