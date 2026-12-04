#pragma once
// Ayarlar > Ses > "Kulaklık düzeltmesi (AutoEq)" (app/AutoEq holds the profiles): the device the sound goes to, its
// profile with a small response curve, and the ways to get one: a search in the AutoEq index (a dialog), a
// ParametricEQ.txt / Equalizer APO file, or removing it. Below it "Crossfeed" (audio/Crossfeed: Kapalı / Hafif / Orta /
// Güçlü, Settings::crossfeed).
#include <functional>

namespace st::ui {
class Column;
}

namespace st::app {

void buildHeadphoneEqRows(ui::Column* c, const std::function<void()>& rebuild);
void buildCrossfeedRow(ui::Column* c);

} // namespace st::app
