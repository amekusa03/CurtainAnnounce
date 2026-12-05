#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t timestamp;
    float score;
    int8_t rssi;
    uint16_t pkt_count;
} csi_graph_sample_t;

typedef struct {
    uint32_t timestamp;
    float avg_score;
    float max_score;
} csi_long_sample_t;

typedef struct {
    bool enabled;
    bool motion_detected;
    float current_score;
    float threshold;
    int8_t latest_rssi;
    uint16_t latest_pps;
} csi_status_t;

/**
 * @brief Initialize and start the experimental Wi-Fi CSI motion sensor.
 *        Must be called after wifi_manager_init_sta() has initialized Wi-Fi.
 */
void csi_sensor_start(void);

/**
 * @brief Get current CSI sensor status.
 */
void csi_sensor_get_status(csi_status_t *out_status);

/**
 * @brief Get number of 1-second CSI samples currently stored in the ring buffer.
 */
int csi_sensor_get_graph_count(void);

/**
 * @brief Read a range of 1-second CSI samples from the ring buffer (oldest first).
 */
int csi_sensor_get_graph_samples_range(csi_graph_sample_t *out_samples, int offset, int max_count);

/**
 * @brief Get number of 1-minute CSI summary samples stored (up to 24h).
 */
int csi_sensor_get_long_count(void);

/**
 * @brief Read a range of 1-minute CSI summary samples (oldest first).
 */
int csi_sensor_get_long_samples_range(csi_long_sample_t *out_samples, int offset, int max_count);

/**
 * @brief Set motion detection threshold live (clamped to valid range).
 */
void csi_sensor_set_threshold(float threshold);

/**
 * @brief Reset CSI baseline EMA and clear the short-term graph history.
 */
void csi_sensor_reset(void);
