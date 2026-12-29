#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "wsn_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* OTA receiver for the node (sleepy end device or router).
 *
 * The gateway serves the image over the WSN custom cluster in 32-byte chunks
 * (WSN_CMD_OTA_START/DATA/END) after the node asks for them with
 * WSN_CMD_OTA_PULL(next_seq). This component owns the esp_ota_* session:
 * it writes the chunks into the inactive OTA slot, checks the whole-image
 * CRC32, verifies the image with esp_ota_end() and switches the boot
 * partition. The caller (node_zb) only builds/validates the frames, sends
 * the PULL requests and the WSN_CMD_OTA_ACK result.
 *
 * Anti-brick behaviour:
 *  - a session that never completes is simply not marked bootable, so the
 *    running image keeps booting;
 *  - a freshly booted OTA image stays ESP_OTA_IMG_PENDING_VERIFY until the
 *    node joins the network AND gets one telemetry ACK (node_ota_tick()).
 *    If that does not happen within CONFIG_WSN_OTA_VERIFY_TIMEOUT_S, the
 *    bootloader rolls back to the previous slot automatically.
 */

/** @brief Inspect the running partition and arm the rollback watchdog. */
esp_err_t node_ota_init(void);

/**
 * @brief Open a new OTA session.
 * @return WSN_OTA_STATUS_OK or WSN_OTA_STATUS_ERR_{STATE,PARAM,WRITE}.
 */
uint8_t node_ota_begin(const wsn_ota_start_pkt_t *start);

/**
 * @brief Write one chunk.
 * @param pull_now Set true when the node should send WSN_CMD_OTA_PULL now
 *                 (window boundary, gap, or image complete). May be NULL.
 * @return WSN_OTA_STATUS_*; ERR_STATE/ERR_PARAM are recoverable by the
 *         gateway (it resends from node_ota_next_seq()), ERR_WRITE is fatal.
 */
uint8_t node_ota_write(uint32_t session_id, uint16_t seq, const uint8_t *data,
                       uint8_t len, bool *pull_now);

/**
 * @brief Verify the complete image and select it for the next boot.
 * @return WSN_OTA_STATUS_OK (caller schedules reboot) or an ERR_* code.
 */
uint8_t node_ota_finish(const wsn_ota_end_pkt_t *end);

/** @brief Drop the active session and release the OTA handle. */
void node_ota_abort(void);

bool node_ota_in_progress(void);
uint32_t node_ota_session_id(void);
uint16_t node_ota_next_seq(void);

/**
 * @brief True when the PULL retry timer expired (lost window / lost PULL).
 *        Marks the PULL as sent; the caller must actually send it.
 */
bool node_ota_pull_due(uint32_t *session_id, uint16_t *next_seq);

/** @brief Mark that a PULL was just sent (immediate path in node_zb). */
void node_ota_note_pull_sent(void);

/** @brief True when this boot is an OTA image waiting for validation. */
bool node_ota_pending_verify(void);

/**
 * @brief Periodic validation hook, call every ~1 s from the app task.
 * @param joined          Node is currently joined to the Zigbee network.
 * @param telemetry_acked At least one telemetry packet was ACKed since boot.
 */
void node_ota_tick(bool joined, bool telemetry_acked);

/** @brief Reboot after @p delay_ms (lets the OTA END ACK leave the radio). */
void node_ota_schedule_reboot(uint32_t delay_ms);

#ifdef __cplusplus
}
#endif
