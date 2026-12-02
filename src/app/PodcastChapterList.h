#pragma once
// Şimdi çalıyor's "Kısımlar" tab: the playing episode's chapters (app/PodcastExtras) as a list. A row shows its start
// time and title; the chapter playing is marked with the accent (a 2 DIP bar and its text), a click or Enter seeks to
// it. The list follows the chapter playing while the user hasn't scrolled it.
#include "ui/Widget.h"

#include <cstdint>

namespace st::ui {
class ScrollView;
class Column;
} // namespace st::ui

namespace st::app {

class ChapterListPanel : public ui::Widget {
public:
    ChapterListPanel();
    void sync();          // the chapters changed (or another episode plays): rebuild the rows
    void tick();          // the position moved: the active row (call while visible)
    void layout() override;

private:
    ui::ScrollView* scroll_;
    ui::Column* list_;
    uint64_t builtRevision_ = ~0ull;
    int active_ = -2;
};

} // namespace st::app
