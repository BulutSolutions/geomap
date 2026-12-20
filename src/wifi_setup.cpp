#include "wifi_setup.h"
#include "wifi_manager.h"
#include "hande_time.h"
#include <Arduino.h>
#include <WebServer.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_system.h>
#include <lvgl.h>
#include <atomic>

namespace {
constexpr uint32_t duration_ms = 10u*60u*1000u;
WebServer* server = nullptr;
service::Config profile{};
bool has_preset = false, setup_mode = false;
char nonce[33];
uint32_t started = 0;
std::atomic<bool> ended{false}, saved{false};
lv_obj_t* screen = nullptr;

const char page[] PROGMEM = R"html(<!doctype html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>GeoMap setup</title>
<style>
*{box-sizing:border-box}body{margin:0 auto;max-width:30rem;background:#08141e;color:#effaff;font:17px/1.5 system-ui;padding:2rem 1.25rem}
h1{margin:.2em 0;font-size:2rem}p{color:#c2d5de}label,summary{display:block;margin:1.1rem 0 .25rem}
input,button,select{display:block;width:100%;border-radius:.7rem;padding:.8rem;font:inherit;color:inherit;border:1px solid #476375;background:#112939}
button{margin:1.4rem 0;background:#60ddfc;color:#08141e;font-weight:bold;border:0}
details{margin:1rem 0}summary{color:#60ddfc;cursor:pointer}small{color:#a1bdcb}
</style></head><body><small>GEOMAP &nbsp; / &nbsp; LOCAL SETUP</small>
<h1>Connect your display</h1><p>Use a 2.4 GHz network. Your settings stay on the display.</p>
<form method="post" action="/save" autocomplete="off">
<input type="hidden" name="session" value="@TOKEN@">
<label for="ssid">Network name</label><input id="ssid" name="ssid" maxlength="32" autocapitalize="none" spellcheck="false">
<label for="password">Wi-Fi password</label><input type="password" name="password" id="password" maxlength="64" autocomplete="new-password">
<small>Leave empty for an open network.</small>
<label for="mode">Network settings</label><select id="mode" name="mode">
<option value="save">Add or update a network</option>
<option value="remove">Forget this network</option>
<option value="keep">Keep saved networks</option></select>
<details @OPEN@><summary>Satellite service</summary>
<p>@HINT@</p><label for="address">Service URL</label>
<input type="url" id="address" name="address" maxlength="190" placeholder="https://your-service.example/" autocapitalize="none" spellcheck="false">
</details><button>Save and restart</button></form>
<small>Up to five networks. No account required. The satellite service sees your public IP address when downloading imagery and local alerts.</small>
</body></html>)html";

void send(int code, const char* type, const String& body) {
    server->sendHeader("Cache-Control","no-store");
    server->sendHeader("Content-Security-Policy","default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'");
    server->send(code,type,body);
}
void reply(int code, const char* text) { send(code,"text/plain; charset=utf-8",text); }
bool local_host() {
    const String host=server->hostHeader();
    return host=="192.168.4.1" || host=="192.168.4.1:80";
}
void home() {
    if (!local_host()) return reply(400,"Open http://192.168.4.1/");
    String html(page);
    html.replace("@TOKEN@",nonce);
    const bool ready = profile.address[0] || has_preset;
    html.replace("@OPEN@",ready ? "" : "open");
    html.replace("@HINT@",ready ? "A service is configured. Leave blank to keep it." :
                 "Enter the HTTPS root address of a compatible GeoMap service.");
    send(200,"text/html; charset=utf-8",html);
}
void save() {
    if (!local_host() || server->arg("session")!=nonce || millis()-started>=duration_ms)
        return reply(403,"Open the setup page again.");
    const String ssid=server->arg("ssid"), password=server->arg("password"), mode=server->arg("mode");
    String address=server->arg("address");
    if (ssid.length()!=strlen(ssid.c_str()) || password.length()!=strlen(password.c_str()) ||
        address.length()!=strlen(address.c_str())) return reply(400,"Invalid input.");
    service::Config next=profile;
    if (mode=="save" || mode=="remove") {
        bool remove=mode=="remove";
        if (!networks::edit(next.networks,ssid.c_str(),remove ? "" : password.c_str(),remove))
            return reply(400,"Check the network name, password and five-network limit. Go back and try again.");
    } else if (mode!="keep") return reply(400,"Invalid selection.");
    if (address.length()) {
        if (!address.endsWith("/")) address+="/";
        if (!service::valid_address(address.c_str())) return reply(400,"Use an HTTPS host without a path, password or query.");
        memset(next.address,0,sizeof(next.address));
        strcpy(next.address,address.c_str());
    }
    if (!has_preset && !next.address[0]) return reply(400,"A satellite service address is required.");
    Preferences p;
    if (!service::valid(next) || !p.begin("gm_config",false)) return reply(500,"Storage unavailable.");
    const bool ok=p.putBytes("settings",&next,sizeof(next))==sizeof(next);
    p.end();
    if (!ok) return reply(500,"Settings could not be saved.");
    reply(200,next.networks.count ? "Saved. GeoMap will restart and try your network. Reconnect your phone to Wi-Fi." :
          "No networks remain. Join the new GeoMap setup network after restart.");
    saved=true;
}
void serve(void*) {
    while (millis()-started<duration_ms && !saved) {
        server->handleClient();
        delay(4);
    }
    if (saved) delay(900);
    server->stop();
    WiFi.softAPdisconnect(true);
    if (saved) ESP.restart();
    ended=true;
    vTaskDelete(nullptr);
}
void label(const char* text,int y,const lv_font_t* font,uint32_t color) {
    auto* l=lv_label_create(screen);
    lv_label_set_text(l,text);
    lv_obj_set_style_text_color(l,lv_color_hex(color),0);
    lv_obj_set_style_text_font(l,font,0);
    lv_obj_align(l,LV_ALIGN_TOP_MID,0,y);
}
void retry(const char* reason) {
    lv_obj_clean(screen);
    label(reason,148,&lv_font_montserrat_20,0xffffff);
    auto* button=lv_button_create(screen);
    lv_obj_set_size(button,220,60);
    lv_obj_align(button,LV_ALIGN_CENTER,0,20);
    lv_obj_set_style_bg_color(button,lv_color_hex(0x00d8ff),0);
    auto* text=lv_label_create(button);
    lv_label_set_text(text,"Restart setup");
    lv_obj_set_style_text_font(text,&lv_font_montserrat_20,0);
    lv_obj_set_style_text_color(text,lv_color_black(),0);
    lv_obj_center(text);
    lv_obj_add_event_cb(button,[](lv_event_t*) {wifi_request_setup();}, LV_EVENT_CLICKED,nullptr);
}
}

bool wifi_setup_active() { return setup_mode; }
void wifi_setup_begin(const service::Config& cfg, bool preset) {
    profile=cfg;
    has_preset=preset;
    setup_mode=true;
    screen=lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(screen,lv_color_black(),0);
    lv_obj_remove_flag(screen,LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(screen);
    char ssid[24], pass[15];
    if (!WiFi.mode(WIFI_AP)) return retry("Wi-Fi unavailable");
    snprintf(ssid,sizeof(ssid),"GeoMap-%04X",unsigned(esp_random()&0xffffu));
    for (size_t i=0;i<sizeof(pass)-1;++i) pass[i]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[esp_random()%32];
    pass[sizeof(pass)-1]=0;
    for (size_t i=0;i<32;++i) nonce[i]="0123456789abcdef"[esp_random()%16];
    nonce[32]=0;
    if (!WiFi.softAP(ssid,pass,6,false,1)) return retry("Could not start Wi-Fi");
    static WebServer portal(80);
    server=&portal;
    server->on("/",HTTP_GET,home);
    server->on("/save",HTTP_POST,save);
    server->onNotFound([] {reply(404,"Open http://192.168.4.1/");});
    server->begin();
    started=millis();
    if (xTaskCreatePinnedToCore(serve,"Setup",8192,nullptr,1,nullptr,0)!=pdPASS) {
        server->stop();
        WiFi.softAPdisconnect(true);
        return retry("Setup unavailable");
    }
    label("Wi-Fi setup",28,&lv_font_montserrat_24,0x00d8ff);
    label("1   Scan to join the setup network",70,&lv_font_montserrat_18,0xd0d7de);
    auto* qr=lv_qrcode_create(screen);
    if (qr) {
        lv_qrcode_set_size(qr,194);
        lv_qrcode_set_dark_color(qr,lv_color_black());
        lv_qrcode_set_light_color(qr,lv_color_white());
        lv_qrcode_set_quiet_zone(qr,true);
        char payload[96];
        snprintf(payload,sizeof(payload),"WIFI:T:WPA;S:%s;P:%s;;",ssid,pass);
        lv_qrcode_update(qr,payload,strlen(payload));
        lv_obj_align(qr,LV_ALIGN_TOP_MID,0,104);
    }
    char info[72];
    snprintf(info,sizeof(info),"%s   /   %s",ssid,pass);
    label(info,310,&lv_font_montserrat_16,0xd0d7de);
    label("2   Open in your browser",352,&lv_font_montserrat_18,0xd0d7de);
    label("http://192.168.4.1/",382,&lv_font_montserrat_24,0x00d8ff);
    label("Expires in 10 min",426,&lv_font_montserrat_16,0x9da7b5);
    Serial.println("[SETUP] Local setup ready");
}
void wifi_setup_tick() {
    if (ended.exchange(false)) retry("Setup expired");
}
