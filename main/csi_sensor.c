#include "csi_sensor.h"
#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lwip/ip_addr.h"
#include "ping/ping_sock.h"
#include "app_config.h"
#include "wifi_manager.h"
#include "ntp_client.h"

static const char *TAG = "CSI_SENSOR";

#if CONFIG_CSI_EXPERIMENT_ENABLED

#define CSI_MAX_SUBCARRIERS 64
#define CSI_MAX_BYTES       (CSI_MAX_SUBCARRIERS * 2)
#define CSI_QUEUE_LEN       24
#define CSI_EMA_ALPHA       0.18f

typedef struct {
    int8_t   rssi;
    uint8_t  sig_mode;
    uint8_t  cwb;
    uint8_t  secondary_channel;
    bool     first_word_invalid;
    uint16_t len;
    int8_t   buf[CSI_MAX_BYTES];
} csi_raw_pkt_t;

static QueueHandle_t s_csi_queue = NULL;
static SemaphoreHandle_t s_csi_mutex = NULL;

static uint8_t s_ap_bssid[6] = {0};
static bool s_has_ap_bssid = false;

static float s_ema[CSI_MAX_SUBCARRIERS];
static bool s_ema_initialized = false;
static uint8_t s_last_sig_mode = 0xFF;
static uint8_t s_last_cwb = 0xFF;
static uint8_t s_last_sec_ch = 0xFF;
static uint16_t s_last_len = 0;

static csi_graph_sample_t s_graph_buf[CONFIG_CSI_GRAPH_BUFFER_SIZE];
static int s_graph_head = 0;
static int s_graph_count = 0;

static csi_long_sample_t s_long_buf[CONFIG_CSI_LONG_BUFFER_SIZE];
static int s_long_head = 0;
static int s_long_count = 0;

static float s_min_score_sum = 0.0f;
static float s_min_max_score = 0.0f;
static int s_min_sec_count = 0;
static int64_t s_min_bucket_start_us = 0;

static float s_current_score = 0.0f;
static float s_threshold = CONFIG_CSI_DEFAULT_THRESHOLD;
static int8_t s_latest_rssi = 0;
static uint16_t s_latest_pps = 0;
static int64_t s_last_motion_us = 0;
static bool s_started = false;
static esp_ping_handle_t s_ping_hdl = NULL;

static void refresh_ap_bssid(void)
{
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        memcpy(s_ap_bssid, ap_info.bssid, 6);
        s_has_ap_bssid = true;
    }
}

static void wifi_csi_rx_cb(void *ctx, wifi_csi_info_t *data)
{
    if (!data || !data->buf || data->len < 16 || !s_csi_queue) {
        return;
    }

    // Only accept frames from the connected AP BSSID once known
    if (s_has_ap_bssid && memcmp(data->mac, s_ap_bssid, 6) != 0) {
        return;
    }

    // Filter to Data frames (Type = 2 -> 0x08) when MAC header is present
    // to avoid mixing Management/Beacon PHY modes with Ping/Data replies.
    if (data->hdr != NULL && (data->hdr[0] & 0x0C) != 0x08) {
        return;
    }

    csi_raw_pkt_t pkt;
    pkt.rssi = data->rx_ctrl.rssi;
    pkt.sig_mode = data->rx_ctrl.sig_mode;
    pkt.cwb = data->rx_ctrl.cwb;
    pkt.secondary_channel = data->rx_ctrl.secondary_channel;
    pkt.first_word_invalid = data->first_word_invalid;
    pkt.len = (data->len > CSI_MAX_BYTES) ? CSI_MAX_BYTES : data->len;
    memcpy(pkt.buf, data->buf, pkt.len);

    // Non-blocking send from Wi-Fi task
    xQueueSend(s_csi_queue, &pkt, 0);
}

static float process_csi_packet(const csi_raw_pkt_t *pkt)
{
    if (pkt->sig_mode != s_last_sig_mode ||
        pkt->cwb != s_last_cwb ||
        pkt->secondary_channel != s_last_sec_ch ||
        pkt->len != s_last_len) {
        s_ema_initialized = false;
        s_last_sig_mode = pkt->sig_mode;
        s_last_cwb = pkt->cwb;
        s_last_sec_ch = pkt->secondary_channel;
        s_last_len = pkt->len;
    }

    int start_idx = pkt->first_word_invalid ? 2 : 0;
    int num_pairs = pkt->len / 2;
    if (num_pairs > CSI_MAX_SUBCARRIERS) {
        num_pairs = CSI_MAX_SUBCARRIERS;
    }

    float amp[CSI_MAX_SUBCARRIERS];
    float sum_amp = 0.0f;
    int active_count = 0;

    for (int i = 0; i < num_pairs; i++) {
        if (i < start_idx) {
            amp[i] = 0.0f;
            continue;
        }
        float im = (float)pkt->buf[2 * i];
        float re = (float)pkt->buf[2 * i + 1];
        float a = sqrtf(im * im + re * re);
        amp[i] = a;
        if (a > 0.5f) {
            sum_amp += a;
            active_count++;
        }
    }

    if (active_count < 16 || sum_amp < 1.0f) {
        return -1.0f;
    }

    float mean_amp = sum_amp / (float)active_count;
    float norm[CSI_MAX_SUBCARRIERS];
    for (int i = 0; i < num_pairs; i++) {
        norm[i] = (amp[i] > 0.5f) ? (amp[i] / mean_amp) : 0.0f;
    }
    for (int i = num_pairs; i < CSI_MAX_SUBCARRIERS; i++) {
        norm[i] = 0.0f;
    }

    if (!s_ema_initialized) {
        memcpy(s_ema, norm, sizeof(s_ema));
        s_ema_initialized = true;
        return 0.0f;
    }

    float diff_sum = 0.0f;
    int used_count = 0;
    for (int i = start_idx; i < num_pairs; i++) {
        if (norm[i] > 0.0f || s_ema[i] > 0.0f) {
            diff_sum += fabsf(norm[i] - s_ema[i]);
            s_ema[i] = s_ema[i] * (1.0f - CSI_EMA_ALPHA) + norm[i] * CSI_EMA_ALPHA;
            used_count++;
        }
    }

    if (used_count == 0) {
        return -1.0f;
    }

    return (diff_sum / (float)used_count) * 100.0f;
}

static void record_second_bucket(float avg_score, int8_t avg_rssi, uint16_t pkt_count)
{
    time_t now_sec = ntp_client_get_now();
    if (now_sec == 0) {
        now_sec = (time_t)(esp_timer_get_time() / 1000000ULL);
    }

    int64_t now_us = esp_timer_get_time();

    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        s_current_score = avg_score;
        s_latest_rssi = avg_rssi;
        s_latest_pps = pkt_count;
        if (avg_score >= s_threshold && pkt_count > 0) {
            s_last_motion_us = now_us;
        }

        s_graph_buf[s_graph_head].timestamp = (uint32_t)now_sec;
        s_graph_buf[s_graph_head].score = avg_score;
        s_graph_buf[s_graph_head].rssi = avg_rssi;
        s_graph_buf[s_graph_head].pkt_count = pkt_count;
        s_graph_head = (s_graph_head + 1) % CONFIG_CSI_GRAPH_BUFFER_SIZE;
        if (s_graph_count < CONFIG_CSI_GRAPH_BUFFER_SIZE) {
            s_graph_count++;
        }

        if (s_min_bucket_start_us == 0) {
            s_min_bucket_start_us = now_us;
        }
        if (pkt_count > 0) {
            s_min_score_sum += avg_score;
            if (s_min_sec_count == 0 || avg_score > s_min_max_score) {
                s_min_max_score = avg_score;
            }
            s_min_sec_count++;
        }
        if ((now_us - s_min_bucket_start_us) >= 60000000LL) {
            if (s_min_sec_count > 0) {
                s_long_buf[s_long_head].timestamp = (uint32_t)now_sec;
                s_long_buf[s_long_head].avg_score = s_min_score_sum / (float)s_min_sec_count;
                s_long_buf[s_long_head].max_score = s_min_max_score;
                s_long_head = (s_long_head + 1) % CONFIG_CSI_LONG_BUFFER_SIZE;
                if (s_long_count < CONFIG_CSI_LONG_BUFFER_SIZE) {
                    s_long_count++;
                }
            }
            s_min_score_sum = 0.0f;
            s_min_max_score = 0.0f;
            s_min_sec_count = 0;
            s_min_bucket_start_us = now_us;
        }
        xSemaphoreGive(s_csi_mutex);
    }
}

static void start_gateway_ping(void)
{
    if (s_ping_hdl) {
        return;
    }

    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta_netif) {
        ESP_LOGW(TAG, "WIFI_STA_DEF netif not found; cannot start CSI ping");
        return;
    }

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(sta_netif, &ip_info) != ESP_OK || ip_info.gw.addr == 0) {
        ESP_LOGW(TAG, "Gateway IP unavailable; cannot start CSI ping");
        return;
    }

    esp_ping_config_t ping_config = ESP_PING_DEFAULT_CONFIG();
    ip_addr_set_ip4_u32(&ping_config.target_addr, ip_info.gw.addr);
    ping_config.count = ESP_PING_COUNT_INFINITE;
    ping_config.interval_ms = CONFIG_CSI_PING_INTERVAL_MS;
    ping_config.timeout_ms = (CONFIG_CSI_PING_INTERVAL_MS > 20) ? (CONFIG_CSI_PING_INTERVAL_MS - 10) : 50;
    ping_config.data_size = 16;
    ping_config.task_prio = 3;

    esp_ping_callbacks_t cbs = {0};
    if (esp_ping_new_session(&ping_config, &cbs, &s_ping_hdl) == ESP_OK) {
        esp_ping_start(s_ping_hdl);
        ESP_LOGI(TAG, "Started %d ms CSI probe ping to gateway " IPSTR,
                 CONFIG_CSI_PING_INTERVAL_MS, IP2STR(&ip_info.gw));
    } else {
        ESP_LOGE(TAG, "Failed to create CSI ping session");
        s_ping_hdl = NULL;
    }
}

static void csi_worker_task(void *pvParameters)
{
    while (!wifi_manager_is_connected()) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    refresh_ap_bssid();
    start_gateway_ping();

    int64_t bucket_start_us = esp_timer_get_time();
    float score_sum = 0.0f;
    int32_t rssi_sum = 0;
    uint16_t valid_pkts = 0;
    uint16_t raw_pkts = 0;
    csi_raw_pkt_t pkt;

    while (1) {
        if (!s_has_ap_bssid && wifi_manager_is_connected()) {
            refresh_ap_bssid();
        }

        if (xQueueReceive(s_csi_queue, &pkt, pdMS_TO_TICKS(100)) == pdTRUE) {
            raw_pkts++;
            float s = process_csi_packet(&pkt);
            if (s >= 0.0f) {
                score_sum += s;
                rssi_sum += pkt.rssi;
                valid_pkts++;
            }
        }

        int64_t now_us = esp_timer_get_time();
        if ((now_us - bucket_start_us) >= 1000000LL) {
            float avg_score = (valid_pkts > 0) ? (score_sum / (float)valid_pkts) : 0.0f;
            int8_t avg_rssi = (valid_pkts > 0) ? (int8_t)(rssi_sum / (int32_t)valid_pkts) : s_latest_rssi;

            record_second_bucket(avg_score, avg_rssi, raw_pkts);

            bucket_start_us = now_us;
            score_sum = 0.0f;
            rssi_sum = 0;
            valid_pkts = 0;
            raw_pkts = 0;
        }
    }
}

void csi_sensor_start(void)
{
    if (s_started) {
        return;
    }

    s_csi_mutex = xSemaphoreCreateMutex();
    s_csi_queue = xQueueCreate(CSI_QUEUE_LEN, sizeof(csi_raw_pkt_t));
    if (!s_csi_mutex || !s_csi_queue) {
        ESP_LOGE(TAG, "Failed to allocate CSI synchronization objects");
        return;
    }

    // Disable modem sleep so probe packets and CSI reception stay steady
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(WIFI_PS_NONE) failed: %s", esp_err_to_name(ps_err));
    }

    wifi_csi_config_t csi_config = {
        .lltf_en           = true,
        .htltf_en          = false,
        .stbc_htltf2_en    = false,
        .ltf_merge_en      = false,
        .channel_filter_en = false,
        .manu_scale        = false,
        .shift             = 0,
        .dump_ack_en       = false,
    };

    ESP_ERROR_CHECK(esp_wifi_set_csi_config(&csi_config));
    ESP_ERROR_CHECK(esp_wifi_set_csi_rx_cb(wifi_csi_rx_cb, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_csi(true));

    s_started = true;
    xTaskCreatePinnedToCore(csi_worker_task, "csi_worker", 4096, NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "Experimental Wi-Fi CSI sensor started.");
}

void csi_sensor_get_status(csi_status_t *out_status)
{
    if (!out_status) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        out_status->enabled = s_started;
        out_status->current_score = s_current_score;
        out_status->threshold = s_threshold;
        out_status->latest_rssi = s_latest_rssi;
        out_status->latest_pps = s_latest_pps;
        out_status->motion_detected = (s_last_motion_us > 0) &&
            ((now_us - s_last_motion_us) < ((int64_t)CONFIG_CSI_HOLD_SEC * 1000000LL));
        xSemaphoreGive(s_csi_mutex);
    } else {
        memset(out_status, 0, sizeof(*out_status));
    }
}

int csi_sensor_get_graph_count(void)
{
    int count = 0;
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        count = s_graph_count;
        xSemaphoreGive(s_csi_mutex);
    }
    return count;
}

static int copy_ring_slice(void *dst, const void *ring, size_t elem_size,
                           int capacity, int head, int count, int offset, int max_count)
{
    if (!dst || offset < 0 || max_count <= 0 || offset >= count) {
        return 0;
    }
    int available = count - offset;
    int read_count = (available < max_count) ? available : max_count;
    int start_idx = (count < capacity) ? 0 : head;
    uint8_t *dst_bytes = (uint8_t *)dst;
    const uint8_t *ring_bytes = (const uint8_t *)ring;
    for (int i = 0; i < read_count; i++) {
        int idx = (start_idx + offset + i) % capacity;
        memcpy(dst_bytes + (size_t)i * elem_size, ring_bytes + (size_t)idx * elem_size, elem_size);
    }
    return read_count;
}

int csi_sensor_get_graph_samples_range(csi_graph_sample_t *out_samples, int offset, int max_count)
{
    int read_count = 0;
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        read_count = copy_ring_slice(out_samples, s_graph_buf, sizeof(csi_graph_sample_t),
                                     CONFIG_CSI_GRAPH_BUFFER_SIZE, s_graph_head, s_graph_count,
                                     offset, max_count);
        xSemaphoreGive(s_csi_mutex);
    }
    return read_count;
}

int csi_sensor_get_long_count(void)
{
    int count = 0;
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        count = s_long_count;
        xSemaphoreGive(s_csi_mutex);
    }
    return count;
}

int csi_sensor_get_long_samples_range(csi_long_sample_t *out_samples, int offset, int max_count)
{
    int read_count = 0;
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        read_count = copy_ring_slice(out_samples, s_long_buf, sizeof(csi_long_sample_t),
                                     CONFIG_CSI_LONG_BUFFER_SIZE, s_long_head, s_long_count,
                                     offset, max_count);
        xSemaphoreGive(s_csi_mutex);
    }
    return read_count;
}

void csi_sensor_set_threshold(float threshold)
{
    if (threshold < 0.5f) threshold = 0.5f;
    if (threshold > 50.0f) threshold = 50.0f;
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        s_threshold = threshold;
        xSemaphoreGive(s_csi_mutex);
    }
}

void csi_sensor_reset(void)
{
    if (s_csi_mutex) {
        xSemaphoreTake(s_csi_mutex, portMAX_DELAY);
        s_ema_initialized = false;
        s_graph_head = 0;
        s_graph_count = 0;
        s_current_score = 0.0f;
        s_last_motion_us = 0;
        xSemaphoreGive(s_csi_mutex);
    }
    if (s_csi_queue) {
        xQueueReset(s_csi_queue);
    }
}

#else // !CONFIG_CSI_EXPERIMENT_ENABLED

void csi_sensor_start(void) {}
void csi_sensor_get_status(csi_status_t *out_status) {
    if (out_status) memset(out_status, 0, sizeof(*out_status));
}
int csi_sensor_get_graph_count(void) { return 0; }
int csi_sensor_get_graph_samples_range(csi_graph_sample_t *out_samples, int offset, int max_count) { return 0; }
int csi_sensor_get_long_count(void) { return 0; }
int csi_sensor_get_long_samples_range(csi_long_sample_t *out_samples, int offset, int max_count) { return 0; }
void csi_sensor_set_threshold(float threshold) { (void)threshold; }
void csi_sensor_reset(void) {}

#endif // CONFIG_CSI_EXPERIMENT_ENABLED
