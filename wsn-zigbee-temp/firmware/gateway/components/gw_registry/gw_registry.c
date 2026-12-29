#include "gw_registry.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "gw_time.h"

static const char *TAG = "gw_reg";

static SemaphoreHandle_t s_mtx = NULL;
static gw_node_entry_t s_nodes[GW_MAX_NODES];
static gw_zb_meta_t s_zb_meta = {0};

/* Circular queues */
static gw_reading_record_t s_rq[GW_READING_QUEUE_CAP];
static size_t s_rq_head = 0, s_rq_cnt = 0;

static gw_event_record_t s_eq[GW_EVENT_QUEUE_CAP];
static size_t s_eq_head = 0, s_eq_cnt = 0;

static gw_ping_record_t s_pq[GW_PING_QUEUE_CAP];
static size_t s_pq_head = 0, s_pq_cnt = 0;

static gw_cmd_ack_record_t s_aq[GW_CMD_ACK_QUEUE_CAP];
static size_t s_aq_head = 0, s_aq_cnt = 0;

static gw_ota_progress_record_t s_oq[GW_OTA_QUEUE_CAP];
static size_t s_oq_head = 0, s_oq_cnt = 0;

static int16_t resolve_parent_node_id_unlocked(uint16_t parent_short)
{
    if (parent_short == 0x0000U) {
        return 0; /* Gateway Coordinator */
    }
    if (parent_short >= 0xFFF8U) {
        return -1;
    }
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        if (s_nodes[i].used && s_nodes[i].short_addr == parent_short) {
            return (int16_t)s_nodes[i].node_id;
        }
    }
    return -1;
}

static void refresh_all_parent_ids_unlocked(void)
{
    uint8_t known = 0;
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        if (s_nodes[i].used) {
            known++;
            s_nodes[i].parent_node_id = resolve_parent_node_id_unlocked(s_nodes[i].parent_short);
            /* Refine hop count when parent is a known 1-hop Relay */
            if (s_nodes[i].parent_short == 0x0000U) {
                s_nodes[i].hops = 1;
            } else if (s_nodes[i].parent_node_id > 0) {
                for (size_t j = 0; j < GW_MAX_NODES; j++) {
                    if (s_nodes[j].used && s_nodes[j].node_id == (uint8_t)s_nodes[i].parent_node_id) {
                        uint8_t ph = (s_nodes[j].hops >= 1) ? s_nodes[j].hops : 1;
                        s_nodes[i].hops = (uint8_t)(ph + 1U);
                        break;
                    }
                }
            }
        }
    }
    s_zb_meta.nodes_known = known;
}

static void push_event_unlocked(const char *type, int16_t node_id, const char *detail)
{
    if (s_eq_cnt == GW_EVENT_QUEUE_CAP) {
        s_eq_head = (s_eq_head + 1U) % GW_EVENT_QUEUE_CAP;
        s_eq_cnt--;
    }
    size_t tail = (s_eq_head + s_eq_cnt) % GW_EVENT_QUEUE_CAP;
    s_eq[tail].ts_ms = gw_time_now_ms();
    strncpy(s_eq[tail].type, type ? type : "info", sizeof(s_eq[tail].type) - 1);
    s_eq[tail].type[sizeof(s_eq[tail].type) - 1] = '\0';
    s_eq[tail].node_id = node_id;
    strncpy(s_eq[tail].detail, detail ? detail : "", sizeof(s_eq[tail].detail) - 1);
    s_eq[tail].detail[sizeof(s_eq[tail].detail) - 1] = '\0';
    s_eq_cnt++;
}

void gw_registry_init(void)
{
    s_mtx = xSemaphoreCreateMutex();
    memset(s_nodes, 0, sizeof(s_nodes));
    printf("[CSV_HEADER],gw_rx_ms,node_id,role,short_addr,boot_id,seq,temp_c,hops,parent_short,parent_node_id,rssi,lqi,retry,flags\n");
}

void gw_registry_set_zb_meta(uint16_t pan_id, uint8_t channel, uint16_t permit_join_s)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    s_zb_meta.pan_id = pan_id;
    s_zb_meta.channel = channel;
    s_zb_meta.permit_join_s = permit_join_s;
    xSemaphoreGive(s_mtx);
}

void gw_registry_get_zb_meta(gw_zb_meta_t *out)
{
    if (!out) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    *out = s_zb_meta;
    xSemaphoreGive(s_mtx);
}

bool gw_registry_ingest_telemetry(const wsn_telemetry_pkt_t *pkt, uint16_t src_short,
                                  int8_t gw_hop_rssi, uint8_t gw_hop_lqi)
{
    if (!pkt || pkt->node_id == 0) {
        return false;
    }

    int64_t now_ms = gw_time_now_ms();
    int64_t up_ms = esp_timer_get_time() / 1000LL;
    bool is_relay = (pkt->flags & WSN_FLAG_IS_RELAY) != 0;

    xSemaphoreTake(s_mtx, portMAX_DELAY);

    /* Locate or allocate node slot */
    gw_node_entry_t *nd = NULL;
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        if (s_nodes[i].used && s_nodes[i].node_id == pkt->node_id) {
            nd = &s_nodes[i];
            break;
        }
    }
    bool first_time = false;
    if (!nd) {
        for (size_t i = 0; i < GW_MAX_NODES; i++) {
            if (!s_nodes[i].used) {
                nd = &s_nodes[i];
                memset(nd, 0, sizeof(*nd));
                nd->used = true;
                nd->node_id = pkt->node_id;
                nd->parent_node_id = -1;
                strncpy(nd->fw, WSN_FW_VERSION_STR, sizeof(nd->fw) - 1);
                first_time = true;
                break;
            }
        }
    }
    if (!nd) {
        xSemaphoreGive(s_mtx);
        return false;
    }

    /* Duplicate check over (boot_id, recent_seqs[]) */
    bool is_dup = false;
    if (!first_time && nd->last_boot_id == pkt->boot_id) {
        for (size_t k = 0; k < GW_DUP_SEQ_HISTORY; k++) {
            if (nd->recent_seqs[k] != 0 && nd->recent_seqs[k] == pkt->seq) {
                is_dup = true;
                break;
            }
        }
    } else if (nd->last_boot_id != pkt->boot_id) {
        memset(nd->recent_seqs, 0, sizeof(nd->recent_seqs));
        nd->recent_seq_idx = 0;
        nd->last_boot_id = pkt->boot_id;
    }

    /* Select link RSSI/LQI:
     *  - If 1-hop directly to Coordinator (parent_short == 0x0000) and Coordinator neighbor RSSI is valid,
     *    prefer Coordinator-measured RSSI/LQI; otherwise use node's measured parent link RSSI/LQI.
     */
    int8_t eff_rssi = (pkt->parent_rssi != -127 && pkt->parent_rssi != 0) ? pkt->parent_rssi : gw_hop_rssi;
    uint8_t eff_lqi = (pkt->parent_lqi > 0) ? pkt->parent_lqi : gw_hop_lqi;
    if (pkt->parent_short == 0x0000U && gw_hop_rssi != -127) {
        eff_rssi = gw_hop_rssi;
        if (gw_hop_lqi > 0) {
            eff_lqi = gw_hop_lqi;
        }
    }

    bool was_offline = (!first_time && !nd->online);
    uint16_t prev_parent = nd->parent_short;

    wsn_ieee_to_str(pkt->ieee, nd->ieee_str);
    nd->short_addr = src_short;
    nd->is_relay = is_relay;
    nd->parent_short = pkt->parent_short;
    nd->hops = (pkt->hops >= 1) ? pkt->hops : ((pkt->parent_short == 0x0000U) ? 1U : 2U);
    nd->rssi = eff_rssi;
    nd->lqi = eff_lqi;
    nd->online = true;
    nd->last_seen_ms = now_ms;
    nd->last_seen_up_ms = up_ms;
    nd->report_period_s = pkt->report_period_s;
    nd->sample_period_s = pkt->sample_period_s;
    nd->alert_high_c = pkt->alert_high_c100 / 100.0f;
    nd->alert_low_c = pkt->alert_low_c100 / 100.0f;

    refresh_all_parent_ids_unlocked();

    if (first_time) {
        char det[96];
        snprintf(det, sizeof(det), "role=%s short=0x%04X parent=0x%04X hops=%u",
                 is_relay ? "relay" : "leaf", src_short, nd->parent_short, nd->hops);
        push_event_unlocked("node_joined", nd->node_id, det);
    } else if (was_offline) {
        char det[96];
        snprintf(det, sizeof(det), "recovered via parent=0x%04X (hops=%u)", nd->parent_short, nd->hops);
        push_event_unlocked(is_relay ? "relay_recovered" : "node_online", nd->node_id, det);
    }

    if (!first_time && prev_parent != 0xFFFFU && prev_parent != nd->parent_short) {
        char det[96];
        snprintf(det, sizeof(det), "rerouted parent 0x%04X -> 0x%04X (parent_node=%d, hops=%u)",
                 prev_parent, nd->parent_short, (int)nd->parent_node_id, nd->hops);
        push_event_unlocked("route_changed", nd->node_id, det);
        ESP_LOGW(TAG, "Node %u %s", nd->node_id, det);
    }

    if (is_dup) {
        char det[64];
        snprintf(det, sizeof(det), "dup boot=%u seq=%lu dropped", pkt->boot_id, (unsigned long)pkt->seq);
        push_event_unlocked("duplicate_dropped", nd->node_id, det);
        xSemaphoreGive(s_mtx);
        ESP_LOGI(TAG, "Dropped duplicate from node %u (boot=%u seq=%lu)",
                 pkt->node_id, pkt->boot_id, (unsigned long)pkt->seq);
        return false;
    }

    /* Record seq into LRU ring */
    nd->recent_seqs[nd->recent_seq_idx] = pkt->seq;
    nd->recent_seq_idx = (uint8_t)((nd->recent_seq_idx + 1U) % GW_DUP_SEQ_HISTORY);

    /* Enqueue reading for HTTP sync */
    if (s_rq_cnt == GW_READING_QUEUE_CAP) {
        s_rq_head = (s_rq_head + 1U) % GW_READING_QUEUE_CAP;
        s_rq_cnt--;
    }
    size_t rtail = (s_rq_head + s_rq_cnt) % GW_READING_QUEUE_CAP;
    gw_reading_record_t *rec = &s_rq[rtail];
    rec->node_id = nd->node_id;
    memcpy(rec->ieee_str, nd->ieee_str, sizeof(rec->ieee_str));
    rec->short_addr = src_short;
    rec->is_relay = is_relay;
    rec->boot_id = pkt->boot_id;
    rec->seq = pkt->seq;
    rec->node_uptime_ms = pkt->uptime_ms;
    rec->temp_c = pkt->temp_c100 / 100.0f;
    rec->flags = pkt->flags;
    rec->retry = pkt->retry;
    rec->period_s = pkt->report_period_s;
    rec->hops = nd->hops;
    rec->parent_short = nd->parent_short;
    rec->rssi = nd->rssi;
    rec->lqi = nd->lqi;
    rec->gw_rx_ms = now_ms;
    s_rq_cnt++;

    int16_t p_nid = nd->parent_node_id;
    xSemaphoreGive(s_mtx);

    /* Structured USB Serial CSV output for lab Test Plans T1..T8 */
    printf("[CSV_RAW],%lld,%u,%s,0x%04X,%u,%lu,%.2f,%u,0x%04X,%d,%d,%u,%u,0x%02X\n",
           (long long)now_ms, rec->node_id, is_relay ? "relay" : "leaf",
           rec->short_addr, rec->boot_id, (unsigned long)rec->seq,
           rec->temp_c, rec->hops, rec->parent_short, (int)p_nid,
           (int)rec->rssi, rec->lqi, rec->retry, rec->flags);
    return true;
}

bool gw_registry_find_short_by_node_id(uint8_t node_id, uint16_t *out_short, bool *out_is_relay)
{
    bool found = false;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        if (s_nodes[i].used && s_nodes[i].node_id == node_id) {
            if (out_short) {
                *out_short = s_nodes[i].short_addr;
            }
            if (out_is_relay) {
                *out_is_relay = s_nodes[i].is_relay;
            }
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_mtx);
    return found;
}

int16_t gw_registry_find_node_id_by_short(uint16_t short_addr)
{
    int16_t id = -1;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    id = resolve_parent_node_id_unlocked(short_addr);
    xSemaphoreGive(s_mtx);
    return id;
}

void gw_registry_push_event(const char *type, int16_t node_id, const char *detail)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    push_event_unlocked(type, node_id, detail);
    xSemaphoreGive(s_mtx);
}

void gw_registry_push_ping(const gw_ping_record_t *ping)
{
    if (!ping) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_pq_cnt == GW_PING_QUEUE_CAP) {
        s_pq_head = (s_pq_head + 1U) % GW_PING_QUEUE_CAP;
        s_pq_cnt--;
    }
    size_t tail = (s_pq_head + s_pq_cnt) % GW_PING_QUEUE_CAP;
    s_pq[tail] = *ping;
    s_pq_cnt++;
    xSemaphoreGive(s_mtx);
}

void gw_registry_push_cmd_ack(uint32_t cmd_id, const char *status, const char *detail)
{
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_aq_cnt == GW_CMD_ACK_QUEUE_CAP) {
        s_aq_head = (s_aq_head + 1U) % GW_CMD_ACK_QUEUE_CAP;
        s_aq_cnt--;
    }
    size_t tail = (s_aq_head + s_aq_cnt) % GW_CMD_ACK_QUEUE_CAP;
    s_aq[tail].cmd_id = cmd_id;
    strncpy(s_aq[tail].status, status ? status : "ok", sizeof(s_aq[tail].status) - 1);
    s_aq[tail].status[sizeof(s_aq[tail].status) - 1] = '\0';
    strncpy(s_aq[tail].detail, detail ? detail : "", sizeof(s_aq[tail].detail) - 1);
    s_aq[tail].detail[sizeof(s_aq[tail].detail) - 1] = '\0';
    s_aq_cnt++;
    xSemaphoreGive(s_mtx);
}

void gw_registry_push_ota_progress(const gw_ota_progress_record_t *progress)
{
    if (!progress) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (s_oq_cnt == GW_OTA_QUEUE_CAP) {
        s_oq_head = (s_oq_head + 1U) % GW_OTA_QUEUE_CAP;
        s_oq_cnt--;
    }
    size_t tail = (s_oq_head + s_oq_cnt) % GW_OTA_QUEUE_CAP;
    s_oq[tail] = *progress;
    s_oq[tail].state[sizeof(s_oq[tail].state) - 1] = '\0';
    s_oq[tail].detail[sizeof(s_oq[tail].detail) - 1] = '\0';
    s_oq_cnt++;
    xSemaphoreGive(s_mtx);
}

void gw_registry_set_node_fw(uint8_t node_id, const char *fw)
{
    if (!fw) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        if (s_nodes[i].used && s_nodes[i].node_id == node_id) {
            strncpy(s_nodes[i].fw, fw, sizeof(s_nodes[i].fw) - 1);
            s_nodes[i].fw[sizeof(s_nodes[i].fw) - 1] = '\0';
            break;
        }
    }
    xSemaphoreGive(s_mtx);
}

void gw_registry_tick_liveness(void)
{
    int64_t up_ms = esp_timer_get_time() / 1000LL;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < GW_MAX_NODES; i++) {
        gw_node_entry_t *nd = &s_nodes[i];
        if (!nd->used || !nd->online) {
            continue;
        }
        uint32_t per_s = (nd->report_period_s >= 5) ? nd->report_period_s : 30U;
        int64_t timeout_ms = (int64_t)(3U * per_s + 15U) * 1000LL;
        int64_t silent_ms = up_ms - nd->last_seen_up_ms;
        if (silent_ms > timeout_ms) {
            nd->online = false;
            char det[96];
            snprintf(det, sizeof(det), "no packet for %lld s (timeout %lld s)",
                     (long long)(silent_ms / 1000LL), (long long)(timeout_ms / 1000LL));
            push_event_unlocked(nd->is_relay ? "relay_lost" : "node_offline", nd->node_id, det);
            ESP_LOGW(TAG, "Liveness alert: node %u (%s) OFFLINE (%s)",
                     nd->node_id, nd->is_relay ? "RELAY" : "LEAF", det);
        }
    }
    xSemaphoreGive(s_mtx);
}

size_t gw_registry_snapshot_nodes(gw_node_entry_t *out, size_t max_items)
{
    size_t n = 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    for (size_t i = 0; i < GW_MAX_NODES && n < max_items; i++) {
        if (s_nodes[i].used) {
            out[n++] = s_nodes[i];
        }
    }
    xSemaphoreGive(s_mtx);
    return n;
}

#define DEFINE_PEEK_POP(NAME, TYPE, ARR, CAP, HEAD, CNT)                \
    size_t gw_registry_peek_##NAME(TYPE *out, size_t max_items)         \
    {                                                                   \
        size_t n = 0;                                                   \
        xSemaphoreTake(s_mtx, portMAX_DELAY);                           \
        while (n < CNT && n < max_items) {                              \
            out[n] = ARR[(HEAD + n) % CAP];                             \
            n++;                                                        \
        }                                                               \
        xSemaphoreGive(s_mtx);                                          \
        return n;                                                       \
    }                                                                   \
    void gw_registry_pop_##NAME(size_t count)                           \
    {                                                                   \
        xSemaphoreTake(s_mtx, portMAX_DELAY);                           \
        if (count >= CNT) {                                             \
            HEAD = 0;                                                   \
            CNT = 0;                                                    \
        } else {                                                        \
            HEAD = (HEAD + count) % CAP;                                \
            CNT -= count;                                               \
        }                                                               \
        xSemaphoreGive(s_mtx);                                          \
    }

DEFINE_PEEK_POP(readings, gw_reading_record_t, s_rq, GW_READING_QUEUE_CAP, s_rq_head, s_rq_cnt)
DEFINE_PEEK_POP(events,   gw_event_record_t,   s_eq, GW_EVENT_QUEUE_CAP,   s_eq_head, s_eq_cnt)
DEFINE_PEEK_POP(pings,    gw_ping_record_t,    s_pq, GW_PING_QUEUE_CAP,    s_pq_head, s_pq_cnt)
DEFINE_PEEK_POP(cmd_acks, gw_cmd_ack_record_t, s_aq, GW_CMD_ACK_QUEUE_CAP, s_aq_head, s_aq_cnt)
DEFINE_PEEK_POP(ota_progress, gw_ota_progress_record_t, s_oq, GW_OTA_QUEUE_CAP, s_oq_head, s_oq_cnt)

bool gw_registry_has_urgent_data(void)
{
    bool has;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    has = (s_rq_cnt > 0) || (s_eq_cnt > 0) || (s_pq_cnt > 0) || (s_aq_cnt > 0) ||
          (s_oq_cnt > 0);
    xSemaphoreGive(s_mtx);
    return has;
}
