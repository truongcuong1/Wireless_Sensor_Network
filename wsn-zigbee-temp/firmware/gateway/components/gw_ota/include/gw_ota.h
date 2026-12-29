#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *server_base_url;   /* e.g. http://192.168.1.10:8000, no trailing '/' */
    const char *gateway_key;       /* X-Gateway-Key value */
} gw_ota_cfg_t;

/**
 * @brief Start the OTA worker (queue + task). Call once after gw_zb_start().
 */
esp_err_t gw_ota_start(const gw_ota_cfg_t *cfg);

/**
 * @brief Queue an OTA job received from the server (command type "ota").
 *        The worker downloads the image into the staging partition, then
 *        streams it to the node. Completion is reported via cmd_ack and
 *        ota_progress records; this call returns immediately.
 */
esp_err_t gw_ota_start_job(uint32_t cmd_id, uint32_t job_id, uint32_t image_id,
                           uint8_t node_id, const char *version,
                           uint32_t image_size, uint32_t image_crc32);

/** @brief Huỷ job đang chạy (gửi OTA_ABORT tới node, báo fail lên server). */
esp_err_t gw_ota_abort_job(uint32_t job_id);

/** @brief True while an OTA job is queued or running. */
bool gw_ota_busy(void);

#ifdef __cplusplus
}
#endif
