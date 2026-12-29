#include "gw_zb.h"
#include <stdio.h>
#include <string.h>
#include "aps/esp_zigbee_aps.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gw_registry.h"
#include "gw_time.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "nwk/esp_zigbee_nwk.h"

static const char *TAG = "gw_zb";

static uint8_t s_primary_channel = 25;
static int8_t  s_tx_power_dbm = 10;
static uint8_t s_boot_permit_s = 180;
static volatile bool s_started = false;

/* Last-hop APS LQI cache observed by APSDE-DATA.indication */
#define LQI_CACHE_SLOTS 24
typedef struct {
    uint16_t short_addr;
    uint8_t  lqi;
} lqi_slot_t;
static lqi_slot_t s_lqi_cache[LQI_CACHE_SLOTS];
static size_t s_lqi_idx = 0;

/* Active RTT Ping tracking */
typedef struct {
    bool     waiting;
    uint16_t token;
    uint8_t  node_id;
    int64_t  tx_us;
    int64_t  aps_ack_us;
    SemaphoreHandle_t done_sem;
    bool     got_rsp;
    uint8_t  hops;
    float    rtt_ms;
    float    aps_ack_ms;
} ping_tracker_t;

static ping_tracker_t s_ping = {0};
static uint16_t s_next_token = 1;

/* OTA callbacks are invoked from the Zigbee task context. */
static gw_zb_ota_ack_cb_t  s_ota_ack_cb = NULL;
static gw_zb_ota_pull_cb_t s_ota_pull_cb = NULL;

void gw_zb_register_ota_callbacks(gw_zb_ota_ack_cb_t on_ack, gw_zb_ota_pull_cb_t on_pull)
{
    s_ota_ack_cb = on_ack;
    s_ota_pull_cb = on_pull;
}

static bool aps_indication_observer(esp_zb_apsde_data_ind_t ind)
{
    if (ind.status == 0 && ind.lqi > 0) {
        for (size_t i = 0; i < LQI_CACHE_SLOTS; i++) {
            if (s_lqi_cache[i].short_addr == ind.src_short_addr) {
                s_lqi_cache[i].lqi = (uint8_t)(ind.lqi > 255 ? 255 : ind.lqi);
                return false; /* Let ZCL stack process frame normally */
            }
        }
        s_lqi_cache[s_lqi_idx].short_addr = ind.src_short_addr;
        s_lqi_cache[s_lqi_idx].lqi = (uint8_t)(ind.lqi > 255 ? 255 : ind.lqi);
        s_lqi_idx = (s_lqi_idx + 1U) % LQI_CACHE_SLOTS;
    }
    return false;
}

static void lookup_coord_neighbor_link_unlocked(uint16_t short_addr, int8_t *out_rssi, uint8_t *out_lqi)
{
    *out_rssi = -127;
    *out_lqi = 0;

    for (size_t i = 0; i < LQI_CACHE_SLOTS; i++) {
        if (s_lqi_cache[i].short_addr == short_addr && s_lqi_cache[i].lqi > 0) {
            *out_lqi = s_lqi_cache[i].lqi;
            break;
        }
    }

    esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
    esp_zb_nwk_neighbor_info_t nbr;
    while (esp_zb_nwk_get_next_neighbor(&it, &nbr) == ESP_OK) {
        if (nbr.short_addr == short_addr) {
            *out_rssi = nbr.rssi;
            if (nbr.lqi > 0) {
                *out_lqi = nbr.lqi;
            }
            return;
        }
    }
}

static void send_custom_cmd_unlocked(uint16_t dst_short, uint8_t dst_ep, uint16_t cmd_id,
                                     uint8_t direction, const void *payload, uint16_t len)
{
    esp_zb_zcl_custom_cluster_cmd_t req = {
        .zcl_basic_cmd = {
            .dst_addr_u.addr_short = dst_short,
            .dst_endpoint = dst_ep,
            .src_endpoint = WSN_ZB_ENDPOINT,
        },
        .address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT,
        .profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .cluster_id = WSN_ZB_CLUSTER_ID,
        .dis_default_resp = 1,
        .direction = direction,
        .custom_cmd_id = cmd_id,
        .data = {
            .type = ESP_ZB_ZCL_ATTR_TYPE_SET,
            .size = len,
            .value = (void *)payload,
        },
    };
    esp_zb_zcl_custom_cluster_cmd_req(&req);
}

static esp_err_t send_ota_pkt(uint16_t dst_short, uint16_t cmd_id, const void *pkt, size_t len)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len == 0 || len > 64) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t buf[64];
    memcpy(buf, pkt, len);
    wsn_pkt_finalize(buf, len);
    send_custom_cmd_unlocked(dst_short, WSN_ZB_ENDPOINT, cmd_id,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, buf, len);
    esp_zb_lock_release();
    return ESP_OK;
}

static void ping_send_status_cb(esp_zb_zcl_command_send_status_message_t msg)
{
    if (s_ping.waiting && msg.status == ESP_OK && s_ping.aps_ack_us == 0) {
        s_ping.aps_ack_us = esp_timer_get_time();
    }
}

static esp_err_t handle_custom_cluster_msg(const esp_zb_zcl_custom_cluster_command_message_t *msg)
{
    ESP_RETURN_ON_FALSE(msg != NULL, ESP_FAIL, TAG, "null msg");
    if (msg->info.status != ESP_ZB_ZCL_STATUS_SUCCESS || msg->info.cluster != WSN_ZB_CLUSTER_ID) {
        return ESP_OK;
    }

    const void *buf = msg->data.value;
    uint16_t len = msg->data.size;
    uint8_t cmd = msg->info.command.id;
    uint16_t src_short = msg->info.src_address.u.short_addr;

    switch (cmd) {
    case WSN_CMD_TELEMETRY:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_telemetry_pkt_t))) {
            wsn_telemetry_pkt_t pkt;
            memcpy(&pkt, buf, sizeof(pkt));

            /* 1) Immediately send Application ACK so Node stops BEB retry & enters sleep */
            wsn_telemetry_ack_pkt_t ack = {
                .node_id = pkt.node_id,
                .boot_id = pkt.boot_id,
                .seq = pkt.seq,
                .server_epoch_s = gw_time_is_synced() ? (uint32_t)(gw_time_now_ms() / 1000LL) : 0U,
            };
            wsn_pkt_finalize(&ack, sizeof(ack));
            send_custom_cmd_unlocked(src_short, msg->info.src_endpoint,
                                     WSN_CMD_TELEMETRY_ACK,
                                     ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI,
                                     &ack, sizeof(ack));

            /* 2) Look up direct neighbor RSSI/LQI (if 1-hop) and ingest into registry */
            int8_t hop_rssi = -127;
            uint8_t hop_lqi = 0;
            lookup_coord_neighbor_link_unlocked(src_short, &hop_rssi, &hop_lqi);
            (void)gw_registry_ingest_telemetry(&pkt, src_short, hop_rssi, hop_lqi);
        }
        break;

    case WSN_CMD_CONFIG_ACK:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_cmd_ack_pkt_t))) {
            wsn_cmd_ack_pkt_t cack;
            memcpy(&cack, buf, sizeof(cack));
            char det[48];
            snprintf(det, sizeof(det), "node=%u status=%u", cack.node_id, cack.status);
            gw_registry_push_cmd_ack(cack.cmd_id, (cack.status == 0) ? "ok" : "fail", det);
            ESP_LOGI(TAG, "Received CONFIG_ACK cmd_id=%lu from node=%u status=%u",
                     (unsigned long)cack.cmd_id, cack.node_id, cack.status);
        }
        break;

    case WSN_CMD_PING_RSP:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ping_rsp_pkt_t))) {
            int64_t rx_us = esp_timer_get_time();
            wsn_ping_rsp_pkt_t rsp;
            memcpy(&rsp, buf, sizeof(rsp));
            if (s_ping.waiting && rsp.token == s_ping.token) {
                s_ping.rtt_ms = (float)(rx_us - s_ping.tx_us) / 1000.0f;
                s_ping.aps_ack_ms = (s_ping.aps_ack_us > s_ping.tx_us)
                                        ? ((float)(s_ping.aps_ack_us - s_ping.tx_us) / 1000.0f)
                                        : 0.0f;
                s_ping.hops = rsp.hops;
                s_ping.got_rsp = true;
                s_ping.waiting = false;
                if (s_ping.done_sem) {
                    xSemaphoreGive(s_ping.done_sem);
                }
            }
        }
        break;

    case WSN_CMD_OTA_PULL:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_pull_pkt_t))) {
            wsn_ota_pull_pkt_t pull;
            memcpy(&pull, buf, sizeof(pull));
            if (s_ota_pull_cb) {
                s_ota_pull_cb(&pull, src_short);
            }
        }
        break;

    case WSN_CMD_OTA_ACK:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_ack_pkt_t))) {
            wsn_ota_ack_pkt_t ack;
            memcpy(&ack, buf, sizeof(ack));
            if (s_ota_ack_cb) {
                s_ota_ack_cb(&ack, src_short);
            }
        }
        break;

    default:
        break;
    }
    return ESP_OK;
}

static esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id, const void *message)
{
    switch (callback_id) {
    case ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_REQ_CB_ID:
    case ESP_ZB_CORE_CMD_CUSTOM_CLUSTER_RESP_CB_ID:
        return handle_custom_cluster_msg((const esp_zb_zcl_custom_cluster_command_message_t *)message);
    default:
        return ESP_OK;
    }
}

static void bdb_commission_cb(uint8_t mode_mask)
{
    esp_zb_bdb_start_top_level_commissioning(mode_mask);
}

static void permit_join_zdo_cb(esp_zb_zdp_status_t zdo_status, void *user_ctx)
{
    uint16_t target = (uint16_t)(uintptr_t)user_ctx;
    ESP_LOGI(TAG, "ZDO Mgmt_Permit_Joining_rsp from 0x%04X: status=0x%02X", target, zdo_status);
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct)
{
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;

    switch (sig_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Zigbee Coordinator stack init");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err_status == ESP_OK) {
            esp_zb_set_tx_power(s_tx_power_dbm);
            if (esp_zb_bdb_is_factory_new()) {
                ESP_LOGI(TAG, "Factory-new Coordinator -> forming Zigbee network on ch %u", s_primary_channel);
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
            } else {
                s_started = true;
                esp_zb_bdb_open_network(s_boot_permit_s);
                gw_registry_set_zb_meta(esp_zb_get_pan_id(), esp_zb_get_current_channel(), s_boot_permit_s);
                gw_registry_push_event("gw_boot", -1, "Coordinator resumed existing PAN");
                ESP_LOGI(TAG, "Coordinator resumed PAN=0x%04X ch=%u",
                         esp_zb_get_pan_id(), esp_zb_get_current_channel());
            }
        } else {
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                                   ESP_ZB_BDB_MODE_INITIALIZATION, 1000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (err_status == ESP_OK) {
            s_started = true;
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            esp_zb_bdb_open_network(s_boot_permit_s);
            gw_registry_set_zb_meta(esp_zb_get_pan_id(), esp_zb_get_current_channel(), s_boot_permit_s);
            gw_registry_push_event("gw_boot", -1, "Coordinator formed new Zigbee PAN");
            ESP_LOGI(TAG, "Formed Zigbee PAN=0x%04X on Channel %u (open %u s)",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel(), s_boot_permit_s);
        } else {
            ESP_LOGW(TAG, "PAN formation failed (%s), retrying...", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1500);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        esp_zb_zdo_signal_device_annce_params_t *da =
            (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p_sg_p);
        if (da) {
            char ieee_s[24];
            wsn_ieee_to_str(da->ieee_addr, ieee_s);
            ESP_LOGI(TAG, "Device announced: short=0x%04X ieee=%s cap=0x%02X",
                     da->device_short_addr, ieee_s, da->capability);
        }
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_DEVICE_UPDATE: {
        esp_zb_zdo_signal_device_update_params_t *du =
            (esp_zb_zdo_signal_device_update_params_t *)esp_zb_app_signal_get_params(p_sg_p);
        if (du) {
            char ieee_s[24];
            wsn_ieee_to_str(du->long_addr, ieee_s);
            ESP_LOGI(TAG, "TC Device Update: short=0x%04X parent=0x%04X status=%u ieee=%s",
                     du->short_addr, du->parent_short, du->status, ieee_s);
        }
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_LEAVE_INDICATION: {
        esp_zb_zdo_signal_leave_indication_params_t *lv =
            (esp_zb_zdo_signal_leave_indication_params_t *)esp_zb_app_signal_get_params(p_sg_p);
        if (lv && !lv->rejoin) {
            int16_t nid = gw_registry_find_node_id_by_short(lv->short_addr);
            char det[64];
            snprintf(det, sizeof(det), "short=0x%04X left PAN", lv->short_addr);
            gw_registry_push_event("node_left", nid, det);
        }
        break;
    }

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        if (err_status == ESP_OK) {
            uint8_t dur = *(uint8_t *)esp_zb_app_signal_get_params(p_sg_p);
            gw_registry_set_zb_meta(esp_zb_get_pan_id(), esp_zb_get_current_channel(), dur);
            ESP_LOGI(TAG, "Coordinator Permit-Join status: %u s", dur);
        }
        break;

    default:
        break;
    }
}

static void coordinator_main_task(void *arg)
{
    (void)arg;
    esp_zb_cfg_t zb_nwk_cfg = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = false,
        .nwk_cfg.zczr_cfg = {
            .max_children = 24,
        },
    };
    esp_zb_init(&zb_nwk_cfg);
    esp_zb_nwk_set_link_status_period(10);

    esp_zb_cluster_list_t *cluster_list = esp_zb_zcl_cluster_list_create();
    esp_zb_basic_cluster_cfg_t bcfg = {
        .zcl_version = ESP_ZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = 0x01,
    };
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_basic_cluster(
        cluster_list, esp_zb_basic_cluster_create(&bcfg), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_identify_cluster(
        cluster_list, esp_zb_identify_cluster_create(NULL), ESP_ZB_ZCL_CLUSTER_SERVER_ROLE));
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_temperature_meas_cluster(
        cluster_list, esp_zb_temperature_meas_cluster_create(NULL), ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE));

    esp_zb_attribute_list_t *wsn_srv = esp_zb_zcl_attr_list_create(WSN_ZB_CLUSTER_ID);
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(cluster_list, wsn_srv, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE));

    esp_zb_attribute_list_t *wsn_cli = esp_zb_zcl_attr_list_create(WSN_ZB_CLUSTER_ID);
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(cluster_list, wsn_cli, ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE));

    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint = WSN_ZB_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_HOME_GATEWAY_DEVICE_ID,
        .app_device_version = 1,
    };
    ESP_ERROR_CHECK(esp_zb_ep_list_add_gateway_ep(ep_list, cluster_list, ep_cfg));
    ESP_ERROR_CHECK(esp_zb_device_register(ep_list));

    esp_zb_aps_data_indication_handler_register(aps_indication_observer);
    esp_zb_zcl_command_send_status_handler_register(ping_send_status_cb);
    esp_zb_core_action_handler_register(zb_action_handler);

    uint32_t mask = (s_primary_channel >= 11 && s_primary_channel <= 26)
                        ? (1UL << s_primary_channel)
                        : (1UL << 25);
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(mask));

    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

esp_err_t gw_zb_start(uint8_t primary_channel, int8_t tx_power_dbm, uint8_t boot_permit_join_s)
{
    s_primary_channel = primary_channel;
    s_tx_power_dbm = tx_power_dbm;
    s_boot_permit_s = boot_permit_join_s;
    s_ping.done_sem = xSemaphoreCreateBinary();

    esp_zb_platform_config_t pcfg = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config  = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_RETURN_ON_ERROR(esp_zb_platform_config(&pcfg), TAG, "platform_config failed");

    BaseType_t ok = xTaskCreate(coordinator_main_task, "zb_coord", 6144, NULL, 6, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t gw_zb_send_set_config(uint16_t dst_short, const wsn_cfg_pkt_t *cfg_pkt)
{
    if (!s_started || !cfg_pkt) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    send_custom_cmd_unlocked(dst_short, WSN_ZB_ENDPOINT, WSN_CMD_SET_CONFIG,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV, cfg_pkt, sizeof(*cfg_pkt));
    esp_zb_lock_release();
    return ESP_OK;
}

esp_err_t gw_zb_send_identify(uint16_t dst_short, const wsn_identify_pkt_t *id_pkt)
{
    if (!s_started || !id_pkt) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    send_custom_cmd_unlocked(dst_short, WSN_ZB_ENDPOINT, WSN_CMD_IDENTIFY,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV, id_pkt, sizeof(*id_pkt));
    esp_zb_lock_release();
    return ESP_OK;
}

esp_err_t gw_zb_send_ota_start(uint16_t dst_short, const wsn_ota_start_pkt_t *pkt)
{
    return pkt ? send_ota_pkt(dst_short, WSN_CMD_OTA_START, pkt, sizeof(*pkt))
               : ESP_ERR_INVALID_ARG;
}

esp_err_t gw_zb_send_ota_data(uint16_t dst_short, const wsn_ota_data_pkt_t *pkt)
{
    return pkt ? send_ota_pkt(dst_short, WSN_CMD_OTA_DATA, pkt, sizeof(*pkt))
               : ESP_ERR_INVALID_ARG;
}

esp_err_t gw_zb_send_ota_end(uint16_t dst_short, const wsn_ota_end_pkt_t *pkt)
{
    return pkt ? send_ota_pkt(dst_short, WSN_CMD_OTA_END, pkt, sizeof(*pkt))
               : ESP_ERR_INVALID_ARG;
}

esp_err_t gw_zb_send_ota_abort(uint16_t dst_short, const wsn_ota_abort_pkt_t *pkt)
{
    return pkt ? send_ota_pkt(dst_short, WSN_CMD_OTA_ABORT, pkt, sizeof(*pkt))
               : ESP_ERR_INVALID_ARG;
}

esp_err_t gw_zb_set_permit_join(bool target_only_relay, uint16_t relay_short, uint8_t duration_s)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }

    if (!target_only_relay) {
        if (duration_s > 0) {
            esp_zb_bdb_open_network(duration_s);
        } else {
            esp_zb_bdb_close_network();
        }
    } else {
        /* Open TC authentication, disable Coordinator local MAC association, open only target Relay! */
        esp_zb_bdb_open_network(duration_s);

        esp_zb_zdo_permit_joining_req_param_t close_coord = {
            .dst_nwk_addr = 0x0000U,
            .permit_duration = 0,
            .tc_significance = 0,
        };
        esp_zb_zdo_permit_joining_req(&close_coord, permit_join_zdo_cb, (void *)(uintptr_t)0x0000U);

        esp_zb_zdo_permit_joining_req_param_t open_relay = {
            .dst_nwk_addr = relay_short,
            .permit_duration = duration_s,
            .tc_significance = 1,
        };
        esp_zb_zdo_permit_joining_req(&open_relay, permit_join_zdo_cb, (void *)(uintptr_t)relay_short);
    }

    esp_zb_lock_release();
    return ESP_OK;
}

typedef struct {
    uint32_t cmd_id;
    uint8_t  node_id;
    uint16_t dst_short;
    uint8_t  count;
} ping_job_t;

static void ping_worker_task(void *arg)
{
    ping_job_t job = *(ping_job_t *)arg;
    free(arg);

    uint8_t ok_cnt = 0;
    float sum_rtt = 0.0f;

    for (uint8_t i = 0; i < job.count; i++) {
        uint16_t tok = s_next_token++;
        if (tok == 0) {
            tok = s_next_token++;
        }

        xSemaphoreTake(s_ping.done_sem, 0); /* clear stale signal */
        int64_t t0 = esp_timer_get_time();
        s_ping.token = tok;
        s_ping.node_id = job.node_id;
        s_ping.tx_us = t0;
        s_ping.aps_ack_us = 0;
        s_ping.got_rsp = false;
        s_ping.hops = 0;
        s_ping.rtt_ms = 0.0f;
        s_ping.aps_ack_ms = 0.0f;
        s_ping.waiting = true;

        wsn_ping_pkt_t req = {
            .cmd_id = job.cmd_id,
            .token = tok,
            .gw_tx_us_low = (uint32_t)(t0 & 0xFFFFFFFFULL),
        };
        wsn_pkt_finalize(&req, sizeof(req));

        if (esp_zb_lock_acquire(pdMS_TO_TICKS(500))) {
            send_custom_cmd_unlocked(job.dst_short, WSN_ZB_ENDPOINT, WSN_CMD_PING_REQ,
                                     ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV, &req, sizeof(req));
            esp_zb_lock_release();
        }

        /* Wait up to 4.5 s (Sleepy End Device polls parent every 3 s) */
        BaseType_t got = xSemaphoreTake(s_ping.done_sem, pdMS_TO_TICKS(4500));
        s_ping.waiting = false;

        gw_ping_record_t rec = {
            .ts_ms = gw_time_now_ms(),
            .node_id = job.node_id,
            .token = tok,
            .rtt_ms = (got == pdTRUE && s_ping.got_rsp) ? s_ping.rtt_ms : 0.0f,
            .aps_ack_ms = s_ping.aps_ack_ms,
            .hops = s_ping.hops,
            .ok = (got == pdTRUE && s_ping.got_rsp),
        };
        gw_registry_push_ping(&rec);

        if (rec.ok) {
            ok_cnt++;
            sum_rtt += rec.rtt_ms;
            printf("[CSV_PING],%lld,%u,%u,%.2f,%.2f,%u,1\n",
                   (long long)rec.ts_ms, rec.node_id, rec.token,
                   rec.rtt_ms, rec.aps_ack_ms, rec.hops);
        } else {
            printf("[CSV_PING],%lld,%u,%u,0.00,0.00,0,0\n",
                   (long long)rec.ts_ms, rec.node_id, rec.token);
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    if (job.cmd_id != 0) {
        char det[64];
        snprintf(det, sizeof(det), "ok=%u/%u avg_rtt=%.1fms",
                 ok_cnt, job.count, (ok_cnt > 0) ? (sum_rtt / ok_cnt) : 0.0f);
        gw_registry_push_cmd_ack(job.cmd_id, (ok_cnt > 0) ? "ok" : "fail", det);
    }
    vTaskDelete(NULL);
}

esp_err_t gw_zb_start_ping_burst(uint32_t cmd_id, uint8_t node_id, uint16_t dst_short, uint8_t count)
{
    if (!s_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (count == 0) {
        count = 1;
    } else if (count > 20) {
        count = 20;
    }
    ping_job_t *job = (ping_job_t *)malloc(sizeof(ping_job_t));
    if (!job) {
        return ESP_ERR_NO_MEM;
    }
    job->cmd_id = cmd_id;
    job->node_id = node_id;
    job->dst_short = dst_short;
    job->count = count;

    if (xTaskCreate(ping_worker_task, "zb_ping", 4096, job, 4, NULL) != pdPASS) {
        free(job);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void gw_zb_factory_reset(void)
{
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        esp_zb_factory_reset();
        esp_zb_lock_release();
    }
}
