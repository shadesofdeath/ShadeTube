#include "ui/NativeMenu.h"

// A GMenu model shown by a GtkPopoverMenu parented to the window's drawing area. Each item is an action of a private
// action group ("stmenu.i<id>"): a plain action, a boolean-state one (a check box) or a string-state one with a target
// (a radio dot). The pick is reported once the popover has closed (GTK activates the item's action while closing it),
// from an idle, after the popover and the action group are gone.

#include "core/Log.h"
#include "core/Utf.h"
#include "ui/Window.h"

#include <gtk/gtk.h>

#include <cmath>
#include <memory>
#include <string>

namespace st::ui::nativemenu {

namespace {

struct Pending {
    std::function<void(int)> chosen;
    int picked = 0;
    GtkWidget* popover = nullptr;
    GtkWidget* parent = nullptr;
};

void activated(GSimpleAction*, GVariant*, gpointer data) {
    auto* p = static_cast<Pending*>(g_object_get_data(G_OBJECT(data), "st-pending"));
    if (p) p->picked = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(data), "st-id"));
}

gboolean finish(gpointer data) {
    std::unique_ptr<Pending> p(static_cast<Pending*>(data));
    // Both are held: the window may have gone while the menu was open (then the popover has no parent any more).
    if (p->popover) {
        if (gtk_widget_get_parent(p->popover)) gtk_widget_unparent(p->popover);
        g_object_unref(p->popover);
    }
    if (p->parent) {
        gtk_widget_insert_action_group(p->parent, "stmenu", nullptr);
        g_object_unref(p->parent);
    }
    try {
        if (p->chosen) p->chosen(p->picked);
    } catch (const std::exception& e) {
        ST_LOG_ERROR("ui", "menu handler failed: {}", e.what());
    }
    return G_SOURCE_REMOVE;
}

void closed(GtkPopover*, gpointer data) { g_idle_add(finish, data); }

// Underscores are mnemonics in menu labels: a literal one is doubled.
std::string menuLabel(const std::wstring& label) {
    std::string out;
    for (char ch : toUtf8(label)) {
        if (ch == '_') out += '_';
        out += ch;
    }
    return out;
}

} // namespace

void popup(Window* window, gfx::Point anchor, const std::vector<Item>& items, std::function<void(int id)> chosen) {
    GtkWidget* parent = window ? gtk_window_get_child(GTK_WINDOW(window->gtkWindow())) : nullptr;
    if (!parent) {
        if (chosen) chosen(0);
        return;
    }
    auto* pending = new Pending{std::move(chosen), 0, nullptr, GTK_WIDGET(g_object_ref(parent))};

    GSimpleActionGroup* group = g_simple_action_group_new();
    GMenu* menu = g_menu_new();
    GMenu* section = g_menu_new();
    for (const Item& item : items) {
        if (item.id <= 0) {
            if (g_menu_model_get_n_items(G_MENU_MODEL(section)) > 0) {
                g_menu_append_section(menu, nullptr, G_MENU_MODEL(section));
                g_object_unref(section);
                section = g_menu_new();
            }
            continue;
        }
        const std::string name = "i" + std::to_string(item.id);
        GSimpleAction* action = nullptr;
        if (item.radio)
            action = g_simple_action_new_stateful(name.c_str(), G_VARIANT_TYPE_STRING,
                                                  g_variant_new_string(item.checked ? "on" : "off"));
        else if (item.checkable)
            action = g_simple_action_new_stateful(name.c_str(), nullptr, g_variant_new_boolean(item.checked));
        else
            action = g_simple_action_new(name.c_str(), nullptr);
        g_object_set_data(G_OBJECT(action), "st-pending", pending);
        g_object_set_data(G_OBJECT(action), "st-id", GINT_TO_POINTER(item.id));
        g_signal_connect(action, "activate", G_CALLBACK(activated), action);
        g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
        g_object_unref(action);

        GMenuItem* entry = g_menu_item_new(menuLabel(item.label).c_str(), nullptr);
        const std::string detailed = "stmenu." + name;
        if (item.radio) g_menu_item_set_action_and_target_value(entry, detailed.c_str(), g_variant_new_string("on"));
        else g_menu_item_set_action_and_target_value(entry, detailed.c_str(), nullptr);
        if (!item.accel.empty()) g_menu_item_set_attribute(entry, "accel", "s", item.accel.c_str());
        g_menu_append_item(section, entry);
        g_object_unref(entry);
    }
    if (g_menu_model_get_n_items(G_MENU_MODEL(section)) > 0) g_menu_append_section(menu, nullptr, G_MENU_MODEL(section));
    g_object_unref(section);

    gtk_widget_insert_action_group(parent, "stmenu", G_ACTION_GROUP(group));
    g_object_unref(group);
    GtkWidget* popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    g_object_unref(menu);
    pending->popover = GTK_WIDGET(g_object_ref_sink(popover));
    gtk_widget_set_parent(popover, parent);
    gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
    gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_BOTTOM);
    gtk_widget_set_halign(popover, GTK_ALIGN_START);
    const float z = window->zoom();
    const GdkRectangle at{static_cast<int>(std::lround(anchor.x * z)), static_cast<int>(std::lround(anchor.y * z)), 1, 1};
    gtk_popover_set_pointing_to(GTK_POPOVER(popover), &at);
    g_signal_connect(popover, "closed", G_CALLBACK(closed), pending);
    gtk_popover_popup(GTK_POPOVER(popover));
}

} // namespace st::ui::nativemenu
