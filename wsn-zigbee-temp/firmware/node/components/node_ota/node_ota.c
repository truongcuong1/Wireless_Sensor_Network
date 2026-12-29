#include "node_ota.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "node_ota";

#ifndef CONFIG_WSN_OTA_VERIFY_TIMEOUT_S
#define CONFIG_WSN_OTA_VERIFY_TIMEOUT_S 120
#endif

typedef struct {
    bool active;
    esp_ota_handle_t handle;
    const esp_partition_t *part;
    uint32_t session_id;
    uint32_t total_size;
    uint32_t offset;
    uint32_t expected_crc32;
    uint32_t running_crc32;
    uint16_t next_seq;
    uint8_t window_count;
    int64_t last_pull_ms;
    uint8_t failures;
} ota_ctx_t;

static ota_ctx_t s_ota;
static SemaphoreHandle_t s_lock = NULL;
static bool s_pending_verify = false;
static int64_t s_verify_start_ms = 0;

static void reset_session_locked(void)
{
    s_ota.active = false;
    s_ota.handle = 0;
    s_ota.part = NULL;
    s_ota.session_id = 0;
    s_ota.total_size = 0;
    s_ota.offset = 0;
    s_ota.expected_crc32 = 0;
    s_ota.running_crc32 = 0;
    s_ota.next_seq = 0;
    s_ota.window_count = 0;
    s_ota.last_pull_ms = 0;
    s_ota.failures = 0;
}

static void ensure_lock(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
    }
}

esp_err_t node_ota_init(void)
{
    ensure_lock();
    reset_session_locked();
    s_pending_verify = false;

    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_app_desc_t *app = esp_app_get_description();
    if (running) {
        ESP_LOGI(TAG, "Running app on partition '%s', fw=%s, built %s %s",
                 running->label, app ? app->version : "?",
                 app ? app->date : "?", app ? app->time : "?");

        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
            if (state == ESP_OTA_IMG_PENDING_VERIFY) {
                s_pending_verify = true;
                s_verify_start_ms = esp_timer_get_time() / 1000;
                ESP_LOGW(TAG, "OTA image in PENDING_VERIFY: waiting for first "
                              "telemetry ACK (timeout %d s)",
                         (int)CONFIG_WSN_OTA_VERIFY_TIMEOUT_S);
            } else {
                ESP_LOGI(TAG, "OTA state=%d (validated)", (int)state);
            }
        }
    } else {
        ESP_LOGW(TAG, "No running partition found");
    }
    return ESP_OK;
}

bool node_ota_in_progress(void)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_ota.active;
    xSemaphoreGive(s_lock);
    return active;
}

uint32_t node_ota_session_id(void)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t id = s_ota.session_id;
    xSemaphoreGive(s_lock);
    return id;
}

uint16_t node_ota_next_seq(void)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint16_t seq = s_ota.next_seq;
    xSemaphoreGive(s_lock);
    return seq;
}

bool node_ota_pull_due(uint32_t *session_id, uint16_t *next_seq)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool due = false;
    if (s_ota.active) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        if (now_ms - s_ota.last_pull_ms >= (int64_t)WSN_OTA_PULL_RETRY_MS) {
            s_ota.last_pull_ms = now_ms;
            if (session_id) {
                *session_id = s_ota.session_id;
            }
            if (next_seq) {
                *next_seq = s_ota.next_seq;
            }
            due = true;
        }
    }
    xSemaphoreGive(s_lock);
    return due;
}

void node_ota_note_pull_sent(void)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ota.active) {
        s_ota.last_pull_ms = esp_timer_get_time() / 1000;
    }
    xSemaphoreGive(s_lock);
}

bool node_ota_pending_verify(void)
{
    return s_pending_verify;
}

static void abort_session_locked(void)
{
    if (s_ota.active) {
        if (s_ota.handle) {
            esp_err_t err = esp_ota_abort(s_ota.handle);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "esp_ota_abort: %s", esp_err_to_name(err));
            }
        }
        ESP_LOGW(TAG, "OTA session %u aborted at %u/%u bytes",
                 (unsigned)s_ota.session_id, (unsigned)s_ota.offset,
                 (unsigned)s_ota.total_size);
    }
    reset_session_locked();
}

void node_ota_abort(void)
{
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    abort_session_locked();
    xSemaphoreGive(s_lock);
}

uint8_t node_ota_begin(const wsn_ota_start_pkt_t *start)
{
    if (!start) {
        return WSN_OTA_STATUS_ERR_PARAM;
    }
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* Retransmitted START for the session already open: idempotent OK. */
    if (s_ota.active && s_ota.session_id == start->session_id) {
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_OK;
    }
    /* A different session: replace the old one (new job supersedes). */
    if (s_ota.active) {
        abort_session_locked();
    }
    if (s_ota.failures >= 3U) {
        /* Too many esp_ota_begin() failures this boot; stop retrying to
         * avoid wearing the flash. Cleared on reboot. */
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_WRITE;
    }
    if (start->total_size < 1024U || start->total_size > WSN_OTA_MAX_IMAGE_BYTES) {
        ESP_LOGW(TAG, "Reject START: bad size %u", (unsigned)start->total_size);
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_PARAM;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        ESP_LOGE(TAG, "No OTA update partition (check partitions.csv)");
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_STATE;
    }
    if (start->total_size > part->size) {
        ESP_LOGW(TAG, "Image %u > partition '%s' size %u",
                 (unsigned)start->total_size, part->label, (unsigned)part->size);
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_PARAM;
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(part, start->total_size, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        s_ota.failures++;
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_WRITE;
    }

    reset_session_locked();
    s_ota.active = true;
    s_ota.handle = handle;
    s_ota.part = part;
    s_ota.session_id = start->session_id;
    s_ota.total_size = start->total_size;
    s_ota.expected_crc32 = start->image_crc32;
    s_ota.running_crc32 = wsn_crc32_begin();
    s_ota.last_pull_ms = esp_timer_get_time() / 1000;
    s_ota.failures = 0;

    ESP_LOGI(TAG, "OTA START session=%u image=%u size=%u crc=%08x part='%s'",
             (unsigned)start->session_id, (unsigned)start->image_id,
             (unsigned)start->total_size, (unsigned)start->image_crc32, part->label);
    xSemaphoreGive(s_lock);
    return WSN_OTA_STATUS_OK;
}

uint8_t node_ota_write(uint32_t session_id, uint16_t seq, const uint8_t *data,
                       uint8_t len, bool *pull_now)
{
    if (pull_now) {
        *pull_now = false;
    }
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (!s_ota.active || s_ota.session_id != session_id) {
        if (pull_now) {
            *pull_now = true;
        }
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_STATE;
    }
    if (!data || len == 0U || len > WSN_OTA_CHUNK_SIZE) {
        if (pull_now) {
            *pull_now = true;
        }
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_PARAM;
    }

    /* Duplicate (already written): ignore; the periodic PULL retry will ask
     * for more if this was the tail of a window that already arrived. */
    if (seq < s_ota.next_seq) {
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_OK;
    }
    /* Gap: an earlier chunk was lost. PULL immediately from next_seq. */
    if (seq > s_ota.next_seq) {
        if (pull_now) {
            *pull_now = true;
        }
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_OK;
    }
    if ((uint64_t)s_ota.offset + len > s_ota.total_size) {
        if (pull_now) {
            *pull_now = true;
        }
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_PARAM;
    }

    esp_err_t err = esp_ota_write(s_ota.handle, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write(seq=%u, off=%u) failed: %s",
                 (unsigned)seq, (unsigned)s_ota.offset, esp_err_to_name(err));
        if (pull_now) {
            *pull_now = true;
        }
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_WRITE;
    }

    s_ota.running_crc32 = wsn_crc32_update(s_ota.running_crc32, data, len);
    s_ota.offset += len;
    s_ota.next_seq++;
    s_ota.window_count++;

    if (s_ota.window_count >= WSN_OTA_WINDOW ||
        s_ota.offset >= s_ota.total_size) {
        s_ota.window_count = 0;
        if (pull_now) {
            *pull_now = true;
        }
        ESP_LOGI(TAG, "OTA RX %u/%u bytes (next_seq=%u)", (unsigned)s_ota.offset,
                 (unsigned)s_ota.total_size, (unsigned)s_ota.next_seq);
    }
    xSemaphoreGive(s_lock);
    return WSN_OTA_STATUS_OK;
}

uint8_t node_ota_finish(const wsn_ota_end_pkt_t *end)
{
    if (!end) {
        return WSN_OTA_STATUS_ERR_PARAM;
    }
    ensure_lock();
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (!s_ota.active || s_ota.session_id != end->session_id) {
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_STATE;
    }
    if (s_ota.offset != s_ota.total_size ||
        s_ota.next_seq != end->total_chunks) {
        ESP_LOGW(TAG, "OTA END early: %u/%u bytes, chunks %u/%u",
                 (unsigned)s_ota.offset, (unsigned)s_ota.total_size,
                 (unsigned)s_ota.next_seq, (unsigned)end->total_chunks);
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_PARAM;
    }
    uint32_t final_crc = wsn_crc32_end(s_ota.running_crc32);
    if (final_crc != s_ota.expected_crc32 || end->image_crc32 != s_ota.expected_crc32) {
        ESP_LOGE(TAG, "OTA CRC mismatch: calc=%08x start=%08x end=%08x",
                 (unsigned)final_crc, (unsigned)s_ota.expected_crc32,
                 (unsigned)end->image_crc32);
        abort_session_locked();
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_CRC;
    }

    esp_err_t err = esp_ota_end(s_ota.handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        reset_session_locked();
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_VERIFY;
    }
    err = esp_ota_set_boot_partition(s_ota.part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        reset_session_locked();
        xSemaphoreGive(s_lock);
        return WSN_OTA_STATUS_ERR_BOOT;
    }
    ESP_LOGI(TAG, "OTA image verified (crc=%08x) and selected: boot slot '%s', rebooting",
             (unsigned)final_crc, s_ota.part ? s_ota.part->label : "?");
    reset_session_locked();
    xSemaphoreGive(s_lock);
    return WSN_OTA_STATUS_OK;
}

void node_ota_tick(bool joined, bool telemetry_acked)
{
    if (!s_pending_verify) {
        return;
    }
    if (joined && telemetry_acked) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            s_pending_verify = false;
            ESP_LOGI(TAG, "OTA image confirmed valid after first telemetry ACK");
        } else {
            ESP_LOGW(TAG, "mark_app_valid failed: %s", esp_err_to_name(err));
        }
        return;
    }
    int64_t elapsed_ms = esp_timer_get_time() / 1000 - s_verify_start_ms;
    int64_t timeout_ms = (int64_t)CONFIG_WSN_OTA_VERIFY_TIMEOUT_S * 1000LL;
    if (elapsed_ms > timeout_ms) {
        ESP_LOGE(TAG, "OTA image not validated after %lld s: rolling back",
                 (long long)(elapsed_ms / 1000));
        s_pending_verify = false;
        esp_ota_mark_app_invalid_rollback_and_reboot();
        /* Only reached if rollback is impossible (no valid previous image). */
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    }
}

static void reboot_task(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    ESP_LOGW(TAG, "Rebooting into the new image in %u ms", (unsigned)delay_ms);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    esp_restart();
}

void node_ota_schedule_reboot(uint32_t delay_ms)
{
    xTaskCreate(reboot_task, "ota_reboot", 2560, (void *)(uintptr_t)delay_ms, 5, NULL);
}
