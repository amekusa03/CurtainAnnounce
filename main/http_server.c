#include "http_server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "spiffs_storage.h"
#include "app_config.h"
#include "wifi_manager.h"
#include "cast_client.h"
#include "announce_history.h"
#include "thermal_logic.h"
#include "csi_sensor.h"

static const char *TAG = "HTTP_SERVER";
static httpd_handle_t s_server = NULL;

#define SCRATCH_BUFSIZE 1024

static bool s_cast_in_progress = false;

// Task to play test audio on Google Home without blocking HTTP server
static void test_cast_task(void *pvParameters)
{
    char media_url[256];
    snprintf(media_url, sizeof(media_url), "http://%s%s",
             wifi_manager_get_ip_str(), AUDIO_TEST_PATH);

    ESP_LOGI(TAG, "Triggering test cast to %s: %s", CONFIG_GOOGLE_HOME_IP, media_url);
    esp_err_t res = cast_client_play_url(CONFIG_GOOGLE_HOME_IP, CONFIG_GOOGLE_HOME_PORT, media_url);

    climate_sample_t latest;
    bool has_sample = thermal_logic_get_latest_sample(&latest);
    float out_t = has_sample ? latest.outdoor_temp : 0.0f;
    float in_t = has_sample ? latest.indoor_temp : 0.0f;
    float lx = has_sample ? latest.lux : 0.0f;

    announce_history_add("テスト再生",
                         res == ESP_OK ? "Web管理画面よりテスト実行 (再生成功)" : "Web管理画面よりテスト実行 (接続失敗)",
                         out_t, in_t, lx, res == ESP_OK);

    s_cast_in_progress = false;
    vTaskDelete(NULL);
}

// Handler to trigger Google Home Cast
static esp_err_t test_cast_handler(httpd_req_t *req)
{
    if (s_cast_in_progress) {
        const char *resp = "{\"status\":\"busy\",\"message\":\"Cast already in progress\"}";
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, resp, strlen(resp));
        return ESP_OK;
    }
    s_cast_in_progress = true;
    xTaskCreate(test_cast_task, "test_cast_task", 16384, NULL, 5, NULL);
    const char *resp = "{\"status\":\"ok\",\"message\":\"Test cast requested\"}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

// Handler for /api/status
static esp_err_t status_api_handler(httpd_req_t *req)
{
    climate_sample_t latest;
    bool has_sample = thermal_logic_get_latest_sample(&latest);
    curtain_state_t c_state = thermal_logic_get_curtain_state();
    window_state_t w_state = thermal_logic_get_window_state();

    const char *c_state_str = thermal_logic_curtain_state_to_str(c_state);
    const char *w_state_str = thermal_logic_window_state_to_str(w_state);

    char resp[450];
    snprintf(resp, sizeof(resp),
        "{\"curtain_state\":\"%s\",\"window_state\":\"%s\",\"outdoor_temp\":%.1f,\"indoor_temp\":%.1f,\"lux\":%.1f,\"has_sample\":%s}",
        c_state_str,
        w_state_str,
        has_sample ? latest.outdoor_temp : 0.0f,
        has_sample ? latest.indoor_temp : 0.0f,
        has_sample ? latest.lux : 0.0f,
        has_sample ? "true" : "false"
    );

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

// Handler for /api/history
static esp_err_t history_api_handler(httpd_req_t *req)
{
    announce_history_item_t *items = (announce_history_item_t *)malloc(sizeof(announce_history_item_t) * ANNOUNCE_HISTORY_MAX_ENTRIES);
    if (!items) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int count = announce_history_get_items(items, ANNOUNCE_HISTORY_MAX_ENTRIES);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send_chunk(req, "[", 1);

    char item_buf[512];
    for (int i = 0; i < count; i++) {
        int len = snprintf(item_buf, sizeof(item_buf),
            "%s{\"time\":\"%s\",\"action\":\"%s\",\"detail\":\"%s\",\"out_temp\":%.1f,\"in_temp\":%.1f,\"lux\":%.1f,\"success\":%s}",
            (i > 0) ? "," : "",
            items[i].time_str,
            items[i].action_name,
            items[i].detail,
            items[i].outdoor_temp,
            items[i].indoor_temp,
            items[i].lux,
            items[i].success ? "true" : "false"
        );
        httpd_resp_send_chunk(req, item_buf, len);
    }

    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);

    free(items);
    return ESP_OK;
}

// Handler for /api/graph (streaming 24h temperature and lux samples)
static esp_err_t graph_api_handler(httpd_req_t *req)
{
    int count = thermal_logic_get_graph_count();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_send_chunk(req, "[", 1);

    if (count > 0) {
        #define GRAPH_CHUNK_SAMPLES 16
        graph_sample_t chunk_buf[GRAPH_CHUNK_SAMPLES];
        char json_buf[1024];

        int sent = 0;
        while (sent < count) {
            int to_read = count - sent;
            if (to_read > GRAPH_CHUNK_SAMPLES) to_read = GRAPH_CHUNK_SAMPLES;
            int n = thermal_logic_get_graph_samples_range(chunk_buf, sent, to_read);
            if (n <= 0) break;

            int offset = 0;
            for (int i = 0; i < n; i++) {
                int len = snprintf(json_buf + offset, sizeof(json_buf) - offset,
                    "%s{\"t\":%lu,\"out\":%.1f,\"in\":%.1f,\"lx\":%.1f}",
                    (sent + i > 0) ? "," : "",
                    (unsigned long)chunk_buf[i].timestamp,
                    chunk_buf[i].outdoor_temp,
                    chunk_buf[i].indoor_temp,
                    chunk_buf[i].lux);
                if (len > 0) {
                    offset += len;
                }
                if (sizeof(json_buf) - offset < 80) {
                    httpd_resp_send_chunk(req, json_buf, offset);
                    offset = 0;
                }
            }
            if (offset > 0) {
                httpd_resp_send_chunk(req, json_buf, offset);
            }
            sent += n;
        }
    }

    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// Handler for /api/csi (streaming experimental 1s Wi-Fi CSI motion samples)
static esp_err_t csi_api_handler(httpd_req_t *req)
{
    csi_status_t st;
    csi_sensor_get_status(&st);
    int count = csi_sensor_get_graph_count();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");

    char hdr_buf[192];
    int hdr_len = snprintf(hdr_buf, sizeof(hdr_buf),
        "{\"enabled\":%s,\"motion\":%s,\"score\":%.2f,\"threshold\":%.1f,\"rssi\":%d,\"pps\":%u,\"samples\":[",
        st.enabled ? "true" : "false",
        st.motion_detected ? "true" : "false",
        st.current_score,
        st.threshold,
        (int)st.latest_rssi,
        (unsigned)st.latest_pps);
    httpd_resp_send_chunk(req, hdr_buf, hdr_len);

    if (count > 0) {
        #define CSI_CHUNK_SAMPLES 16
        csi_graph_sample_t chunk_buf[CSI_CHUNK_SAMPLES];
        char json_buf[1024];

        int sent = 0;
        while (sent < count) {
            int to_read = count - sent;
            if (to_read > CSI_CHUNK_SAMPLES) to_read = CSI_CHUNK_SAMPLES;
            int n = csi_sensor_get_graph_samples_range(chunk_buf, sent, to_read);
            if (n <= 0) break;

            int offset = 0;
            for (int i = 0; i < n; i++) {
                int len = snprintf(json_buf + offset, sizeof(json_buf) - offset,
                    "%s{\"t\":%lu,\"s\":%.2f,\"p\":%u,\"r\":%d}",
                    (sent + i > 0) ? "," : "",
                    (unsigned long)chunk_buf[i].timestamp,
                    chunk_buf[i].score,
                    (unsigned)chunk_buf[i].pkt_count,
                    (int)chunk_buf[i].rssi);
                if (len > 0) {
                    offset += len;
                }
                if (sizeof(json_buf) - offset < 80) {
                    httpd_resp_send_chunk(req, json_buf, offset);
                    offset = 0;
                }
            }
            if (offset > 0) {
                httpd_resp_send_chunk(req, json_buf, offset);
            }
            sent += n;
        }
    }

    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t csi_threshold_handler(httpd_req_t *req)
{
    char query[64];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val_str[16];
        if (httpd_query_key_value(query, "val", val_str, sizeof(val_str)) == ESP_OK) {
            float val = strtof(val_str, NULL);
            csi_sensor_set_threshold(val);
        }
    }
    csi_status_t st;
    csi_sensor_get_status(&st);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"threshold\":%.1f}", st.threshold);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

static esp_err_t csi_reset_handler(httpd_req_t *req)
{
    csi_sensor_reset();
    const char *resp = "{\"status\":\"ok\"}";
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, resp, strlen(resp));
    return ESP_OK;
}

// Handler for /api/csi_long (streaming up to 24h of 1-minute CSI summaries)
static esp_err_t csi_long_api_handler(httpd_req_t *req)
{
    csi_status_t st;
    csi_sensor_get_status(&st);
    int count = csi_sensor_get_long_count();

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");

    char hdr_buf[64];
    int hdr_len = snprintf(hdr_buf, sizeof(hdr_buf),
        "{\"threshold\":%.1f,\"samples\":[", st.threshold);
    httpd_resp_send_chunk(req, hdr_buf, hdr_len);

    if (count > 0) {
        #define CSI_LONG_CHUNK_SAMPLES 16
        csi_long_sample_t chunk_buf[CSI_LONG_CHUNK_SAMPLES];
        char json_buf[1024];

        int sent = 0;
        while (sent < count) {
            int to_read = count - sent;
            if (to_read > CSI_LONG_CHUNK_SAMPLES) to_read = CSI_LONG_CHUNK_SAMPLES;
            int n = csi_sensor_get_long_samples_range(chunk_buf, sent, to_read);
            if (n <= 0) break;

            int offset = 0;
            for (int i = 0; i < n; i++) {
                int len = snprintf(json_buf + offset, sizeof(json_buf) - offset,
                    "%s{\"t\":%lu,\"a\":%.2f,\"m\":%.2f}",
                    (sent + i > 0) ? "," : "",
                    (unsigned long)chunk_buf[i].timestamp,
                    chunk_buf[i].avg_score,
                    chunk_buf[i].max_score);
                if (len > 0) {
                    offset += len;
                }
                if (sizeof(json_buf) - offset < 80) {
                    httpd_resp_send_chunk(req, json_buf, offset);
                    offset = 0;
                }
            }
            if (offset > 0) {
                httpd_resp_send_chunk(req, json_buf, offset);
            }
            sent += n;
        }
    }

    httpd_resp_send_chunk(req, "]}", 2);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// Root Dashboard Handler
static esp_err_t root_get_handler(httpd_req_t *req)
{
    const char *html =
        "<!DOCTYPE html>"
        "<html lang=\"ja\"><head><meta charset=\"UTF-8\">"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1.0\">"
        "<title>窓とカーテン開閉予測システム</title>"
        "<style>"
        "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;margin:16px;background:#f0f2f5;color:#333;}"
        ".container{max-width:680px;margin:0 auto;}"
        ".card{background:#fff;border-radius:12px;padding:20px;margin-bottom:16px;box-shadow:0 2px 8px rgba(0,0,0,0.06);}"
        "h1{font-size:20px;margin:0 0 12px 0;color:#1a73e8;display:flex;align-items:center;gap:8px;}"
        "h2{font-size:15px;margin:0 0 12px 0;color:#555;border-bottom:1px solid #eee;padding-bottom:6px;}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(120px,1fr));gap:10px;margin-bottom:12px;}"
        ".stat-box{background:#f8f9fa;border-radius:8px;padding:12px;text-align:center;}"
        ".stat-label{font-size:12px;color:#777;margin-bottom:4px;}"
        ".stat-val{font-size:17px;font-weight:bold;color:#1a73e8;}"
        ".btn{background:#1a73e8;color:#fff;border:none;padding:12px 20px;border-radius:8px;font-size:15px;cursor:pointer;width:100%;font-weight:bold;transition:0.2s;}"
        ".btn:hover{background:#1557b0;}"
        "#cast-msg{margin-top:8px;font-size:13px;color:#28a745;display:none;text-align:center;}"
        "table{width:100%;border-collapse:collapse;font-size:13px;margin-top:8px;}"
        "th,td{padding:8px;text-align:left;border-bottom:1px solid #eee;}"
        "th{background:#f8f9fa;color:#666;font-weight:600;}"
        ".badge{display:inline-block;padding:2px 8px;border-radius:12px;font-size:11px;font-weight:bold;}"
        ".badge-ok{background:#e6f4ea;color:#137333;}"
        ".badge-err{background:#fce8e6;color:#c5221f;}"
        ".empty-row{text-align:center;color:#999;padding:16px;}"
        ".audio-item{margin:8px 0;padding:10px;background:#f8f9fa;border-radius:8px;}"
        ".audio-item label{font-weight:bold;display:block;margin-bottom:4px;font-size:13px;}"
        "audio{width:100%;height:32px;}"
        ".chart-header{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px;}"
        ".chart-legend{display:flex;flex-wrap:wrap;justify-content:center;gap:12px;margin-bottom:10px;font-size:12px;color:#555;}"
        ".legend-item{display:flex;align-items:center;gap:5px;}"
        ".dot{width:9px;height:9px;border-radius:50%;display:inline-block;}"
        "#chart-wrap{position:relative;width:100%;min-height:180px;}"
        "#chart-svg{width:100%;height:auto;display:none;user-select:none;touch-action:none;}"
        "#chart-tooltip{position:absolute;display:none;background:rgba(20,25,35,0.92);color:#fff;padding:8px 12px;border-radius:8px;font-size:11px;line-height:1.5;pointer-events:none;z-index:20;box-shadow:0 4px 12px rgba(0,0,0,0.18);}"
        "#csi-wrap{position:relative;width:100%;min-height:160px;}"
        "#csi-svg{width:100%;height:auto;display:none;user-select:none;touch-action:none;}"
        "#csi-tooltip{position:absolute;display:none;background:rgba(20,25,35,0.92);color:#fff;padding:8px 12px;border-radius:8px;font-size:11px;line-height:1.5;pointer-events:none;z-index:20;box-shadow:0 4px 12px rgba(0,0,0,0.18);}"
        "#csi-long-wrap{position:relative;width:100%;min-height:160px;}"
        "#csi-long-svg{width:100%;height:auto;display:none;user-select:none;touch-action:none;}"
        "#csi-long-tooltip{position:absolute;display:none;background:rgba(20,25,35,0.92);color:#fff;padding:8px 12px;border-radius:8px;font-size:11px;line-height:1.5;pointer-events:none;z-index:20;box-shadow:0 4px 12px rgba(0,0,0,0.18);}"
        ".csi-controls{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:10px;margin:8px 0 10px 0;padding:8px 12px;background:#f8f9fa;border-radius:8px;font-size:12px;}"
        ".btn-sm{background:#5f6368;color:#fff;border:none;padding:6px 12px;border-radius:6px;font-size:12px;cursor:pointer;font-weight:bold;}"
        ".btn-sm:hover{background:#44474a;}"
        "</style></head><body>"
        "<div class=\"container\">"
        "<div class=\"card\">"
        "<h1>🏠 窓とカーテン開閉予測システム</h1>"
        "<p style=\"font-size:13px;color:#666;margin:0 0 16px 0;\">Google Home (192.168.11.7) 連携中</p>"
        "<h2>現在ステータス</h2>"
        "<div class=\"grid\">"
        "<div class=\"stat-box\"><div class=\"stat-label\">カーテン状態</div><div class=\"stat-val\" id=\"curtain-state\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">窓 状態</div><div class=\"stat-val\" id=\"window-state\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">外気照度</div><div class=\"stat-val\" id=\"lux-val\">-- lx</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">外気温</div><div class=\"stat-val\" id=\"out-temp-val\">-- ℃</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">室内温度</div><div class=\"stat-val\" id=\"in-temp-val\">-- ℃</div></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<div class=\"chart-header\">"
        "<h2 style=\"margin:0;border:none;padding:0;\">📈 直近24時間 環境グラフ</h2>"
        "<span id=\"chart-info\" style=\"font-size:12px;color:#777;\"></span>"
        "</div>"
        "<div class=\"chart-legend\">"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#ea4335;\"></span>室内温度 [℃]</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#1a73e8;\"></span>外気温 [℃]</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#f9ab00;\"></span>外気照度 [lx] (右軸)</span>"
        "</div>"
        "<div id=\"chart-wrap\">"
        "<div id=\"chart-msg\" style=\"text-align:center;color:#888;padding:40px 0;font-size:13px;\">グラフデータ取得中...</div>"
        "<svg id=\"chart-svg\" viewBox=\"0 0 600 240\"></svg>"
        "<div id=\"chart-tooltip\"></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<div class=\"chart-header\">"
        "<h2 style=\"margin:0;border:none;padding:0;\">📡 Wi-Fi CSI 動き検知（実験・ローカル）</h2>"
        "<span id=\"csi-info\" style=\"font-size:12px;color:#777;\"></span>"
        "</div>"
        "<div class=\"grid\">"
        "<div class=\"stat-box\"><div class=\"stat-label\">検知ステータス</div><div class=\"stat-val\" id=\"csi-state\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">CSI 揺らぎスコア</div><div class=\"stat-val\" id=\"csi-score\">--</div></div>"
        "<div class=\"stat-box\"><div class=\"stat-label\">受信 / RSSI</div><div class=\"stat-val\" id=\"csi-meta\" style=\"font-size:14px;\">--</div></div>"
        "</div>"
        "<div class=\"csi-controls\">"
        "<label style=\"display:flex;align-items:center;gap:8px;\">しきい値: <input id=\"csi-th-range\" type=\"range\" min=\"1\" max=\"25\" step=\"0.5\" value=\"5.0\" oninput=\"onCsiThInput(this.value)\" onchange=\"setCsiThreshold(this.value)\"> <b id=\"csi-th-val\">5.0</b></label>"
        "<button class=\"btn-sm\" onclick=\"resetCsi()\">ベースラインリセット</button>"
        "</div>"
        "<div id=\"csi-wrap\">"
        "<div id=\"csi-msg\" style=\"text-align:center;color:#888;padding:36px 0;font-size:13px;\">CSIデータ待機中...</div>"
        "<svg id=\"csi-svg\" viewBox=\"0 0 600 180\"></svg>"
        "<div id=\"csi-tooltip\"></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<div class=\"chart-header\">"
        "<h2 style=\"margin:0;border:none;padding:0;\">🕒 直近24時間 CSI 履歴（留守中確認用・1分刻み）</h2>"
        "<span id=\"csi-long-info\" style=\"font-size:12px;color:#777;\"></span>"
        "</div>"
        "<div class=\"chart-legend\">"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#0f9d58;\"></span>1分平均</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#f9ab00;\"></span>1分最大ピーク</span>"
        "<span class=\"legend-item\"><span class=\"dot\" style=\"background:#ea4335;\"></span>しきい値</span>"
        "</div>"
        "<div id=\"csi-long-summary\" style=\"font-size:12px;color:#555;text-align:center;margin-bottom:8px;\">集計中...</div>"
        "<div id=\"csi-long-wrap\">"
        "<div id=\"csi-long-msg\" style=\"text-align:center;color:#888;padding:36px 0;font-size:13px;\">1分ごとの履歴収集中（最大24時間保存）...</div>"
        "<svg id=\"csi-long-svg\" viewBox=\"0 0 600 180\"></svg>"
        "<div id=\"csi-long-tooltip\"></div>"
        "</div>"
        "</div>"
        "<div class=\"card\">"
        "<h2>Google Home 動作確認テスト</h2>"
        "<button class=\"btn\" onclick=\"testCast()\">Google Home でテスト音声を再生</button>"
        "<div id=\"cast-msg\">リクエスト送信済み（再生開始までお待ちください）</div>"
        "</div>"
        "<div class=\"card\">"
        "<h2>📢 アナウンス履歴（最新20件）</h2>"
        "<table><thead><tr><th>日時</th><th>内容</th><th>センサー状態</th><th>結果</th></tr></thead>"
        "<tbody id=\"history-body\"><tr><td colspan=\"4\" class=\"empty-row\">履歴を取得中...</td></tr></tbody>"
        "</table>"
        "</div>"
        "<div class=\"card\">"
        "<h2>内蔵音声ファイル一覧（ブラウザ試聴）</h2>"
        "<div class=\"audio-item\"><label>テスト音声 (test.mp3)</label><audio controls preload=\"none\" src=\"/test.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬・採光【カーテン開】(win_open.mp3)</label><audio controls preload=\"none\" src=\"/win_open.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬・断熱【カーテン閉】(win_close.mp3)</label><audio controls preload=\"none\" src=\"/win_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・遮熱【カーテン閉】(sum_close.mp3)</label><audio controls preload=\"none\" src=\"/sum_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・排熱【カーテン開】(sum_open.mp3)</label><audio controls preload=\"none\" src=\"/sum_open.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬春・日中換気【窓開け】(mid_vent.mp3)</label><audio controls preload=\"none\" src=\"/mid_vent.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>冬春・冷え込み【窓閉め】(win_vent_close.mp3)</label><audio controls preload=\"none\" src=\"/win_vent_close.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏秋・夕涼み【窓開け】(night_purge.mp3)</label><audio controls preload=\"none\" src=\"/night_purge.mp3\"></audio></div>"
        "<div class=\"audio-item\"><label>夏・朝の外気逆転【窓閉め】(morning_close.mp3)</label><audio controls preload=\"none\" src=\"/morning_close.mp3\"></audio></div>"
        "</div>"
        "</div>"
        "<script>"
        "let gGraphData=[];"
        "let gCsiData=[];"
        "let gCsiLongData=[];"
        "let gCsiThreshold=5.0;"
        "let gCsiThEditing=false;"
        "function updateStatus(){"
        "  fetch('/api/status').then(r=>r.json()).then(d=>{"
        "    document.getElementById('curtain-state').innerText = d.curtain_state || '--';"
        "    document.getElementById('window-state').innerText = d.window_state || '--';"
        "    document.getElementById('lux-val').innerText = d.has_sample ? d.lux.toFixed(1)+' lx' : '--';"
        "    document.getElementById('out-temp-val').innerText = d.has_sample ? d.outdoor_temp.toFixed(1)+' ℃' : '--';"
        "    document.getElementById('in-temp-val').innerText = d.has_sample ? d.indoor_temp.toFixed(1)+' ℃' : '--';"
        "  }).catch(e=>console.error(e));"
        "}"
        "function updateHistory(){"
        "  fetch('/api/history').then(r=>r.json()).then(data=>{"
        "    const tbody = document.getElementById('history-body');"
        "    if(!data || data.length===0){"
        "      tbody.innerHTML='<tr><td colspan=\"4\" class=\"empty-row\">まだアナウンス履歴はありません</td></tr>';"
        "      return;"
        "    }"
        "    let h='';"
        "    data.forEach(item=>{"
        "      const badge = item.success ? '<span class=\"badge badge-ok\">成功</span>' : '<span class=\"badge badge-err\">失敗</span>';"
        "      h+='<tr><td>'+item.time+'</td><td><b>'+item.action+'</b></td><td>'+item.detail+'</td><td>'+badge+'</td></tr>';"
        "    });"
        "    tbody.innerHTML=h;"
        "  }).catch(e=>console.error(e));"
        "}"
        "function updateGraph(){"
        "  fetch('/api/graph').then(r=>r.json()).then(data=>{"
        "    gGraphData=data;"
        "    renderGraph(data);"
        "  }).catch(e=>console.error(e));"
        "}"
        "function renderGraph(data){"
        "  const msg=document.getElementById('chart-msg');"
        "  const svg=document.getElementById('chart-svg');"
        "  const info=document.getElementById('chart-info');"
        "  if(!data||data.length===0){"
        "    msg.innerText='データ収集中（毎5分ごとに自動記録されます）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='';"
        "    return;"
        "  }"
        "  if(data.length===1){"
        "    msg.innerText='計測中（1件記録済: 次回計測でグラフ描画が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='1件記録済';"
        "    return;"
        "  }"
        "  msg.style.display='none';svg.style.display='block';"
        "  info.innerText=data.length+'件 ('+(data.length*5/60).toFixed(1)+'時間分)';"
        "  const W=600,H=240,pL=42,pR=45,pT=18,pB=26;"
        "  const pW=W-pL-pR,pH=H-pT-pB;"
        "  let minT=999,maxT=-999,maxL=300;"
        "  data.forEach(d=>{"
        "    if(d.in>-40){if(d.in<minT)minT=d.in;if(d.in>maxT)maxT=d.in;}"
        "    if(d.out>-40){if(d.out<minT)minT=d.out;if(d.out>maxT)maxT=d.out;}"
        "    if(d.lx>maxL)maxL=d.lx;"
        "  });"
        "  if(minT===999){minT=10;maxT=30;}"
        "  minT=Math.floor(minT-1);maxT=Math.ceil(maxT+1);"
        "  if(maxT-minT<4)maxT=minT+4;"
        "  maxL=Math.ceil(maxL/200)*200;"
        "  if(maxL<500)maxL=500;"
        "  const t0=data[0].t;"
        "  const t1=(data[data.length-1].t>t0)?data[data.length-1].t:t0+300;"
        "  const getX=t=>pL+((t-t0)/(t1-t0))*pW;"
        "  const getYT=v=>pT+pH-((v-minT)/(maxT-minT))*pH;"
        "  const getYL=l=>pT+pH-(Math.max(0,l)/maxL)*pH;"
        "  let s='';"
        "  const yTicks=4;"
        "  for(let i=0;i<=yTicks;i++){"
        "    const yVal=pT+(pH/yTicks)*i;"
        "    const tVal=maxT-((maxT-minT)/yTicks)*i;"
        "    const lVal=Math.round(maxL-(maxL/yTicks)*i);"
        "    s+='<line x1=\"'+pL+'\" y1=\"'+yVal+'\" x2=\"'+(pL+pW)+'\" y2=\"'+yVal+'\" stroke=\"#e5e7eb\" stroke-dasharray=\"3,3\"/>';"
        "    s+='<text x=\"'+(pL-6)+'\" y=\"'+(yVal+3)+'\" fill=\"#777\" font-size=\"10\" text-anchor=\"end\">'+tVal.toFixed(0)+'℃</text>';"
        "    s+='<text x=\"'+(pL+pW+6)+'\" y=\"'+(yVal+3)+'\" fill=\"#f9ab00\" font-size=\"10\" text-anchor=\"start\">'+lVal+'lx</text>';"
        "  }"
        "  const xTicks=Math.min(5,data.length);"
        "  for(let i=0;i<xTicks;i++){"
        "    const frac=i/(xTicks-1);"
        "    const xVal=pL+frac*pW;"
        "    const tVal=t0+frac*(t1-t0);"
        "    const dt=new Date(tVal*1000);"
        "    const timeStr=String(dt.getHours()).padStart(2,'0')+':'+String(dt.getMinutes()).padStart(2,'0');"
        "    s+='<text x=\"'+xVal+'\" y=\"'+(pT+pH+18)+'\" fill=\"#888\" font-size=\"10\" text-anchor=\"middle\">'+timeStr+'</text>';"
        "  }"
        "  let luxPts='';"
        "  data.forEach((d,i)=>{luxPts+=(i===0?'M ':' L ')+getX(d.t).toFixed(1)+' '+getYL(d.lx).toFixed(1);});"
        "  if(data.length>0){"
        "    s+='<path d=\"'+luxPts+' L '+getX(data[data.length-1].t).toFixed(1)+' '+(pT+pH)+' L '+getX(data[0].t).toFixed(1)+' '+(pT+pH)+' Z\" fill=\"rgba(249,171,0,0.12)\" stroke=\"#f9ab00\" stroke-width=\"1.2\"/>';"
        "  }"
        "  let outPts='';"
        "  data.forEach(d=>{if(d.out>-40)outPts+=getX(d.t).toFixed(1)+','+getYT(d.out).toFixed(1)+' ';});"
        "  s+='<polyline points=\"'+outPts+'\" fill=\"none\" stroke=\"#1a73e8\" stroke-width=\"2.5\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  let inPts='';"
        "  data.forEach(d=>{if(d.in>-40)inPts+=getX(d.t).toFixed(1)+','+getYT(d.in).toFixed(1)+' ';});"
        "  s+='<polyline points=\"'+inPts+'\" fill=\"none\" stroke=\"#ea4335\" stroke-width=\"2.5\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<g id=\"cursor-grp\" style=\"display:none;\">';"
        "  s+='<line id=\"cur-line\" x1=\"0\" y1=\"'+pT+'\" x2=\"0\" y2=\"'+(pT+pH)+'\" stroke=\"#666\" stroke-dasharray=\"3,3\"/>';"
        "  s+='<circle id=\"dot-in\" r=\"4\" fill=\"#ea4335\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='<circle id=\"dot-out\" r=\"4\" fill=\"#1a73e8\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='<circle id=\"dot-lux\" r=\"4\" fill=\"#f9ab00\" stroke=\"#fff\" stroke-width=\"1.5\"/>';"
        "  s+='</g>';"
        "  s+='<rect id=\"chart-overlay\" x=\"'+pL+'\" y=\"'+pT+'\" width=\"'+pW+'\" height=\"'+pH+'\" fill=\"transparent\" style=\"cursor:crosshair;\"/>';"
        "  svg.innerHTML=s;"
        "  attachChartEvents(pL,pW,pT,pH,minT,maxT,maxL,t0,t1);"
        "}"
        "function attachChartEvents(pL,pW,pT,pH,minT,maxT,maxL,t0,t1){"
        "  const overlay=document.getElementById('chart-overlay');"
        "  const svg=document.getElementById('chart-svg');"
        "  const grp=document.getElementById('cursor-grp');"
        "  const line=document.getElementById('cur-line');"
        "  const dotIn=document.getElementById('dot-in');"
        "  const dotOut=document.getElementById('dot-out');"
        "  const dotLux=document.getElementById('dot-lux');"
        "  const tt=document.getElementById('chart-tooltip');"
        "  const wrap=document.getElementById('chart-wrap');"
        "  if(!overlay||!gGraphData||gGraphData.length===0)return;"
        "  function onMove(e){"
        "    const rect=svg.getBoundingClientRect();"
        "    const cx=e.touches?e.touches[0].clientX:e.clientX;"
        "    const cy=e.touches?e.touches[0].clientY:e.clientY;"
        "    const svgX=((cx-rect.left)/rect.width)*600;"
        "    if(svgX<pL||svgX>pL+pW){onLeave();return;}"
        "    const tTarget=t0+((svgX-pL)/pW)*(t1-t0);"
        "    let best=gGraphData[0],bestDiff=Math.abs(best.t-tTarget);"
        "    for(let i=1;i<gGraphData.length;i++){"
        "      const diff=Math.abs(gGraphData[i].t-tTarget);"
        "      if(diff<bestDiff){bestDiff=diff;best=gGraphData[i];}"
        "    }"
        "    const ptX=pL+((best.t-t0)/(t1-t0))*pW;"
        "    const getYT=v=>pT+pH-((v-minT)/(maxT-minT))*pH;"
        "    const getYL=l=>pT+pH-(Math.max(0,l)/maxL)*pH;"
        "    grp.style.display='block';"
        "    line.setAttribute('x1',ptX);line.setAttribute('x2',ptX);"
        "    dotIn.setAttribute('cx',ptX);dotIn.setAttribute('cy',getYT(best.in));"
        "    dotOut.setAttribute('cx',ptX);dotOut.setAttribute('cy',getYT(best.out));"
        "    dotLux.setAttribute('cx',ptX);dotLux.setAttribute('cy',getYL(best.lx));"
        "    const dt=new Date(best.t*1000);"
        "    const mo=dt.getMonth()+1,da=dt.getDate();"
        "    const ho=String(dt.getHours()).padStart(2,'0'),mi=String(dt.getMinutes()).padStart(2,'0');"
        "    tt.innerHTML='<div style=\"font-weight:bold;margin-bottom:2px;\">'+mo+'/'+da+' '+ho+':'+mi+'</div>'"
        "      +'<div style=\"color:#ff8a80;\">● 室内: <b>'+(best.in>-40?best.in.toFixed(1)+' ℃':'--')+'</b></div>'"
        "      +'<div style=\"color:#82b1ff;\">● 外気: <b>'+(best.out>-40?best.out.toFixed(1)+' ℃':'--')+'</b></div>'"
        "      +'<div style=\"color:#ffe57f;\">● 照度: <b>'+best.lx.toFixed(1)+' lx</b></div>';"
        "    tt.style.display='block';"
        "    const wrapRect=wrap.getBoundingClientRect();"
        "    let left=cx-wrapRect.left+12;"
        "    if(left+130>wrapRect.width)left=cx-wrapRect.left-140;"
        "    let top=cy-wrapRect.top-55;"
        "    if(top<0)top=10;"
        "    tt.style.left=left+'px';"
        "    tt.style.top=top+'px';"
        "  }"
        "  function onLeave(){grp.style.display='none';tt.style.display='none';}"
        "  overlay.addEventListener('mousemove',onMove);"
        "  overlay.addEventListener('mouseleave',onLeave);"
        "  overlay.addEventListener('touchmove',onMove,{passive:true});"
        "  overlay.addEventListener('touchend',onLeave);"
        "}"
        "function updateCsiLong(){"
        "  fetch('/api/csi_long').then(r=>r.json()).then(d=>{"
        "    gCsiLongData=d.samples||[];"
        "    renderCsiLongGraph(gCsiLongData,d.threshold||gCsiThreshold);"
        "  }).catch(e=>console.error(e));"
        "}"
        "function fmtCsiTime(t){"
        "  if(t>1600000000){"
        "    const dt=new Date(t*1000);"
        "    return String(dt.getHours()).padStart(2,'0')+':'+String(dt.getMinutes()).padStart(2,'0');"
        "  }"
        "  return Math.round(t/60)+'m';"
        "}"
        "function renderCsiLongGraph(data,th){"
        "  const msg=document.getElementById('csi-long-msg');"
        "  const svg=document.getElementById('csi-long-svg');"
        "  const info=document.getElementById('csi-long-info');"
        "  const sumEl=document.getElementById('csi-long-summary');"
        "  if(!data||data.length===0){"
        "    msg.innerText='1分ごとの履歴収集中（1分経過後に記録が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='';sumEl.innerText='データ待機中';"
        "    return;"
        "  }"
        "  let totA=0,peakM=0;"
        "  data.forEach(d=>{totA+=d.a;if(d.m>peakM)peakM=d.m;});"
        "  const meanA=totA/data.length;"
        "  sumEl.innerHTML='全期間平均: <b>'+meanA.toFixed(2)+'</b> ／ 最大ピーク: <b style=\"color:#e37400;\">'+peakM.toFixed(2)+'</b>';"
        "  if(data.length===1){"
        "    msg.innerText='1件記録済（2分経過後からグラフ描画が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='1分分';"
        "    return;"
        "  }"
        "  msg.style.display='none';svg.style.display='block';"
        "  info.innerText=data.length+'分 ('+(data.length/60).toFixed(1)+'時間分)';"
        "  const W=600,H=180,pL=42,pR=16,pT=14,pB=24;"
        "  const pW=W-pL-pR,pH=H-pT-pB;"
        "  let maxS=Math.max(th*1.3,peakM);"
        "  maxS=Math.ceil(maxS/5)*5;"
        "  if(maxS<10)maxS=10;"
        "  const n=data.length;"
        "  const getX=i=>pL+(i/(n-1))*pW;"
        "  const getY=v=>pT+pH-(Math.min(Math.max(0,v),maxS)/maxS)*pH;"
        "  let s='';"
        "  for(let i=0;i<=4;i++){"
        "    const yVal=pT+(pH/4)*i;"
        "    const sVal=maxS-(maxS/4)*i;"
        "    s+='<line x1=\"'+pL+'\" y1=\"'+yVal+'\" x2=\"'+(pL+pW)+'\" y2=\"'+yVal+'\" stroke=\"#e5e7eb\" stroke-dasharray=\"3,3\"/>';"
        "    s+='<text x=\"'+(pL-6)+'\" y=\"'+(yVal+3)+'\" fill=\"#777\" font-size=\"10\" text-anchor=\"end\">'+sVal.toFixed(0)+'</text>';"
        "  }"
        "  const xTicks=Math.min(5,n);"
        "  for(let i=0;i<xTicks;i++){"
        "    const idx=Math.round((i/(xTicks-1))*(n-1));"
        "    s+='<text x=\"'+getX(idx).toFixed(1)+'\" y=\"'+(pT+pH+16)+'\" fill=\"#888\" font-size=\"10\" text-anchor=\"middle\">'+fmtCsiTime(data[idx].t)+'</text>';"
        "  }"
        "  const thY=getY(th).toFixed(1);"
        "  s+='<line x1=\"'+pL+'\" y1=\"'+thY+'\" x2=\"'+(pL+pW)+'\" y2=\"'+thY+'\" stroke=\"#ea4335\" stroke-width=\"1.2\" stroke-dasharray=\"5,4\"/>';"
        "  let maxArea='',maxLine='',avgLine='';"
        "  data.forEach((d,i)=>{"
        "    const x=getX(i).toFixed(1),ym=getY(d.m).toFixed(1),ya=getY(d.a).toFixed(1);"
        "    maxArea+=(i===0?'M ':' L ')+x+' '+ym;"
        "    maxLine+=x+','+ym+' ';"
        "    avgLine+=x+','+ya+' ';"
        "  });"
        "  s+='<path d=\"'+maxArea+' L '+getX(n-1).toFixed(1)+' '+(pT+pH)+' L '+getX(0).toFixed(1)+' '+(pT+pH)+' Z\" fill=\"rgba(249,171,0,0.16)\"/>';"
        "  s+='<polyline points=\"'+maxLine+'\" fill=\"none\" stroke=\"#f9ab00\" stroke-width=\"1.6\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<polyline points=\"'+avgLine+'\" fill=\"none\" stroke=\"#0f9d58\" stroke-width=\"2.2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<g id=\"csi-long-cur\" style=\"display:none;\"><line id=\"csi-long-line\" x1=\"0\" y1=\"'+pT+'\" x2=\"0\" y2=\"'+(pT+pH)+'\" stroke=\"#666\" stroke-dasharray=\"3,3\"/><circle id=\"csi-long-dotm\" r=\"3.5\" fill=\"#f9ab00\" stroke=\"#fff\" stroke-width=\"1.5\"/><circle id=\"csi-long-dota\" r=\"3.5\" fill=\"#0f9d58\" stroke=\"#fff\" stroke-width=\"1.5\"/></g>';"
        "  s+='<rect id=\"csi-long-overlay\" x=\"'+pL+'\" y=\"'+pT+'\" width=\"'+pW+'\" height=\"'+pH+'\" fill=\"transparent\" style=\"cursor:crosshair;\"/>';"
        "  svg.innerHTML=s;"
        "  attachCsiLongEvents(pL,pW,pT,pH,maxS);"
        "}"
        "function attachCsiLongEvents(pL,pW,pT,pH,maxS){"
        "  const overlay=document.getElementById('csi-long-overlay');"
        "  const svg=document.getElementById('csi-long-svg');"
        "  const grp=document.getElementById('csi-long-cur');"
        "  const line=document.getElementById('csi-long-line');"
        "  const dotM=document.getElementById('csi-long-dotm');"
        "  const dotA=document.getElementById('csi-long-dota');"
        "  const tt=document.getElementById('csi-long-tooltip');"
        "  const wrap=document.getElementById('csi-long-wrap');"
        "  if(!overlay||!gCsiLongData||gCsiLongData.length<2)return;"
        "  function onMove(e){"
        "    const rect=svg.getBoundingClientRect();"
        "    const cx=e.touches?e.touches[0].clientX:e.clientX;"
        "    const cy=e.touches?e.touches[0].clientY:e.clientY;"
        "    const svgX=((cx-rect.left)/rect.width)*600;"
        "    if(svgX<pL||svgX>pL+pW){onLeave();return;}"
        "    const n=gCsiLongData.length;"
        "    let idx=Math.round(((svgX-pL)/pW)*(n-1));"
        "    if(idx<0)idx=0;if(idx>=n)idx=n-1;"
        "    const d=gCsiLongData[idx];"
        "    const ptX=pL+(idx/(n-1))*pW;"
        "    const getY=v=>pT+pH-(Math.min(Math.max(0,v),maxS)/maxS)*pH;"
        "    grp.style.display='block';"
        "    line.setAttribute('x1',ptX);line.setAttribute('x2',ptX);"
        "    dotM.setAttribute('cx',ptX);dotM.setAttribute('cy',getY(d.m));"
        "    dotA.setAttribute('cx',ptX);dotA.setAttribute('cy',getY(d.a));"
        "    let hdr=fmtCsiTime(d.t);"
        "    if(d.t>1600000000){"
        "      const dt=new Date(d.t*1000);"
        "      hdr=(dt.getMonth()+1)+'/'+dt.getDate()+' '+hdr;"
        "    }"
        "    tt.innerHTML='<div style=\"font-weight:bold;margin-bottom:2px;\">'+hdr+'</div>'"
        "      +'<div style=\"color:#a5d6a7;\">● 平均: <b>'+d.a.toFixed(2)+'</b></div>'"
        "      +'<div style=\"color:#ffe082;\">● 最大: <b>'+d.m.toFixed(2)+'</b></div>';"
        "    tt.style.display='block';"
        "    const wrapRect=wrap.getBoundingClientRect();"
        "    let left=cx-wrapRect.left+12;"
        "    if(left+130>wrapRect.width)left=cx-wrapRect.left-140;"
        "    let top=cy-wrapRect.top-55;"
        "    if(top<0)top=10;"
        "    tt.style.left=left+'px';tt.style.top=top+'px';"
        "  }"
        "  function onLeave(){grp.style.display='none';tt.style.display='none';}"
        "  overlay.addEventListener('mousemove',onMove);"
        "  overlay.addEventListener('mouseleave',onLeave);"
        "  overlay.addEventListener('touchmove',onMove,{passive:true});"
        "  overlay.addEventListener('touchend',onLeave);"
        "}"
        "function onCsiThInput(v){gCsiThEditing=true;document.getElementById('csi-th-val').innerText=parseFloat(v).toFixed(1);}"
        "function setCsiThreshold(v){"
        "  gCsiThEditing=false;"
        "  fetch('/api/csi_threshold?val='+encodeURIComponent(v)).then(()=>{"
        "    gCsiThreshold=parseFloat(v);"
        "    pollCsi();"
        "    if(gCsiLongData&&gCsiLongData.length>=2)renderCsiLongGraph(gCsiLongData,gCsiThreshold);"
        "  });"
        "}"
        "function resetCsi(){"
        "  fetch('/api/csi_reset').then(()=>pollCsi());"
        "}"
        "function pollCsi(){"
        "  fetch('/api/csi').then(r=>r.json()).then(d=>{"
        "    const stEl=document.getElementById('csi-state');"
        "    if(!d.enabled){stEl.innerText='無効';stEl.style.color='#777';}"
        "    else if(d.motion){stEl.innerText='動き検知';stEl.style.color='#ea4335';}"
        "    else{stEl.innerText='静止';stEl.style.color='#0f9d58';}"
        "    document.getElementById('csi-score').innerText=d.score.toFixed(2);"
        "    document.getElementById('csi-meta').innerText=d.pps+' pkt/s / '+d.rssi+' dBm';"
        "    gCsiThreshold=d.threshold;"
        "    if(!gCsiThEditing){"
        "      document.getElementById('csi-th-range').value=d.threshold.toFixed(1);"
        "      document.getElementById('csi-th-val').innerText=d.threshold.toFixed(1);"
        "    }"
        "    gCsiData=d.samples||[];"
        "    renderCsiGraph(gCsiData,d.threshold);"
        "  }).catch(e=>console.error(e)).finally(()=>{"
        "    setTimeout(pollCsi,1500);"
        "  });"
        "}"
        "function renderCsiGraph(data,th){"
        "  const msg=document.getElementById('csi-msg');"
        "  const svg=document.getElementById('csi-svg');"
        "  const info=document.getElementById('csi-info');"
        "  if(!data||data.length<2){"
        "    msg.innerText='CSIデータ収集中（毎秒更新・最大120秒表示）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText=data?data.length+'秒分':'';"
        "    return;"
        "  }"
        "  msg.style.display='none';svg.style.display='block';"
        "  info.innerText='直近 '+data.length+'秒 (1秒刻み)';"
        "  const W=600,H=180,pL=42,pR=16,pT=14,pB=24;"
        "  const pW=W-pL-pR,pH=H-pT-pB;"
        "  let maxS=th*1.3;"
        "  data.forEach(d=>{if(d.s>maxS)maxS=d.s;});"
        "  maxS=Math.ceil(maxS/5)*5;"
        "  if(maxS<10)maxS=10;"
        "  const n=data.length;"
        "  const getX=i=>pL+(i/(n-1))*pW;"
        "  const getY=v=>pT+pH-(Math.min(Math.max(0,v),maxS)/maxS)*pH;"
        "  let s='';"
        "  for(let i=0;i<=4;i++){"
        "    const yVal=pT+(pH/4)*i;"
        "    const sVal=maxS-(maxS/4)*i;"
        "    s+='<line x1=\"'+pL+'\" y1=\"'+yVal+'\" x2=\"'+(pL+pW)+'\" y2=\"'+yVal+'\" stroke=\"#e5e7eb\" stroke-dasharray=\"3,3\"/>';"
        "    s+='<text x=\"'+(pL-6)+'\" y=\"'+(yVal+3)+'\" fill=\"#777\" font-size=\"10\" text-anchor=\"end\">'+sVal.toFixed(0)+'</text>';"
        "  }"
        "  const xTicks=Math.min(5,n);"
        "  for(let i=0;i<xTicks;i++){"
        "    const idx=Math.round((i/(xTicks-1))*(n-1));"
        "    const secAgo=(n-1-idx);"
        "    const lbl=secAgo===0?'現在':'-'+secAgo+'s';"
        "    s+='<text x=\"'+getX(idx).toFixed(1)+'\" y=\"'+(pT+pH+16)+'\" fill=\"#888\" font-size=\"10\" text-anchor=\"middle\">'+lbl+'</text>';"
        "  }"
        "  const thY=getY(th).toFixed(1);"
        "  s+='<line x1=\"'+pL+'\" y1=\"'+thY+'\" x2=\"'+(pL+pW)+'\" y2=\"'+thY+'\" stroke=\"#ea4335\" stroke-width=\"1.2\" stroke-dasharray=\"5,4\"/>';"
        "  let areaPts='',linePts='';"
        "  data.forEach((d,i)=>{"
        "    const x=getX(i).toFixed(1),y=getY(d.s).toFixed(1);"
        "    areaPts+=(i===0?'M ':' L ')+x+' '+y;"
        "    linePts+=x+','+y+' ';"
        "  });"
        "  s+='<path d=\"'+areaPts+' L '+getX(n-1).toFixed(1)+' '+(pT+pH)+' L '+getX(0).toFixed(1)+' '+(pT+pH)+' Z\" fill=\"rgba(15,157,88,0.14)\"/>';"
        "  s+='<polyline points=\"'+linePts+'\" fill=\"none\" stroke=\"#0f9d58\" stroke-width=\"2.2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  data.forEach((d,i)=>{if(d.s>=th){s+='<circle cx=\"'+getX(i).toFixed(1)+'\" cy=\"'+getY(d.s).toFixed(1)+'\" r=\"2.8\" fill=\"#ea4335\"/>';}});"
        "  s+='<g id=\"csi-cur-grp\" style=\"display:none;\"><line id=\"csi-cur-line\" x1=\"0\" y1=\"'+pT+'\" x2=\"0\" y2=\"'+(pT+pH)+'\" stroke=\"#666\" stroke-dasharray=\"3,3\"/><circle id=\"csi-cur-dot\" r=\"4\" fill=\"#0f9d58\" stroke=\"#fff\" stroke-width=\"1.5\"/></g>';"
        "  s+='<rect id=\"csi-overlay\" x=\"'+pL+'\" y=\"'+pT+'\" width=\"'+pW+'\" height=\"'+pH+'\" fill=\"transparent\" style=\"cursor:crosshair;\"/>';"
        "  svg.innerHTML=s;"
        "  attachCsiEvents(pL,pW,pT,pH,maxS,th);"
        "}"
        "function attachCsiEvents(pL,pW,pT,pH,maxS,th){"
        "  const overlay=document.getElementById('csi-overlay');"
        "  const svg=document.getElementById('csi-svg');"
        "  const grp=document.getElementById('csi-cur-grp');"
        "  const line=document.getElementById('csi-cur-line');"
        "  const dot=document.getElementById('csi-cur-dot');"
        "  const tt=document.getElementById('csi-tooltip');"
        "  const wrap=document.getElementById('csi-wrap');"
        "  if(!overlay||!gCsiData||gCsiData.length<2)return;"
        "  function onMove(e){"
        "    const rect=svg.getBoundingClientRect();"
        "    const cx=e.touches?e.touches[0].clientX:e.clientX;"
        "    const cy=e.touches?e.touches[0].clientY:e.clientY;"
        "    const svgX=((cx-rect.left)/rect.width)*600;"
        "    if(svgX<pL||svgX>pL+pW){onLeave();return;}"
        "    const n=gCsiData.length;"
        "    let idx=Math.round(((svgX-pL)/pW)*(n-1));"
        "    if(idx<0)idx=0;if(idx>=n)idx=n-1;"
        "    const d=gCsiData[idx];"
        "    const ptX=pL+(idx/(n-1))*pW;"
        "    const ptY=pT+pH-(Math.min(Math.max(0,d.s),maxS)/maxS)*pH;"
        "    grp.style.display='block';"
        "    line.setAttribute('x1',ptX);line.setAttribute('x2',ptX);"
        "    dot.setAttribute('cx',ptX);dot.setAttribute('cy',ptY);"
        "    dot.setAttribute('fill',d.s>=th?'#ea4335':'#0f9d58');"
        "    const secAgo=(n-1-idx);"
        "    tt.innerHTML='<div style=\"font-weight:bold;margin-bottom:2px;\">'+(secAgo===0?'現在':secAgo+'秒前')+'</div>'"
        "      +'<div>● スコア: <b>'+d.s.toFixed(2)+'</b>'+(d.s>=th?' (検知)':'')+'</div>'"
        "      +'<div>● 受信数: <b>'+d.p+' pkt/s</b></div>'"
        "      +'<div>● RSSI: <b>'+d.r+' dBm</b></div>';"
        "    tt.style.display='block';"
        "    const wrapRect=wrap.getBoundingClientRect();"
        "    let left=cx-wrapRect.left+12;"
        "    if(left+130>wrapRect.width)left=cx-wrapRect.left-140;"
        "    let top=cy-wrapRect.top-55;"
        "    if(top<0)top=10;"
        "    tt.style.left=left+'px';tt.style.top=top+'px';"
        "  }"
        "  function onLeave(){grp.style.display='none';tt.style.display='none';}"
        "  overlay.addEventListener('mousemove',onMove);"
        "  overlay.addEventListener('mouseleave',onLeave);"
        "  overlay.addEventListener('touchmove',onMove,{passive:true});"
        "  overlay.addEventListener('touchend',onLeave);"
        "}"
        "function updateCsiLong(){"
        "  fetch('/api/csi_long').then(r=>r.json()).then(d=>{"
        "    gCsiLongData=d.samples||[];"
        "    renderCsiLongGraph(gCsiLongData,d.threshold||gCsiThreshold);"
        "  }).catch(e=>console.error(e));"
        "}"
        "function fmtCsiTime(t){"
        "  if(t>1600000000){"
        "    const dt=new Date(t*1000);"
        "    return String(dt.getHours()).padStart(2,'0')+':'+String(dt.getMinutes()).padStart(2,'0');"
        "  }"
        "  return Math.round(t/60)+'m';"
        "}"
        "function renderCsiLongGraph(data,th){"
        "  const msg=document.getElementById('csi-long-msg');"
        "  const svg=document.getElementById('csi-long-svg');"
        "  const info=document.getElementById('csi-long-info');"
        "  const sumEl=document.getElementById('csi-long-summary');"
        "  if(!data||data.length===0){"
        "    msg.innerText='1分ごとの履歴収集中（1分経過後に記録が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='';sumEl.innerText='データ待機中';"
        "    return;"
        "  }"
        "  let totA=0,peakM=0;"
        "  data.forEach(d=>{totA+=d.a;if(d.m>peakM)peakM=d.m;});"
        "  const meanA=totA/data.length;"
        "  sumEl.innerHTML='全期間平均: <b>'+meanA.toFixed(2)+'</b> ／ 最大ピーク: <b style=\"color:#e37400;\">'+peakM.toFixed(2)+'</b>';"
        "  if(data.length===1){"
        "    msg.innerText='1件記録済（2分経過後からグラフ描画が始まります）';"
        "    msg.style.display='block';svg.style.display='none';info.innerText='1分分';"
        "    return;"
        "  }"
        "  msg.style.display='none';svg.style.display='block';"
        "  info.innerText=data.length+'分 ('+(data.length/60).toFixed(1)+'時間分)';"
        "  const W=600,H=180,pL=42,pR=16,pT=14,pB=24;"
        "  const pW=W-pL-pR,pH=H-pT-pB;"
        "  let maxS=Math.max(th*1.3,peakM);"
        "  maxS=Math.ceil(maxS/5)*5;"
        "  if(maxS<10)maxS=10;"
        "  const n=data.length;"
        "  const getX=i=>pL+(i/(n-1))*pW;"
        "  const getY=v=>pT+pH-(Math.min(Math.max(0,v),maxS)/maxS)*pH;"
        "  let s='';"
        "  for(let i=0;i<=4;i++){"
        "    const yVal=pT+(pH/4)*i;"
        "    const sVal=maxS-(maxS/4)*i;"
        "    s+='<line x1=\"'+pL+'\" y1=\"'+yVal+'\" x2=\"'+(pL+pW)+'\" y2=\"'+yVal+'\" stroke=\"#e5e7eb\" stroke-dasharray=\"3,3\"/>';"
        "    s+='<text x=\"'+(pL-6)+'\" y=\"'+(yVal+3)+'\" fill=\"#777\" font-size=\"10\" text-anchor=\"end\">'+sVal.toFixed(0)+'</text>';"
        "  }"
        "  const xTicks=Math.min(5,n);"
        "  for(let i=0;i<xTicks;i++){"
        "    const idx=Math.round((i/(xTicks-1))*(n-1));"
        "    s+='<text x=\"'+getX(idx).toFixed(1)+'\" y=\"'+(pT+pH+16)+'\" fill=\"#888\" font-size=\"10\" text-anchor=\"middle\">'+fmtCsiTime(data[idx].t)+'</text>';"
        "  }"
        "  const thY=getY(th).toFixed(1);"
        "  s+='<line x1=\"'+pL+'\" y1=\"'+thY+'\" x2=\"'+(pL+pW)+'\" y2=\"'+thY+'\" stroke=\"#ea4335\" stroke-width=\"1.2\" stroke-dasharray=\"5,4\"/>';"
        "  let maxArea='',maxLine='',avgLine='';"
        "  data.forEach((d,i)=>{"
        "    const x=getX(i).toFixed(1),ym=getY(d.m).toFixed(1),ya=getY(d.a).toFixed(1);"
        "    maxArea+=(i===0?'M ':' L ')+x+' '+ym;"
        "    maxLine+=x+','+ym+' ';"
        "    avgLine+=x+','+ya+' ';"
        "  });"
        "  s+='<path d=\"'+maxArea+' L '+getX(n-1).toFixed(1)+' '+(pT+pH)+' L '+getX(0).toFixed(1)+' '+(pT+pH)+' Z\" fill=\"rgba(249,171,0,0.16)\"/>';"
        "  s+='<polyline points=\"'+maxLine+'\" fill=\"none\" stroke=\"#f9ab00\" stroke-width=\"1.6\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<polyline points=\"'+avgLine+'\" fill=\"none\" stroke=\"#0f9d58\" stroke-width=\"2.2\" stroke-linecap=\"round\" stroke-linejoin=\"round\"/>';"
        "  s+='<g id=\"csi-long-cur\" style=\"display:none;\"><line id=\"csi-long-line\" x1=\"0\" y1=\"'+pT+'\" x2=\"0\" y2=\"'+(pT+pH)+'\" stroke=\"#666\" stroke-dasharray=\"3,3\"/><circle id=\"csi-long-dotm\" r=\"3.5\" fill=\"#f9ab00\" stroke=\"#fff\" stroke-width=\"1.5\"/><circle id=\"csi-long-dota\" r=\"3.5\" fill=\"#0f9d58\" stroke=\"#fff\" stroke-width=\"1.5\"/></g>';"
        "  s+='<rect id=\"csi-long-overlay\" x=\"'+pL+'\" y=\"'+pT+'\" width=\"'+pW+'\" height=\"'+pH+'\" fill=\"transparent\" style=\"cursor:crosshair;\"/>';"
        "  svg.innerHTML=s;"
        "  attachCsiLongEvents(pL,pW,pT,pH,maxS);"
        "}"
        "function attachCsiLongEvents(pL,pW,pT,pH,maxS){"
        "  const overlay=document.getElementById('csi-long-overlay');"
        "  const svg=document.getElementById('csi-long-svg');"
        "  const grp=document.getElementById('csi-long-cur');"
        "  const line=document.getElementById('csi-long-line');"
        "  const dotM=document.getElementById('csi-long-dotm');"
        "  const dotA=document.getElementById('csi-long-dota');"
        "  const tt=document.getElementById('csi-long-tooltip');"
        "  const wrap=document.getElementById('csi-long-wrap');"
        "  if(!overlay||!gCsiLongData||gCsiLongData.length<2)return;"
        "  function onMove(e){"
        "    const rect=svg.getBoundingClientRect();"
        "    const cx=e.touches?e.touches[0].clientX:e.clientX;"
        "    const cy=e.touches?e.touches[0].clientY:e.clientY;"
        "    const svgX=((cx-rect.left)/rect.width)*600;"
        "    if(svgX<pL||svgX>pL+pW){onLeave();return;}"
        "    const n=gCsiLongData.length;"
        "    let idx=Math.round(((svgX-pL)/pW)*(n-1));"
        "    if(idx<0)idx=0;if(idx>=n)idx=n-1;"
        "    const d=gCsiLongData[idx];"
        "    const ptX=pL+(idx/(n-1))*pW;"
        "    const getY=v=>pT+pH-(Math.min(Math.max(0,v),maxS)/maxS)*pH;"
        "    grp.style.display='block';"
        "    line.setAttribute('x1',ptX);line.setAttribute('x2',ptX);"
        "    dotM.setAttribute('cx',ptX);dotM.setAttribute('cy',getY(d.m));"
        "    dotA.setAttribute('cx',ptX);dotA.setAttribute('cy',getY(d.a));"
        "    let hdr=fmtCsiTime(d.t);"
        "    if(d.t>1600000000){"
        "      const dt=new Date(d.t*1000);"
        "      hdr=(dt.getMonth()+1)+'/'+dt.getDate()+' '+hdr;"
        "    }"
        "    tt.innerHTML='<div style=\"font-weight:bold;margin-bottom:2px;\">'+hdr+'</div>'"
        "      +'<div style=\"color:#a5d6a7;\">● 平均: <b>'+d.a.toFixed(2)+'</b></div>'"
        "      +'<div style=\"color:#ffe082;\">● 最大: <b>'+d.m.toFixed(2)+'</b></div>';"
        "    tt.style.display='block';"
        "    const wrapRect=wrap.getBoundingClientRect();"
        "    let left=cx-wrapRect.left+12;"
        "    if(left+130>wrapRect.width)left=cx-wrapRect.left-140;"
        "    let top=cy-wrapRect.top-55;"
        "    if(top<0)top=10;"
        "    tt.style.left=left+'px';tt.style.top=top+'px';"
        "  }"
        "  function onLeave(){grp.style.display='none';tt.style.display='none';}"
        "  overlay.addEventListener('mousemove',onMove);"
        "  overlay.addEventListener('mouseleave',onLeave);"
        "  overlay.addEventListener('touchmove',onMove,{passive:true});"
        "  overlay.addEventListener('touchend',onLeave);"
        "}"
        "function testCast(){"
        "  const msg = document.getElementById('cast-msg');"
        "  msg.style.display = 'block';"
        "  fetch('/api/test_cast').then(r=>r.json()).then(()=>{"
        "    setTimeout(()=>{ msg.style.display='none'; updateHistory(); }, 4000);"
        "  });"
        "}"
        "updateStatus();"
        "updateHistory();"
        "updateGraph();"
        "pollCsi();"
        "updateCsiLong();"
        "setInterval(()=>{ updateStatus(); updateHistory(); }, 10000);"
        "setInterval(()=>{ updateGraph(); updateCsiLong(); }, 60000);"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_set_hdr(req, "Expires", "0");
    httpd_resp_send(req, html, strlen(html));
    return ESP_OK;
}

static esp_err_t audio_get_handler(httpd_req_t *req)
{
    const char *uri = req->uri;

    // Route /api/test_cast
    if (strcmp(uri, "/api/test_cast") == 0) {
        return test_cast_handler(req);
    }

    // Route /api/status
    if (strcmp(uri, "/api/status") == 0) {
        return status_api_handler(req);
    }

    // Route /api/history
    if (strcmp(uri, "/api/history") == 0) {
        return history_api_handler(req);
    }

    // Route /api/graph
    if (strcmp(uri, "/api/graph") == 0) {
        return graph_api_handler(req);
    }

    // Route /api/csi
    if (strcmp(uri, "/api/csi") == 0) {
        return csi_api_handler(req);
    }

    // Route /api/csi_threshold
    if (strncmp(uri, "/api/csi_threshold", 18) == 0) {
        return csi_threshold_handler(req);
    }

    // Route /api/csi_reset
    if (strcmp(uri, "/api/csi_reset") == 0) {
        return csi_reset_handler(req);
    }

    // Route /api/csi_long
    if (strcmp(uri, "/api/csi_long") == 0) {
        return csi_long_api_handler(req);
    }

    // Route / or /index.html
    if (strcmp(uri, "/") == 0 || strcmp(uri, "/index.html") == 0) {
        return root_get_handler(req);
    }

    // Ignore favicon requests
    if (strcmp(uri, "/favicon.ico") == 0) {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, NULL, 0);
    }

    char filepath[600];
    if (strncmp(uri, "/spiffs/", 8) == 0) {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri + 8);
    } else if (strncmp(uri, "/voice/", 7) == 0) {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri + 7);
    } else if (uri[0] == '/') {
        snprintf(filepath, sizeof(filepath), "%s%s", SPIFFS_BASE_PATH, uri);
    } else {
        snprintf(filepath, sizeof(filepath), "%s/%s", SPIFFS_BASE_PATH, uri);
    }

    ESP_LOGI(TAG, "Requesting audio file: %s (method=%d)", filepath, req->method);

    FILE *fd = fopen(filepath, "rb");
    if (!fd) {
        ESP_LOGE(TAG, "Failed to open file : %s", filepath);
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File does not exist");
        return ESP_FAIL;
    }

    struct stat st;
    stat(filepath, &st);
    char len_str[32];
    snprintf(len_str, sizeof(len_str), "%ld", st.st_size);

    httpd_resp_set_type(req, "audio/mpeg");
    httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
    httpd_resp_set_hdr(req, "Content-Length", len_str);

    if (req->method == HTTP_HEAD) {
        fclose(fd);
        return httpd_resp_send(req, NULL, 0);
    }

    char chunk[SCRATCH_BUFSIZE];
    size_t chunksize;
    do {
        chunksize = fread(chunk, 1, SCRATCH_BUFSIZE, fd);
        if (chunksize > 0) {
            if (httpd_resp_send_chunk(req, chunk, chunksize) != ESP_OK) {
                fclose(fd);
                ESP_LOGE(TAG, "File sending failed!");
                httpd_resp_send_chunk(req, NULL, 0);
                return ESP_FAIL;
            }
        }
    } while (chunksize != 0);

    fclose(fd);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static const httpd_uri_t uri_get = {
    .uri       = "/*",
    .method    = HTTP_GET,
    .handler   = audio_get_handler,
    .user_ctx  = NULL
};

static const httpd_uri_t uri_head = {
    .uri       = "/*",
    .method    = HTTP_HEAD,
    .handler   = audio_get_handler,
    .user_ctx  = NULL
};

esp_err_t http_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.max_uri_handlers = 8;
    config.max_open_sockets = 7;
    config.lru_purge_enable = true;
    config.stack_size = 12288;

    ESP_LOGI(TAG, "Starting HTTP server on port: '%d'", config.server_port);
    if (httpd_start(&s_server, &config) == ESP_OK) {
        httpd_register_uri_handler(s_server, &uri_get);
        httpd_register_uri_handler(s_server, &uri_head);
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Error starting server!");
    return ESP_FAIL;
}

void http_server_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
