#pragma once

// GeoMap's side of the shared System Menu (hande_system_menu.h): the
// app name, accent, reset text and hooks. LVGL thread only (loopTask, core 1).

// Builds the menu. Call once from setup(), after ui_init().
void geomap_system_menu_init();

// Keeps the accent in step with the theme, then runs hande_system_menu_tick().
// Call on every pass of the LVGL loop, before lv_timer_handler().
void geomap_system_menu_tick();

// True while the menu is open (between its on_open and on_close hooks): the
// satellite playback stays paused underneath.
bool geomap_system_menu_paused();
