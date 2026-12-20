#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "ui_settings_model.h"

// GeoMap's settings on the shared Settings screen (core/src/hande_settings.cpp).
// This file only describes GeoMap's rows; storage stays in ui_settings_model (NVS "gm_ui_settings") and theme.cpp.

typedef void (*ui_settings_hook_t)();

void ui_settings_init();
// on_open: GeoMap enters settings mode (pause HUD timers, abort downloads); on_close: leaves it.
void ui_settings_set_hooks(ui_settings_hook_t on_open, ui_settings_hook_t on_close);
void ui_settings_open();
void ui_settings_close();
bool ui_settings_is_open();
void ui_settings_update(uint32_t now_ms);
// Current theme primary as 0xRRGGBB (the Settings accent).
uint32_t ui_settings_accent();
