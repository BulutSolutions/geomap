# Third-party notices

The [MIT License](LICENSE) applies to original GeoMap application code. Third-party materials retain their own terms. Keep the applicable copyright and license notices with redistributed copies.

## Satellite imagery

The default service uses GOES-18 and GOES-19 imagery from the [NOAA/NESDIS Center for Satellite Applications and Research (STAR)](https://www.star.nesdis.noaa.gov/GOES/index.php). **GeoColor by CIRA/NOAA.** CIRA is the Cooperative Institute for Research in the Atmosphere at Colorado State University.

The README, animated walkthrough and MP4 show GeoMap’s emulator using these products.

| Capture | Source |
| --- | --- |
| Earth (East) | [GOES-19 ABI full disk, GeoColor](https://www.star.nesdis.noaa.gov/GOES/fulldisk_band.php?band=GEOCOLOR&length=12&sat=G19) |
| Sun (He304) | [GOES-19 Solar Ultraviolet Imager, He304](https://www.star.nesdis.noaa.gov/goes/SUVI_band.php?band=He304&length=60&sat=G19) |

GeoMap resizes and palette-encodes the frames for the display. The emulator adds controls and a simulated clock. The demo includes captions and touch indicators. These captures do not represent current conditions. When sharing them, credit the NOAA/NESDIS Center for Satellite Applications and Research (STAR) and credit CIRA/NOAA for GeoColor.

The images and alerts are for information only. They may be delayed, changed or unavailable. Do not use them for operational forecasting, emergency response or safety decisions. No agency endorsement is implied. See the [STAR conditions of use and disclaimer](https://www.star.nesdis.noaa.gov/star/productdisclaimer.php).

## Weather and space weather

The default service may include weather headlines from the [U.S. National Weather Service](https://www.weather.gov/) and summaries based on [NOAA Space Weather Prediction Center alerts](https://services.swpc.noaa.gov/products/alerts.json). GeoMap filters and may shorten messages for the display. These summaries are unofficial. GeoMap claims no copyright in U.S. government data. See the [NWS data use policy](https://www.weather.gov/index.php/disclaimer).

## Embedded resources

- The [Bruno Ace SC](licenses/font-brunoacesc.txt) and [Doto](licenses/font-doto.txt) glyph subsets in `src/fonts/` were converted to LVGL bitmap data. They remain under the SIL Open Font License 1.1.
- The three [Google Material Symbols Outlined](https://developers.google.com/fonts/docs/material_symbols) files in `src/icons/` contain glyphs selected and converted to LVGL bitmap data at 24, 32 and 48 pixels. They are distributed under the [Apache License 2.0](licenses/material-symbols.txt).
- LVGL supplies [Montserrat](licenses/font-montserrat.txt) and [Font Awesome Free](licenses/font-awesome.txt) glyphs. The font files are covered by the SIL Open Font License 1.1.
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
