// Several queues in the app: the picker's menu, the dialogs and the palette entries (see QueueSwitcher.h).
#include "app/QueueSwitcher.h"

#include "app/AppContext.h"
#include "app/Together.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Utf.h"
#include "player/Player.h"
#include "ui/Popups.h"
#include "ui/TextBox.h"
#include "ui/Window.h"

#include <cwctype>

namespace st::app::queues {

namespace {

player::Player* player() { return ctx().player; }

std::wstring trimmedName(std::wstring s) {
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    size_t b = 0;
    while (b < s.size() && std::iswspace(s[b])) ++b;
    return s.substr(b);
}

// A one-field name dialog: Enter or the primary button gives the (trimmed) name.
void promptName(std::wstring title, std::wstring body, std::wstring initial, std::wstring okLabel,
                std::function<void(std::wstring)> done) {
    auto* d = ui::Dialog::open(ctx().window, std::move(title), std::move(body), 420);
    if (!d) return;
    auto* box = d->body()->add<ui::TextBox>(ui::TextBox::Look::Field, tr(L"Sıranın adı"));
    box->setText(initial);
    box->selectAll();
    auto apply = [box, done] { done(trimmedName(box->text())); };
    box->onSubmit = [d, apply](const std::wstring&) {
        apply();
        d->close();
    };
    d->addButton(tr(L"Vazgeç"), ui::ButtonKind::Ghost, {});
    d->addButton(std::move(okLabel), ui::ButtonKind::Primary, apply);
    box->focus();
}

std::wstring suggestedName() {
    const auto* p = player();
    const int n = p ? p->queues().nextNumber() : 2;
    return i18n::format(tr(L"Sıra {}"), {std::to_wstring(n)});
}

void limitToast() {
    toast(i18n::format(tr(L"En fazla {} sıra olabilir. Yenisi için birini sil."),
                       {std::to_wstring(player::QueueSet::kMax)}),
          true);
}

} // namespace

bool available() { return player() && !together::guest(); }

std::wstring activeName() {
    const auto* p = player();
    return p ? p->queues().displayName(p->queues().active()) : std::wstring{};
}

void switchTo(int index) {
    auto* p = player();
    if (!p || index == p->queues().active()) return;
    const std::wstring name = p->queues().displayName(index);
    if (!p->switchQueue(index)) return;
    toast(p->current() ? i18n::format(tr(L"Şimdi “{}” sırası çalıyor"), {name})
                       : i18n::format(tr(L"“{}” sırası boş: bir şey çal ya da şarkıları sıraya sürükle"), {name}));
}

void promptNew() {
    auto* p = player();
    if (!p) return;
    if (p->queues().full()) {
        limitToast();
        return;
    }
    promptName(tr(L"Yeni sıra"), tr(L"Şu an çalan, kendi sırasında kaldığı yerde bekler."), suggestedName(), tr(L"Oluştur"),
               [](std::wstring name) {
                   auto* pl = player();
                   if (!pl) return;
                   const int index = pl->newQueue(std::move(name));
                   if (index < 0) {
                       if (pl->queues().full()) limitToast();
                       return;
                   }
                   toast(i18n::format(tr(L"“{}” sırası hazır: bir şey çal ya da şarkıları sıraya sürükle"),
                                      {pl->queues().displayName(index)}));
               });
}

void promptMoveUpcoming() {
    auto* p = player();
    if (!p) return;
    if (p->queues().full()) {
        limitToast();
        return;
    }
    const int upcoming = p->currentOrderIndex() < 0 ? 0 : static_cast<int>(p->order().size()) - p->currentOrderIndex() - 1;
    if (upcoming <= 0) {
        toast(tr(L"Sırada taşınacak şarkı yok"), true);
        return;
    }
    promptName(tr(L"Kuyruğu yeni sıraya taşı"),
               i18n::plural(L"Sıradaki {} şarkı yeni bir sıraya geçer; çalan şarkı sürer.", upcoming), suggestedName(),
               tr(L"Taşı"), [](std::wstring name) {
                   auto* pl = player();
                   if (!pl) return;
                   const int index = pl->moveUpcomingToNewQueue(std::move(name));
                   if (index < 0) return;
                   const uint64_t id = pl->queues().at(index).id;
                   if (auto* w = ctx().window)
                       ui::Toasts::show(w, i18n::format(tr(L"Sıradaki şarkılar “{}” sırasına taşındı"), {pl->queues().displayName(index)}),
                                        ui::ToastKind::Success, tr(L"Geç"), [id] {
                                            if (auto* q = player()) switchTo(q->queues().indexOf(id));
                                        });
               });
}

void promptRename(int index) {
    auto* p = player();
    if (!p || index < 0 || index >= p->queues().size()) return;
    const uint64_t id = p->queues().at(index).id;
    promptName(tr(L"Sırayı yeniden adlandır"), {}, p->queues().displayName(index), tr(L"Kaydet"), [id](std::wstring name) {
        auto* pl = player();
        if (!pl || name.empty()) return;
        pl->renameQueue(pl->queues().indexOf(id), std::move(name));
    });
}

void confirmDelete(int index) {
    auto* p = player();
    if (!p || index < 0 || index >= p->queues().size() || p->queues().size() <= 1) return;
    const uint64_t id = p->queues().at(index).id;
    const std::wstring name = p->queues().displayName(index);
    auto doDelete = [id, name] {
        auto* pl = player();
        if (!pl) return;
        if (pl->deleteQueue(pl->queues().indexOf(id))) toast(i18n::format(tr(L"“{}” sırası silindi"), {name}));
    };
    const int songs = p->queueSize(index);
    if (songs == 0) {
        doDelete();
        return;
    }
    const bool active = index == p->queues().active();
    std::wstring body = i18n::plural(L"İçindeki {} şarkı da gider.", songs);
    if (active) body += std::wstring(L" ") + tr(L"Şu an bu sıra çalıyor; yerine yanındaki sıra geçer.");
    ui::Dialog::confirm(ctx().window, i18n::format(tr(L"“{}” sırası silinsin mi?"), {name}), std::move(body), tr(L"Sil"),
                        std::move(doDelete), true);
}

std::vector<ui::MenuItem> menuItems() {
    std::vector<ui::MenuItem> items;
    auto* p = player();
    if (!p) return items;
    const auto& set = p->queues();
    for (int i = 0; i < set.size(); ++i) {
        ui::MenuItem it;
        it.label = set.displayName(i);
        it.icon = "queue";
        it.checked = i == set.active();
        const int n = p->queueSize(i);
        it.shortcut = n > 0 ? i18n::number(n) : std::wstring(L"—");
        it.tooltip = n > 0 ? i18n::plural(L"{} şarkı", n) : std::wstring(tr(L"Boş sıra"));
        const uint64_t id = set.at(i).id;
        it.action = [id] {
            if (auto* q = player()) switchTo(q->queues().indexOf(id));
        };
        items.push_back(std::move(it));
    }
    items.push_back(ui::MenuItem::sep());
    {
        ui::MenuItem it{tr(L"Yeni sıra…"), "plus", L"", [] { promptNew(); }};
        it.enabled = !set.full();
        if (set.full())
            it.tooltip = i18n::format(tr(L"En fazla {} sıra olabilir. Yenisi için birini sil."), {std::to_wstring(player::QueueSet::kMax)});
        items.push_back(std::move(it));
    }
    {
        const bool upcoming = p->currentOrderIndex() >= 0 && p->currentOrderIndex() + 1 < static_cast<int>(p->order().size());
        ui::MenuItem it{tr(L"Kuyruğu yeni sıraya taşı…"), "arrow-forward", L"", [] { promptMoveUpcoming(); }};
        it.enabled = upcoming && !set.full();
        it.tooltip = !upcoming ? std::wstring(tr(L"Sırada taşınacak şarkı yok"))
                               : std::wstring(tr(L"Sıradaki şarkılar yeni bir sıraya geçer; çalan şarkı sürer"));
        items.push_back(std::move(it));
    }
    const int active = set.active();
    items.push_back({tr(L"Sırayı yeniden adlandır…"), "edit", L"", [active] { promptRename(active); }});
    if (set.size() > 1) {
        ui::MenuItem del{tr(L"Sırayı sil"), "trash", L"", [active] { confirmDelete(active); }};
        del.destructive = true;
        items.push_back(std::move(del));
    }
    return items;
}

void showMenu(gfx::Point windowPos) {
    if (!available()) return;
    ui::Menu::open(ctx().window, windowPos, menuItems());
}

std::vector<PaletteCommand> paletteCommands() {
    std::vector<PaletteCommand> out;
    auto* p = player();
    if (!available()) return out;
    const auto& set = p->queues();
    for (int i = 0; i < set.size(); ++i) {
        if (i == set.active()) continue;
        const uint64_t id = set.at(i).id;
        out.push_back({"queue:" + std::to_string(id), i18n::format(tr(L"Sıraya geç: {}"), {set.displayName(i)}), "queue", [id] {
                           if (auto* q = player()) switchTo(q->queues().indexOf(id));
                       }});
    }
    if (!set.full()) {
        out.push_back({"cmd:new-queue", tr(L"Yeni sıra"), "plus", [] { promptNew(); }});
        if (p->currentOrderIndex() >= 0 && p->currentOrderIndex() + 1 < static_cast<int>(p->order().size()))
            out.push_back({"cmd:move-queue", tr(L"Kuyruğu yeni sıraya taşı"), "arrow-forward", [] { promptMoveUpcoming(); }});
    }
    return out;
}

} // namespace st::app::queues
