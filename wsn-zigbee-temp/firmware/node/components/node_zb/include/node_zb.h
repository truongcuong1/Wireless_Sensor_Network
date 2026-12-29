#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "wsn_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     joined;
    uint16_t self_short;
    uint16_t pan_id;
    uint8_t  channel;
    uint8_t  ieee[8];
    uint16_t parent_short;  /* Next-hop / Parent short address (0x0000 = Coordinator) */
    uint8_t  hops;          /* Estimated hop count to Coordinator (1, 2, 3...) */
    int8_t   parent_rssi;   /* Link RSSI (dBm) toward parent/next-hop */
    uint8_t  parent_lqi;    /* Link LQI (0..255) toward parent/next-hop */
} node_link_info_t;

typedef struct {
    void (*on_telemetry_ack)(const wsn_telemetry_ack_pkt_t *ack);
    void (*on_set_config)(const wsn_cfg_pkt_t *cfg_cmd);
    void (*on_identify)(const wsn_identify_pkt_t *id_cmd);
} node_zb_callbacks_t;

/**
 * @brief Initialize Zigbee platform, power management (Light Sleep for ZED),
 *        and spawn the Zigbee main task.
 */
esp_err_t node_zb_start(uint8_t node_id, bool is_relay, int8_t tx_power_dbm,
                        uint8_t primary_channel, const node_zb_callbacks_t *cbs);

/**
 * @brief Return true when joined to a Zigbee PAN.
 */
bool node_zb_is_joined(void);

/**
 * @brief Query live NWK short address, IEEE EUI-64, Neighbor/Route table parent,
 *        estimated hop count, RSSI, and LQI (thread-safe).
 */
void node_zb_get_link_info(node_link_info_t *out);

/**
 * @brief Send packed WSN telemetry frame to Coordinator (0x0000) and update local
 *        standard ZCL Temperature Measurement (0x0402) MeasuredValue attribute.
 */
esp_err_t node_zb_send_telemetry(const wsn_telemetry_pkt_t *pkt);

/**
 * @brief Send command execution ACK (WSN_CMD_CONFIG_ACK) back to Coordinator (0x0000).
 */
esp_err_t node_zb_send_cmd_ack(uint32_t cmd_id, uint8_t node_id, uint8_t status);

/**
 * @brief Send an OTA pull request (WSN_CMD_OTA_PULL) to the Coordinator.
 *        Used by the app task to retry a lost data window.
 */
esp_err_t node_zb_send_ota_pull(uint32_t session_id, uint16_t next_seq);

/**
 * @brief On a Relay Router (ZR), open Permit-Joining locally for duration_s seconds
 *        so multi-hop Leaf nodes can associate specifically through this Relay (Test T3).
 */
esp_err_t node_zb_open_local_permit_join(uint8_t duration_s);

/**
 * @brief Trigger network rejoin/steering recovery when consecutive application ACKs fail (Test T6).
 */
void node_zb_request_rejoin(void);

/**
 * @brief Erase Zigbee persistent storage and reboot (triggered by 3s BOOT button hold).
 */
void node_zb_factory_reset(void);

#ifdef __cplusplus
}
#endif
