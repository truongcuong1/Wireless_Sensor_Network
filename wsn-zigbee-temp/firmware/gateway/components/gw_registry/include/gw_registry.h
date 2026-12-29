#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "wsn_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GW_MAX_NODES            16
#define GW_READING_QUEUE_CAP    128
#define GW_EVENT_QUEUE_CAP      64
#define GW_PING_QUEUE_CAP       64
#define GW_CMD_ACK_QUEUE_CAP    32
#define GW_OTA_QUEUE_CAP        16
#define GW_DUP_SEQ_HISTORY      8

typedef struct {
    bool     used;
    uint8_t  node_id;
    char     ieee_str[24];
    uint16_t short_addr;
    bool     is_relay;
    uint16_t parent_short;
    int16_t  parent_node_id;    /* 0 = Gateway, 1..5 = Relay node_id, -1 = unknown */
    uint8_t  hops;
    uint8_t  lqi;
    int8_t   rssi;
    bool     online;
    int64_t  last_seen_ms;
    int64_t  last_seen_up_ms;
    uint16_t report_period_s;
    uint16_t sample_period_s;
    float    alert_high_c;
    float    alert_low_c;
    char     fw[32];            /* Last known node firmware version */

    /* Duplicate suppression state (LRU window over (boot_id, seq)) */
    uint16_t last_boot_id;
    uint32_t recent_seqs[GW_DUP_SEQ_HISTORY];
    uint8_t  recent_seq_idx;
} gw_node_entry_t;

typedef struct {
    uint8_t  node_id;
    char     ieee_str[24];
    uint16_t short_addr;
    bool     is_relay;
    uint16_t boot_id;
    uint32_t seq;
    uint32_t node_uptime_ms;
    float    temp_c;
    uint8_t  flags;
    uint8_t  retry;
    uint16_t period_s;
    uint8_t  hops;
    uint16_t parent_short;
    int8_t   rssi;
    uint8_t  lqi;
    int64_t  gw_rx_ms;
} gw_reading_record_t;

typedef struct {
    int64_t ts_ms;
    char    type[24];
    int16_t node_id;            /* -1 if network-wide event */
    char    detail[96];
} gw_event_record_t;

typedef struct {
    int64_t  ts_ms;
    uint8_t  node_id;
    uint16_t token;
    float    rtt_ms;
    float    aps_ack_ms;
    uint8_t  hops;
    bool     ok;
} gw_ping_record_t;

typedef struct {
    uint32_t cmd_id;
    char     status[12];        /* "ok" or "fail" */
    char     detail[64];
} gw_cmd_ack_record_t;

typedef struct {
    uint32_t job_id;
    uint32_t image_id;
    uint8_t  node_id;
    char     state[16];         /* downloading|pushing|success|failed|aborted */
    uint32_t offset;
    uint32_t total;
    char     detail[96];
} gw_ota_progress_record_t;

typedef struct {
    uint16_t pan_id;
    uint8_t  channel;
    uint16_t permit_join_s;
    uint8_t  nodes_known;
} gw_zb_meta_t;

void gw_registry_init(void);

void gw_registry_set_zb_meta(uint16_t pan_id, uint8_t channel, uint16_t permit_join_s);
void gw_registry_get_zb_meta(gw_zb_meta_t *out);

/**
 * @brief Ingest a telemetry frame from Zigbee: updates node table, resolves multi-hop
 *        parent_node_id, checks duplicate cache, logs raw CSV line, and enqueues for HTTP sync.
 * @return true if accepted (new), false if duplicate dropped.
 */
bool gw_registry_ingest_telemetry(const wsn_telemetry_pkt_t *pkt, uint16_t src_short,
                                  int8_t gw_hop_rssi, uint8_t gw_hop_lqi);

/**
 * @brief Lookup current 16-bit Zigbee short address of a logical node_id (1..5).
 */
bool gw_registry_find_short_by_node_id(uint8_t node_id, uint16_t *out_short, bool *out_is_relay);

/**
 * @brief Lookup logical node_id from 16-bit short address (0 for 0x0000, -1 if unknown).
 */
int16_t gw_registry_find_node_id_by_short(uint16_t short_addr);

void gw_registry_push_event(const char *type, int16_t node_id, const char *detail);
void gw_registry_push_ping(const gw_ping_record_t *ping);
void gw_registry_push_cmd_ack(uint32_t cmd_id, const char *status, const char *detail);
void gw_registry_push_ota_progress(const gw_ota_progress_record_t *progress);

/** @brief Remember the firmware version now running on a node (after OTA). */
void gw_registry_set_node_fw(uint8_t node_id, const char *fw);

/**
 * @brief Periodic liveness check (detects node_offline / relay_lost when silence > 3*period + 15 s).
 */
void gw_registry_tick_liveness(void);

/* Snapshot & Batch Peek/Pop for HTTP Sync */
size_t gw_registry_snapshot_nodes(gw_node_entry_t *out, size_t max_items);

size_t gw_registry_peek_readings(gw_reading_record_t *out, size_t max_items);
void   gw_registry_pop_readings(size_t count);

size_t gw_registry_peek_events(gw_event_record_t *out, size_t max_items);
void   gw_registry_pop_events(size_t count);

size_t gw_registry_peek_pings(gw_ping_record_t *out, size_t max_items);
void   gw_registry_pop_pings(size_t count);

size_t gw_registry_peek_cmd_acks(gw_cmd_ack_record_t *out, size_t max_items);
void   gw_registry_pop_cmd_acks(size_t count);

size_t gw_registry_peek_ota_progress(gw_ota_progress_record_t *out, size_t max_items);
void   gw_registry_pop_ota_progress(size_t count);

bool   gw_registry_has_urgent_data(void);

#ifdef __cplusplus
}
#endif
