#include "gw_uplink.h"
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gw_cmd.h"
#include "gw_registry.h"
#include "gw_time.h"
#include "gw_wifi.h"
#include "wsn_proto.h"

static const char *TAG = "gw_uplink";

#define MAX_BATCH_READINGS  24
#define MAX_BATCH_EVENTS    16
#define MAX_BATCH_PINGS     16
#define MAX_BATCH_ACKS      16
#define MAX_BATCH_OTA        8
#define HTTP_RX_BUF_CAP     4096

static gw_uplink_cfg_t s_cfg;
static char s_gw_id[32];
static char s_sync_url[160];
static char s_api_key[96];

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} http_rx_ctx_t;

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    http_rx_ctx_t *rx = (http_rx_ctx_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && rx && rx->buf && evt->data_len > 0) {
        size_t avail = (rx->cap > rx->len + 1) ? (rx->cap - rx->len - 1) : 0;
        size_t copy = ((size_t)evt->data_len < avail) ? (size_t)evt->data_len : avail;
        if (copy > 0) {
            memcpy(rx->buf + rx->len, evt->data, copy);
            rx->len += copy;
            rx->buf[rx->len] = '\0';
        }
    }
    return ESP_OK;
}

static void perform_sync_once(void)
{
    if (!gw_wifi_is_connected() || strlen(s_sync_url) == 0) {
        return;
    }

    static gw_reading_record_t readings[MAX_BATCH_READINGS];
    static gw_node_entry_t     nodes[GW_MAX_NODES];
    static gw_event_record_t   events[MAX_BATCH_EVENTS];
    static gw_ping_record_t    pings[MAX_BATCH_PINGS];
    static gw_cmd_ack_record_t acks[MAX_BATCH_ACKS];
    static gw_ota_progress_record_t ota[MAX_BATCH_OTA];

    size_t n_read  = gw_registry_peek_readings(readings, MAX_BATCH_READINGS);
    size_t n_nodes = gw_registry_snapshot_nodes(nodes, GW_MAX_NODES);
    size_t n_ev    = gw_registry_peek_events(events, MAX_BATCH_EVENTS);
    size_t n_ping  = gw_registry_peek_pings(pings, MAX_BATCH_PINGS);
    size_t n_ack   = gw_registry_peek_cmd_acks(acks, MAX_BATCH_ACKS);
    size_t n_ota   = gw_registry_peek_ota_progress(ota, MAX_BATCH_OTA);

    gw_zb_meta_t zb_meta;
    gw_registry_get_zb_meta(&zb_meta);

    /* Build JSON request matching docs/api_contract.md Section 1 */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "gw_id", s_gw_id);
    cJSON_AddNumberToObject(root, "gw_epoch_ms", (double)gw_time_now_ms());
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));
    cJSON_AddNumberToObject(root, "wifi_rssi", gw_wifi_get_rssi());

    cJSON *j_zb = cJSON_CreateObject();
    cJSON_AddNumberToObject(j_zb, "pan_id", zb_meta.pan_id);
    cJSON_AddNumberToObject(j_zb, "channel", zb_meta.channel);
    cJSON_AddNumberToObject(j_zb, "permit_join_s", zb_meta.permit_join_s);
    cJSON_AddNumberToObject(j_zb, "nodes_known", zb_meta.nodes_known);
    cJSON_AddItemToObject(root, "zb", j_zb);

    cJSON *j_readings = cJSON_CreateArray();
    for (size_t i = 0; i < n_read; i++) {
        const gw_reading_record_t *r = &readings[i];
        cJSON *jr = cJSON_CreateObject();
        cJSON_AddNumberToObject(jr, "node_id", r->node_id);
        cJSON_AddStringToObject(jr, "ieee", r->ieee_str);
        cJSON_AddNumberToObject(jr, "short_addr", r->short_addr);
        cJSON_AddStringToObject(jr, "role", r->is_relay ? "relay" : "leaf");
        cJSON_AddNumberToObject(jr, "boot_id", r->boot_id);
        cJSON_AddNumberToObject(jr, "seq", r->seq);
        cJSON_AddNumberToObject(jr, "node_uptime_ms", r->node_uptime_ms);
        cJSON_AddNumberToObject(jr, "temp_c", (double)r->temp_c);
        cJSON_AddNumberToObject(jr, "flags", r->flags);
        cJSON_AddNumberToObject(jr, "retry", r->retry);
        cJSON_AddNumberToObject(jr, "period_s", r->period_s);
        cJSON_AddNumberToObject(jr, "hops", r->hops);
        if (r->parent_short < 0xFFF8U) {
            cJSON_AddNumberToObject(jr, "parent_short", r->parent_short);
        }
        if (r->rssi != -127) {
            cJSON_AddNumberToObject(jr, "rssi", r->rssi);
        }
        if (r->lqi > 0) {
            cJSON_AddNumberToObject(jr, "lqi", r->lqi);
        }
        cJSON_AddNumberToObject(jr, "gw_rx_ms", (double)r->gw_rx_ms);
        cJSON_AddItemToArray(j_readings, jr);
    }
    cJSON_AddItemToObject(root, "readings", j_readings);

    cJSON *j_nodes = cJSON_CreateArray();
    for (size_t i = 0; i < n_nodes; i++) {
        const gw_node_entry_t *nd = &nodes[i];
        cJSON *jn = cJSON_CreateObject();
        cJSON_AddNumberToObject(jn, "node_id", nd->node_id);
        cJSON_AddStringToObject(jn, "ieee", nd->ieee_str);
        cJSON_AddNumberToObject(jn, "short_addr", nd->short_addr);
        cJSON_AddStringToObject(jn, "role", nd->is_relay ? "relay" : "leaf");
        if (nd->parent_short < 0xFFF8U) {
            cJSON_AddNumberToObject(jn, "parent_short", nd->parent_short);
        }
        if (nd->parent_node_id >= 0) {
            cJSON_AddNumberToObject(jn, "parent_node_id", nd->parent_node_id);
        } else {
            cJSON_AddNullToObject(jn, "parent_node_id");
        }
        cJSON_AddNumberToObject(jn, "hops", nd->hops);
        if (nd->lqi > 0) {
            cJSON_AddNumberToObject(jn, "lqi", nd->lqi);
        }
        if (nd->rssi != -127) {
            cJSON_AddNumberToObject(jn, "rssi", nd->rssi);
        }
        cJSON_AddBoolToObject(jn, "online", nd->online);
        cJSON_AddNumberToObject(jn, "last_seen_ms", (double)nd->last_seen_ms);
        cJSON_AddNumberToObject(jn, "report_period_s", nd->report_period_s);
        cJSON_AddNumberToObject(jn, "sample_period_s", nd->sample_period_s);
        cJSON_AddNumberToObject(jn, "alert_high_c", (double)nd->alert_high_c);
        cJSON_AddNumberToObject(jn, "alert_low_c", (double)nd->alert_low_c);
        cJSON_AddStringToObject(jn, "fw", WSN_FW_VERSION_STR);
        cJSON_AddItemToArray(j_nodes, jn);
    }
    cJSON_AddItemToObject(root, "nodes", j_nodes);

    cJSON *j_events = cJSON_CreateArray();
    for (size_t i = 0; i < n_ev; i++) {
        cJSON *je = cJSON_CreateObject();
        cJSON_AddNumberToObject(je, "ts_ms", (double)events[i].ts_ms);
        cJSON_AddStringToObject(je, "type", events[i].type);
        if (events[i].node_id >= 0) {
            cJSON_AddNumberToObject(je, "node_id", events[i].node_id);
        } else {
            cJSON_AddNullToObject(je, "node_id");
        }
        cJSON_AddStringToObject(je, "detail", events[i].detail);
        cJSON_AddItemToArray(j_events, je);
    }
    cJSON_AddItemToObject(root, "events", j_events);

    cJSON *j_pings = cJSON_CreateArray();
    for (size_t i = 0; i < n_ping; i++) {
        cJSON *jp = cJSON_CreateObject();
        cJSON_AddNumberToObject(jp, "ts_ms", (double)pings[i].ts_ms);
        cJSON_AddNumberToObject(jp, "node_id", pings[i].node_id);
        cJSON_AddNumberToObject(jp, "token", pings[i].token);
        cJSON_AddNumberToObject(jp, "rtt_ms", (double)pings[i].rtt_ms);
        cJSON_AddNumberToObject(jp, "aps_ack_ms", (double)pings[i].aps_ack_ms);
        cJSON_AddNumberToObject(jp, "hops", pings[i].hops);
        cJSON_AddBoolToObject(jp, "ok", pings[i].ok);
        cJSON_AddItemToArray(j_pings, jp);
    }
    cJSON_AddItemToObject(root, "pings", j_pings);

    cJSON *j_acks = cJSON_CreateArray();
    for (size_t i = 0; i < n_ack; i++) {
        cJSON *ja = cJSON_CreateObject();
        cJSON_AddNumberToObject(ja, "cmd_id", acks[i].cmd_id);
        cJSON_AddStringToObject(ja, "status", acks[i].status);
        cJSON_AddStringToObject(ja, "detail", acks[i].detail);
        cJSON_AddItemToArray(j_acks, ja);
    }
    cJSON_AddItemToObject(root, "cmd_acks", j_acks);

    cJSON *j_ota = cJSON_CreateArray();
    for (size_t i = 0; i < n_ota; i++) {
        cJSON *jo = cJSON_CreateObject();
        cJSON_AddNumberToObject(jo, "job_id", ota[i].job_id);
        cJSON_AddNumberToObject(jo, "image_id", ota[i].image_id);
        cJSON_AddNumberToObject(jo, "node_id", ota[i].node_id);
        cJSON_AddStringToObject(jo, "state", ota[i].state);
        cJSON_AddNumberToObject(jo, "offset", (double)ota[i].offset);
        cJSON_AddNumberToObject(jo, "total", (double)ota[i].total);
        cJSON_AddStringToObject(jo, "detail", ota[i].detail);
        cJSON_AddItemToArray(j_ota, jo);
    }
    cJSON_AddItemToObject(root, "ota_progress", j_ota);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        return;
    }

    char *rx_buf = (char *)calloc(1, HTTP_RX_BUF_CAP);
    if (!rx_buf) {
        free(body);
        return;
    }
    http_rx_ctx_t rx_ctx = { .buf = rx_buf, .len = 0, .cap = HTTP_RX_BUF_CAP };

    esp_http_client_config_t hcfg = {
        .url = s_sync_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 5000,
        .event_handler = http_event_cb,
        .user_data = &rx_ctx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_header(client, "X-Gateway-Key", s_api_key);
        esp_http_client_set_post_field(client, body, (int)strlen(body));

        esp_err_t err = esp_http_client_perform(client);
        int status = esp_http_client_get_status_code(client);

        if (err == ESP_OK && status >= 200 && status < 300) {
            /* Commit dequeued batches only after HTTP 2xx confirmation */
            gw_registry_pop_readings(n_read);
            gw_registry_pop_events(n_ev);
            gw_registry_pop_pings(n_ping);
            gw_registry_pop_cmd_acks(n_ack);
            gw_registry_pop_ota_progress(n_ota);

            cJSON *resp = cJSON_Parse(rx_buf);
            if (resp) {
                const cJSON *j_epoch = cJSON_GetObjectItemCaseSensitive(resp, "server_epoch_ms");
                if (cJSON_IsNumber(j_epoch)) {
                    gw_time_sync_from_server((int64_t)j_epoch->valuedouble);
                }
                const cJSON *j_cmds = cJSON_GetObjectItemCaseSensitive(resp, "commands");
                if (cJSON_IsArray(j_cmds) && cJSON_GetArraySize(j_cmds) > 0) {
                    gw_cmd_dispatch_array(j_cmds);
                }
                cJSON_Delete(resp);
            }
            if (n_read > 0 || n_ev > 0 || n_ping > 0 || n_ack > 0 || n_ota > 0) {
                ESP_LOGI(TAG, "HTTP sync OK: pushed readings=%u events=%u pings=%u acks=%u ota=%u",
                         (unsigned)n_read, (unsigned)n_ev, (unsigned)n_ping, (unsigned)n_ack,
                         (unsigned)n_ota);
            }
        } else {
            ESP_LOGW(TAG, "HTTP sync failed (err=%s, status=%d) -> buffered in RAM (%u readings)",
                     esp_err_to_name(err), status, (unsigned)n_read);
        }
        esp_http_client_cleanup(client);
    }

    free(rx_buf);
    free(body);
}

static void uplink_worker_task(void *arg)
{
    (void)arg;
    int64_t last_sync_ms = 0;
    int64_t last_liveness_ms = 0;

    while (true) {
        int64_t now_ms = esp_timer_get_time() / 1000LL;

        if ((now_ms - last_liveness_ms) >= 5000LL) {
            gw_registry_tick_liveness();
            last_liveness_ms = now_ms;
        }

        bool due = (now_ms - last_sync_ms) >= (int64_t)s_cfg.sync_period_ms;
        bool urgent = gw_registry_has_urgent_data() && ((now_ms - last_sync_ms) >= 400LL);

        if (due || urgent) {
            perform_sync_once();
            last_sync_ms = esp_timer_get_time() / 1000LL;
        }

        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

esp_err_t gw_uplink_start(const gw_uplink_cfg_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    strncpy(s_gw_id, cfg->gw_id ? cfg->gw_id : "GW-C6-01", sizeof(s_gw_id) - 1);
    strncpy(s_sync_url, cfg->sync_url ? cfg->sync_url : "", sizeof(s_sync_url) - 1);
    strncpy(s_api_key, cfg->api_key ? cfg->api_key : "", sizeof(s_api_key) - 1);
    if (s_cfg.sync_period_ms < 1000U) {
        s_cfg.sync_period_ms = 5000U;
    }

    BaseType_t ok = xTaskCreate(uplink_worker_task, "gw_uplink", 6144, NULL, 4, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
