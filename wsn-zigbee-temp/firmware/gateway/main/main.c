#include <string.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gw_ota.h"
#include "gw_registry.h"
#include "gw_uplink.h"
#include "gw_wifi.h"
#include "gw_zb.h"
#include "nvs_flash.h"

static const char *TAG = "wsn_gw_main";

/* CONFIG_WSN_SERVER_SYNC_URL points at .../api/v1/gateway/sync; the OTA
 * downloader needs the origin part only. */
static void derive_server_base(const char *sync_url, char *out, size_t cap)
{
    static const char suffix[] = "/api/v1/gateway/sync";
    size_t n = strlen(sync_url);
    size_t sl = sizeof(suffix) - 1;
    if (n > sl && strcmp(sync_url + n - sl, suffix) == 0) {
        n -= sl;
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, sync_url, n);
    out[n] = '\0';
}

static void gw_button_monitor_task(void *arg)
{
    (void)arg;
    const gpio_num_t btn_io = (gpio_num_t)CONFIG_WSN_GW_BTN_GPIO;
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << btn_io),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    bool pressed = false;
    bool long_done = false;
    int64_t t_down = 0;

    while (true) {
        bool down = (gpio_get_level(btn_io) == 0);
        int64_t now = esp_timer_get_time();

        if (down && !pressed) {
            pressed = true;
            long_done = false;
            t_down = now;
        } else if (down && pressed && !long_done && (now - t_down) >= 4000000LL) {
            long_done = true;
            ESP_LOGW(TAG, "BOOT button held 4s -> Zigbee Factory Reset!");
            gw_zb_factory_reset();
        } else if (!down && pressed) {
            int64_t held = now - t_down;
            pressed = false;
            if (!long_done && held >= 50000LL) {
                ESP_LOGI(TAG, "BOOT short press -> opening Permit-Join for 180 s");
                (void)gw_zb_set_permit_join(false, 0x0000U, 180);
                gw_registry_push_event("permit_join", -1, "button opened permit_join 180s");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(80));
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "==============================================================");
    ESP_LOGI(TAG, " EE4552 WSN Gateway (%s) | SoC: ESP32-C6 (Zigbee + Wi-Fi 6)", CONFIG_WSN_GW_ID);
    ESP_LOGI(TAG, " Zigbee Ch: %d | Sync URL: %s", CONFIG_WSN_ZB_CHANNEL, CONFIG_WSN_SERVER_SYNC_URL);
    ESP_LOGI(TAG, "==============================================================");

    gw_registry_init();

    /* 1) Start Wi-Fi STA + RF Coexistence Arbitrator */
    ESP_ERROR_CHECK(gw_wifi_start(CONFIG_WSN_WIFI_SSID, CONFIG_WSN_WIFI_PASSWORD));

    /* 2) Start Zigbee 3.0 Coordinator (forms PAN & listens on Endpoint 10 / Cluster 0xFF10) */
    ESP_ERROR_CHECK(gw_zb_start((uint8_t)CONFIG_WSN_ZB_CHANNEL,
                                (int8_t)CONFIG_WSN_ZB_TX_POWER_DBM,
                                (uint8_t)CONFIG_WSN_BOOT_PERMIT_JOIN_S));

    /* 3) Start OTA worker (downloads firmware from server, streams to nodes) */
    static char s_server_base[192];
    derive_server_base(CONFIG_WSN_SERVER_SYNC_URL, s_server_base, sizeof(s_server_base));
    gw_ota_cfg_t ocfg = {
        .server_base_url = s_server_base,
        .gateway_key = CONFIG_WSN_GATEWAY_API_KEY,
    };
    ESP_ERROR_CHECK(gw_ota_start(&ocfg));

    /* 4) Start HTTP Uplink & Downlink Command Sync Worker */
    gw_uplink_cfg_t ucfg = {
        .gw_id = CONFIG_WSN_GW_ID,
        .sync_url = CONFIG_WSN_SERVER_SYNC_URL,
        .api_key = CONFIG_WSN_GATEWAY_API_KEY,
        .sync_period_ms = (uint32_t)CONFIG_WSN_GW_SYNC_PERIOD_MS,
    };
    ESP_ERROR_CHECK(gw_uplink_start(&ucfg));

    /* 5) Start physical BOOT button helper */
    xTaskCreate(gw_button_monitor_task, "gw_btn", 3072, NULL, 3, NULL);
}
