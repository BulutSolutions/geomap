#pragma once

// --- Waveshare ESP32-S3-Touch-AMOLED-2.16 CONFIG ---

// Power Management (AXP2101)
#define XPOWERS_CHIP_AXP2101

// 1. Display Pins (CO5300 Driver / QSPI)
#define TFT_CS    12
#define TFT_SCK   38
#define TFT_D0    4
#define TFT_D1    5
#define TFT_D2    6
#define TFT_D3    7
#define TFT_RES   39

// 2. Touch Pins (CST9220) - Waveshare 2.16" AMOLED
#define TOUCH_SDA 15
#define TOUCH_SCL 14
#define TOUCH_INT 11
#define TOUCH_RST 40

// 3. SD Card Pins (SPI mode)
#define SD_MOSI  1
#define SD_SCK   2
#define SD_MISO  3
#define SD_CS    41

// 4. GPS Module Pins (LC76GABMD)
#define GPS_RX    18
#define GPS_TX    17
#define GPS_BAUD  9600

// 4b. WiFi Settings
#define WIFI_CONNECT_TIMEOUT  10              // seconds

// 5. Audio Pins (ES8311 Codec via I2S)
#define I2S_MCLK  42
#define I2S_SCLK  9
#define I2S_LRCK  45
#define I2S_DOUT  10
#define I2S_DIN   8
#define PA_CTRL   46

// 6. Board Settings
#define UI_REF_WIDTH 466
#define UI_REF_HEIGHT 466
#define UI_VIEW_SIZE 456
#define TOUCH_I2C_CLOCK_HZ 100000
