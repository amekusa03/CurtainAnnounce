#include "matter_notifier.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_http_client.h"
#include "app_config.h"

static const char *TAG = "MATTER_NOTIFY";

int matter_notifier_action_to_slot(announce_action_t action)
{
    switch (action) {
        case ANNOUNCE_WINTER_LIGHT_OPEN:
        case ANNOUNCE_SUMMER_COOL_OPEN:
            return MATTER_SLOT_CURTAIN_OPEN;

        case ANNOUNCE_WINTER_COLD_CLOSE:
        case ANNOUNCE_SUMMER_HOT_CLOSE:
            return MATTER_SLOT_CURTAIN_CLOSE;

        case ANNOUNCE_MIDDAY_VENT_OPEN:
        case ANNOUNCE_NIGHT_PURGE_OPEN:
            return MATTER_SLOT_WINDOW_OPEN;

        case ANNOUNCE_WINTER_WINDOW_CLOSE:
        case ANNOUNCE_MORNING_WINDOW_CLOSE:
            return MATTER_SLOT_WINDOW_CLOSE;

        default:
            return 0;
    }
}

esp_err_t matter_notifier_send_slot(int slot)
{
    if (slot < 1 || slot > MATTER_SLOT_TEST) {
        ESP_LOGW(TAG, "Invalid Matter announce slot: %d", slot);
        return ESP_ERR_INVALID_ARG;
    }

    char payload[32];
    snprintf(payload, sizeof(payload), "{\"slot\":%d}", slot);

    ESP_LOGI(TAG, "Sending Matter announce slot %d to %s", slot, CONFIG_MATTER_ANNOUNCE_URL);

    esp_http_client_config_t config = {
        .url = CONFIG_MATTER_ANNOUNCE_URL,
        .timeout_ms = 5000,
        .method = HTTP_METHOD_POST,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Failed to init HTTP client");
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, payload, strlen(payload));

    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK) {
        int status_code = esp_http_client_get_status_code(client);
        if (status_code >= 200 && status_code < 300) {
            ESP_LOGI(TAG, "Matter bridge accepted slot %d (HTTP %d)", slot, status_code);
        } else {
            ESP_LOGW(TAG, "Matter bridge returned HTTP %d for slot %d", status_code, slot);
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGE(TAG, "Failed to POST to Matter bridge (%s): %s",
                 CONFIG_MATTER_ANNOUNCE_URL, esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return err;
}
