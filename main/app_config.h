#pragma once

#include <stdbool.h>
#include <stdint.h>

// Include sensitive credentials (Wi-Fi, Google Home IP, API URLs)
#if __has_include("secrets.h")
    #include "secrets.h"
#else
    #error "secrets.h not found! Please copy 'main/secrets.example.h' to 'main/secrets.h' and fill in your credentials."
#endif

// Wi-Fi Operational Settings
#define CONFIG_WIFI_MAXIMUM_RETRY   5

// Experimental Wi-Fi CSI Motion Sensor (1 = enabled, 0 = disabled)
#define CONFIG_CSI_EXPERIMENT_ENABLED   0
#define CONFIG_CSI_PING_INTERVAL_MS     250   // 4 Hz probe packets to gateway (lower power/heat)
#define CONFIG_CSI_GRAPH_BUFFER_SIZE    120   // 120 seconds @ 1s resolution
#define CONFIG_CSI_LONG_BUFFER_SIZE     1440  // 1440 minutes = 24 hours @ 1-min resolution
#define CONFIG_CSI_DEFAULT_THRESHOLD    5.0f  // Default motion detection threshold
#define CONFIG_CSI_HOLD_SEC             5     // Hold motion-detected state for N seconds

// NTP Configuration
#define CONFIG_NTP_SERVER           "pool.ntp.org"
#define CONFIG_TIMEZONE_JST         "JST-9"

// Google Home Port
#define CONFIG_GOOGLE_HOME_PORT     8009

// Notification Mode (1 = ESP32-C3 Matter Bridge POST /api/announce, 0 = Direct CastV2)
#define CONFIG_USE_MATTER_BRIDGE    1
#ifndef CONFIG_MATTER_ANNOUNCE_URL
    #define CONFIG_MATTER_ANNOUNCE_URL "http://esp32-switchbot.local/api/announce"
#endif

// Local HTTP Server Port (for serving MP3 audio)
#define CONFIG_LOCAL_HTTP_PORT      80

// Weather / Outdoor Data Polling
#define CONFIG_DATA_POLL_INTERVAL_SEC   300   // 5 minutes
#define CONFIG_HISTORY_BUFFER_SIZE      6     // 6 samples * 5min = 30min trend
#define CONFIG_GRAPH_BUFFER_SIZE        288   // 288 samples * 5min = 24 hours RAM ring buffer

// Cooldown & Time of Day Restrictions
#define CONFIG_ANNOUNCE_COOLDOWN_SEC    3600  // 1 hour cooldown between announcements
#define CONFIG_QUIET_HOUR_START         22    // 22:00 ~ 07:00 quiet time
#define CONFIG_QUIET_HOUR_END           7

// Light Level (Lux) Thresholds (Based on actual environment: <=150 lx is dim)
#define CONFIG_LUX_DIM_THRESHOLD            150.0f // 室内が薄暗くなる基準照度
#define CONFIG_LUX_WINTER_OPEN_MIN          180.0f // 冬の朝: 採光が有効になる照度
#define CONFIG_LUX_WINTER_CLOSE_THRESHOLD   150.0f // 冬の夕方: 薄暗くなり断熱が必要になる照度
#define CONFIG_LUX_WINTER_CLOSE_PRE_MAX     450.0f // 冬の先読み閉めを許可する照度上限（昼間の高照度誤爆防止）
#define CONFIG_WINTER_CURTAIN_PRE_HOUR      15     // 15時以降は「冬・採光（開）」を抑止し、下降傾向での先読み閉めを許可
#define CONFIG_LUX_SUMMER_HOT_CLOSE         1000.0f// 夏の昼: 強い直射日光（遮熱）
#define CONFIG_LUX_SUMMER_COOL_OPEN         150.0f // 夏の夕〜夜: 日射消失（排熱）

// Temperature & Seasonal Thresholds
#define CONFIG_TEMP_WINTER_SEASON_MAX       18.0f  // 18℃未満は暖房/冬プロファイル
#define CONFIG_TEMP_SUMMER_SEASON_MIN       24.0f  // 24℃以上は冷房/夏プロファイル

// Season Calendar Definitions (1〜12月)
#define CONFIG_SEASON_SUMMER_START_MONTH    6   // 6月 (夏季冷房期開始)
#define CONFIG_SEASON_SUMMER_END_MONTH      9   // 9月 (夏季冷房期終了)
#define CONFIG_SEASON_AUTUMN_VENT_END_MONTH 10  // 10月 (秋の夕涼み換気終了)
#define CONFIG_SEASON_WINTER_START_MONTH    11  // 11月 (冬春暖房・採光期開始)
#define CONFIG_SEASON_WINTER_END_MONTH      4   // 4月 (冬春暖房・採光期終了)

// Midday Peak Ventilation Settings (冬〜春 日中換気: 11:00〜14:00, 照度>=300lx, 外気温>=20℃, 1日1回限定)
#define CONFIG_VENT_HOUR_START              11     // 11:00
#define CONFIG_VENT_HOUR_END                14     // 14:00
#define CONFIG_LUX_MIDDAY_VENT_MIN          300.0f // 日照基準 (300 lx以上: 室内が十分に明るいレベル)
#define CONFIG_TEMP_MIDDAY_VENT_MIN         20.0f  // 外気温基準 (20.0℃以上)

// Winter Window Close Settings (冬春 窓閉め: 窓OPEN時、室温<=20℃ または (外気温+3℃)<室温、または16:00以降, 1日1回限定)
#define CONFIG_WINTER_CLOSE_ROOM_TEMP_MIN   20.0f  // 室温が20℃以下になったら閉める
#define CONFIG_WINTER_CLOSE_TEMP_DIFF       3.0f   // (外気 + 3.0℃) < 室温 で冷え込み判定
#define CONFIG_WINTER_CLOSE_HOUR_LATE       16     // 16:00以降は冷え込み防止のため窓閉め

// Night Purge Window Open Settings (夏〜秋 夕涼み・ナイトパージ: 17:00〜21:00, 室温>=25℃, 外気温<室温-2℃, 外気温>=19℃, 1日1回限定)
#define CONFIG_NIGHT_PURGE_HOUR_START       17     // 17:00
#define CONFIG_NIGHT_PURGE_HOUR_END         21     // 21:00
#define CONFIG_TEMP_NIGHT_PURGE_ROOM_MIN    25.0f  // 室温 >= 25℃
#define CONFIG_TEMP_NIGHT_PURGE_OUT_MIN     19.0f  // 外気温 >= 19℃（冷えすぎない快適域）
#define CONFIG_TEMP_NIGHT_PURGE_DIFF_MIN    2.0f   // 室温 - 外気温 > 2.0℃ (外気温 < 室温 - 2℃)

// Morning Window Close Settings (夏の朝 外気逆転・窓閉め: 06:00〜11:00, 外気温 >= 室温のクロスオーバー検知, 1日1回限定)
#define CONFIG_MORNING_CLOSE_HOUR_START     6      // 06:00
#define CONFIG_MORNING_CLOSE_HOUR_END       11     // 11:00
#define CONFIG_TEMP_MORNING_CLOSE_ROOM_MIN  20.0f  // 温暖期の朝であることを担保（室温 >= 20℃）

// Onboard LED Settings (ESP32-S3 SuperMini has blue LED on GPIO 8, Active-Low: 1 = OFF)
#define CONFIG_ONBOARD_LED_GPIO             8
#define CONFIG_ONBOARD_LED_OFF_LEVEL        1

// Audio file paths (served at http://<IP>/<filename>.mp3)
#define AUDIO_WINTER_LIGHT_OPEN_PATH    "/win_open.mp3"
#define AUDIO_WINTER_COLD_CLOSE_PATH    "/win_close.mp3"
#define AUDIO_SUMMER_HOT_CLOSE_PATH     "/sum_close.mp3"
#define AUDIO_SUMMER_COOL_OPEN_PATH     "/sum_open.mp3"
#define AUDIO_MIDDAY_VENT_PATH          "/mid_vent.mp3"
#define AUDIO_WINTER_WINDOW_CLOSE_PATH  "/win_vent_close.mp3"
#define AUDIO_NIGHT_PURGE_PATH          "/night_purge.mp3"
#define AUDIO_MORNING_CLOSE_PATH        "/morning_close.mp3"
#define AUDIO_TEST_PATH                 "/test.mp3"

