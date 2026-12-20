#pragma once
#include <stdint.h>

void wifi_init();
void wifi_process();
bool wifi_is_connected();
bool wifi_is_powered_off();
bool wifi_is_intentionally_off();
int32_t wifi_get_rssi();
const char* wifi_get_ssid();
const char* wifi_get_ip_str();
bool wifi_has_saved_credentials();
bool wifi_try_saved_credentials();
bool wifi_power_off();
bool wifi_power_on(bool background = false);
bool wifi_setup_active();
void wifi_setup_tick();
void wifi_request_setup();
