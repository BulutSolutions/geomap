#pragma once
#include <stdint.h>
#include <time.h>

// The RTC holds UTC. The satellite catalog supplies the IANA zone.
void hande_time_begin();
void hande_time_migrate_offset(int32_t utc_offset_s);
void hande_time_on_wifi_up();
void hande_time_set_from_catalog(int64_t utc_s, const char* zone);
void hande_time_loop();
bool hande_time_valid();
bool hande_time_zone_known();
bool hande_time_local(struct tm* out);
bool hande_time_local_at(time_t utc, struct tm* out);
uint32_t hande_time_changes();
