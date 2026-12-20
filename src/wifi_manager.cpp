#include "wifi_manager.h"
#include "wifi_setup.h"
#include "hande_time.h"
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_partition.h>
#include <esp_wifi.h>
#include <atomic>

char GEOMAP_WORKER_URL[service::capacity] = "https://orbital-frames.pages.dev/";
namespace {
service::Config cfg{};  // Immutable after startup. Changes take effect on restart.
SemaphoreHandle_t radio;
std::atomic<bool> intentional_off{false}, connected{false};
std::atomic<int32_t> rssi_snapshot{0};
unsigned current = 0;
uint32_t retry_ms = 0;
char ip[20] = {};
struct RadioLock {
    bool held;
    explicit RadioLock(uint32_t wait = 0)
        : held(radio && xSemaphoreTake(radio, pdMS_TO_TICKS(wait)) == pdTRUE) {}
    ~RadioLock() { if (held) xSemaphoreGive(radio); }
};
void online() {
    hande_time_on_wifi_up();
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    connected = true;
}
bool begin_network(unsigned index) {
    if (index >= cfg.networks.count || !WiFi.mode(WIFI_STA)) return false;
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false,false);
    const auto& net = cfg.networks.entries[index];
    current = index;
    retry_ms = millis();
    WiFi.begin(net.ssid, net.password);
    return true;
}
bool connect_saved() {
    if (WiFi.status()==WL_CONNECTED) {
        if (!connected) online();
        return true;
    }
    connected = false;
    const unsigned first = current;
    for (unsigned i=0; i<cfg.networks.count; ++i) {
        if (!begin_network((first+i)%cfg.networks.count)) break;
        // Called only by network tasks on core 0.
        while (millis()-retry_ms < (cfg.networks.count==1 ? 9000u : 5000u)) {
            if (WiFi.status()==WL_CONNECTED) { online(); return true; }
            delay(100);
        }
    }
    return false;
}
}

void wifi_init() {
    radio = xSemaphoreCreateMutex();
    WiFi.persistent(false);
    bool setup = false;
    Preferences p;
    if (p.begin("gm_config",false)) {
        setup = p.getBool("setup",false);
        if (setup) p.remove("setup");
        if (p.getBytesLength("settings") == sizeof(cfg)) p.getBytes("settings",&cfg,sizeof(cfg));
        p.end();
    }
    if (!service::valid(cfg)) { cfg={}; cfg.networks.version=1; }
    // The optional service address is a separate local data partition.
    char seed[4+service::capacity] = {};
    auto part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                              static_cast<esp_partition_subtype_t>(0x40),"service");
    if (part && esp_partition_read(part,0,seed,sizeof(seed))==ESP_OK) {
        service::read_seed(seed,sizeof(seed),GEOMAP_WORKER_URL);
    }
    if (cfg.address[0]) strcpy(GEOMAP_WORKER_URL,cfg.address);
    if (setup || !cfg.networks.count || !GEOMAP_WORKER_URL[0]) wifi_setup_begin(cfg,service::valid_address(GEOMAP_WORKER_URL));
}
void wifi_request_setup() {
    Preferences p;
    if (!p.begin("gm_config",false)) return;
    const bool saved = p.putBool("setup",true)==1;
    p.end();
    if (saved) ESP.restart();
}
void wifi_process() {
    RadioLock lock;
    if (!lock.held || intentional_off || !cfg.networks.count) return;
    if (WiFi.status()==WL_CONNECTED) {
        if (!connected) online();
    } else {
        if (connected.exchange(false)) retry_ms = millis();
        if (millis()-retry_ms >= 15000) begin_network((current+1)%cfg.networks.count);
    }
}
bool wifi_is_connected() {
    RadioLock lock;
    return lock.held ? WiFi.status()==WL_CONNECTED : connected.load();
}
bool wifi_is_powered_off() {
    RadioLock lock;
    return lock.held ? WiFi.getMode()==WIFI_OFF : intentional_off.load();
}
bool wifi_is_intentionally_off() { return intentional_off; }
int32_t wifi_get_rssi() {
    RadioLock lock;
    if (lock.held) rssi_snapshot = (WiFi.status()==WL_CONNECTED) ? WiFi.RSSI() : 0;
    return rssi_snapshot;
}
const char* wifi_get_ssid() {
    RadioLock lock;
    return lock.held && connected ? cfg.networks.entries[current].ssid : "";
}
const char* wifi_get_ip_str() {
    RadioLock lock;
    if (!lock.held || !connected) return "";
    const IPAddress addr = WiFi.localIP();
    snprintf(ip,sizeof(ip),"%u.%u.%u.%u",addr[0],addr[1],addr[2],addr[3]);
    return ip;
}
bool wifi_has_saved_credentials() { return cfg.networks.count > 0; }
bool wifi_try_saved_credentials() { return wifi_power_on(); }
bool wifi_power_on(bool) {
    RadioLock lock(100);
    if (!lock.held) return false;
    intentional_off = false;
    return connect_saved();
}
bool wifi_power_off() {
    RadioLock lock(100);
    if (!lock.held) return false;
    WiFi.disconnect(true,false);
    if (!WiFi.mode(WIFI_OFF)) return false;
    connected = false;
    intentional_off = true;
    return true;
}
