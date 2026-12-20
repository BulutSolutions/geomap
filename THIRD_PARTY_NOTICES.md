# Third-party notices

## Satellite imagery

GeoMap displays NOAA GOES imagery supplied by the configured service. GeoColor is credited to CIRA and NOAA. See the [NOAA GOES product page](https://www.star.nesdis.noaa.gov/GOES/fulldisk_band.php?band=GEOCOLOR&dim=0&length=150&sat=G16). Satellite images and alert feeds are external data. The application license covers original code only. No agency endorsement is implied.

## Embedded resources

- The included bitmap font subsets use [Bruno Ace SC](licenses/font-brunoacesc.txt), [Doto](licenses/font-doto.txt) and [Orbitron](licenses/font-orbitron.txt) under the SIL Open Font License. The icon subsets use [Font Awesome](licenses/font-awesome.txt) and [Material Symbols](licenses/material-symbols.txt). Subsets were converted to LVGL font data.
- The [time zone table](src/hande_tz_db.h) is derived from [IANA tzdata](https://www.iana.org/time-zones) 2026f. The generated file describes conversion limits.
- The satellite transport includes public ISRG, Google Trust Services and SSL.com trust anchors.

## Build dependencies

| Component | License or notices |
| --- | --- |
| Arduino core for ESP32 | [LGPL](licenses/arduino-esp32.txt) |
| ESP-IDF and Espressif Wi-Fi | [ESP-IDF](licenses/esp-idf-apache.txt), [Wi-Fi](licenses/esp32-wifi-lib.txt) |
| LVGL 9.5.0 | [MIT](licenses/lvgl.txt) |
| ArduinoJson 7.0.3 | [MIT](licenses/arduinojson.txt) |
| Arduino GFX 1.4.9 | [BSD](licenses/arduino_gfx.txt) |
| SensorLib 0.3.3 and XPowersLib 0.2.9 | [SensorLib](licenses/sensorlib.txt), [XPowersLib](licenses/xpowerslib.txt) |
| LVGL fonts and rendering | [Montserrat](licenses/font-montserrat.txt), [Font Awesome](licenses/font-awesome.txt), [QR Code generator](licenses/qrcodegen.txt) |
| Filesystem | [esp_littlefs](licenses/esp_littlefs.txt), [littlefs](licenses/littlefs.txt) |
| Runtime and networking | [FreeRTOS](licenses/freertos.txt), [lwIP](licenses/lwip.txt), [Mbed TLS](licenses/mbedtls.txt), [wpa_supplicant](licenses/wpa_supplicant.txt), [Newlib](licenses/newlib.txt), [TLSF](licenses/tlsf.txt), [Xtensa](licenses/xtensa.txt) |

Rebuild from source with PlatformIO to relink with modified libraries. See the [build instructions](README.md#build).
