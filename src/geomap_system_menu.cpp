#include "geomap_system_menu.h"

#include "factory_reset.h"
#include "hande_system_menu.h"

#include "theme.h"
#include "ui_display.h"

namespace {

bool s_paused = false;
uint32_t s_accent = 0;

void on_open() { s_paused = true; }

void on_close() {
    s_paused = false;
    ui_restore_display_brightness();
}

}  // namespace

void geomap_system_menu_init() {
    s_accent = theme_get()->primary;
    HandeSystemMenuConfig config{};
    config.app_name = "GeoMap";
    config.accent = s_accent;
    config.reset_text =
        "Clears settings, Wi-Fi networks,\n"
        "alerts and cached imagery.\n"
        "SD files stay.";
    config.factory_reset = geomap_factory_reset;
    config.wake_display = ui_wake_display;
    config.on_open = on_open;
    config.on_close = on_close;
    hande_system_menu_init(config);
}

void geomap_system_menu_tick() {
    const uint32_t accent = theme_get()->primary;
    if (accent != s_accent) {
        s_accent = accent;
        hande_system_menu_set_accent(accent);
    }
    hande_system_menu_tick();
}

bool geomap_system_menu_paused() { return s_paused; }
