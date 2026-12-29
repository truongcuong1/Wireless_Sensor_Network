#include "node_zb.h"
#include <string.h>
#include "board.h"
#include "esp_check.h"
#include "esp_log.h"
#include "node_ota.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "esp_zigbee_core.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "nwk/esp_zigbee_nwk.h"
#include "zcl/esp_zigbee_zcl_temperature_meas.h"

static const char *TAG = "node_zb";

static uint8_t s_node_id = 1;
static bool s_is_relay = false;
static int8_t s_tx_power_dbm = 8;
static uint8_t s_primary_channel = 25;
static node_zb_callbacks_t s_cbs = {0};
static volatile bool s_joined = false;
static volatile bool s_steering_busy = false;

/* Manufacturer / Model Pascal strings (1st byte = length per ZCL spec) */
static char s_manuf_name[] = "\x09""HUST_WSN1";
static char s_model_id[]   = "\x0B""ESP32H2_MCP";

static void bdb_commission_cb(uint8_t mode_mask)
{
    if (esp_zb_bdb_start_top_level_commissioning(mode_mask) != ESP_OK) {
        ESP_LOGW(TAG, "BDB commissioning (0x%02x) start failed", mode_mask);
        s_steering_busy = false;
    }
}

/* Must be called while holding Zigbee lock (or from inside a Zigbee callback) */
static void fill_link_info_unlocked(node_link_info_t *out)
{
    memset(out, 0, sizeof(*out));
    out->joined = s_joined && esp_zb_bdb_dev_joined();
    out->self_short = esp_zb_get_short_address();
    out->pan_id = esp_zb_get_pan_id();
    out->channel = esp_zb_get_current_channel();
    esp_zb_get_long_address(out->ieee);
    out->parent_short = 0xFFFFU;
    out->parent_rssi = -127;
    out->parent_lqi = 0;
    out->hops = 0;

    if (!out->joined || out->self_short >= 0xFFF8U) {
        return;
    }

    if (!s_is_relay) {
        /* Sleepy End Device (ZED): find entry with relationship == PARENT */
        esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
        esp_zb_nwk_neighbor_info_t nbr;
        while (esp_zb_nwk_get_next_neighbor(&it, &nbr) == ESP_OK) {
            if (nbr.relationship == ESP_ZB_NWK_RELATIONSHIP_PARENT) {
                out->parent_short = nbr.short_addr;
                out->parent_rssi = nbr.rssi;
                out->parent_lqi = nbr.lqi;
                if (nbr.short_addr == 0x0000U) {
                    out->hops = 1;
                } else {
                    out->hops = (nbr.depth > 0 && nbr.depth < 15) ? (uint8_t)(nbr.depth + 1U) : 2U;
                }
                return;
            }
        }
    } else {
        /* Router (Relay): 1) inspect routing table toward Coordinator 0x0000 */
        uint16_t next_hop = 0xFFFFU;
        esp_zb_nwk_info_iterator_t rit = ESP_ZB_NWK_INFO_ITERATOR_INIT;
        esp_zb_nwk_route_info_t rt;
        while (esp_zb_nwk_get_next_route(&rit, &rt) == ESP_OK) {
            if (rt.dest_addr == 0x0000U && rt.flags.status == ESP_ZB_NWK_ROUTE_STATE_ACTIVE) {
                next_hop = rt.next_hop_addr;
                break;
            }
        }

        /* 2) Scan Neighbor Table for Coordinator (0x0000) or next_hop or best parent router */
        esp_zb_nwk_info_iterator_t it = ESP_ZB_NWK_INFO_ITERATOR_INIT;
        esp_zb_nwk_neighbor_info_t nbr;
        esp_zb_nwk_neighbor_info_t best = {0};
        bool found_best = false;

        while (esp_zb_nwk_get_next_neighbor(&it, &nbr) == ESP_OK) {
            if (nbr.relationship == ESP_ZB_NWK_RELATIONSHIP_CHILD ||
                nbr.relationship == ESP_ZB_NWK_RELATIONSHIP_PREVIOUS_CHILD ||
                nbr.relationship == ESP_ZB_NWK_RELATIONSHIP_UNAUTHENTICATED_CHILD) {
                continue;
            }
            if (next_hop != 0xFFFFU && nbr.short_addr == next_hop) {
                best = nbr;
                found_best = true;
                break;
            }
            if (nbr.relationship == ESP_ZB_NWK_RELATIONSHIP_PARENT) {
                best = nbr;
                found_best = true;
                if (next_hop == 0xFFFFU) {
                    break;
                }
            }
            if (nbr.short_addr == 0x0000U && nbr.lqi > 0) {
                best = nbr;
                found_best = true;
            } else if (!found_best && nbr.device_type != ESP_ZB_DEVICE_TYPE_ED && nbr.lqi > best.lqi) {
                best = nbr;
                found_best = true;
            }
        }

        if (found_best) {
            out->parent_short = best.short_addr;
            out->parent_rssi = best.rssi;
            out->parent_lqi = best.lqi;
            out->hops = (best.short_addr == 0x0000U) ? 1U :
                        ((best.depth > 0 && best.depth < 15) ? (uint8_t)(best.depth + 1U) : 2U);
        } else {
            out->parent_short = 0x0000U;
            out->hops = 1U;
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

/* OTA replies are built and sent from inside the Zigbee callback, which
 * already holds the Zigbee lock, hence the "_unlocked" variants. */
static void send_ota_pull_unlocked(uint32_t session_id, uint16_t next_seq)
{
    wsn_ota_pull_pkt_t pull = {
        .session_id = session_id,
        .node_id = s_node_id,
        .next_seq = next_seq,
    };
    wsn_pkt_finalize(&pull, sizeof(pull));
    send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_OTA_PULL,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, &pull, sizeof(pull));
    node_ota_note_pull_sent();
}

static void send_ota_ack_unlocked(uint32_t session_id, uint8_t status, uint16_t next_seq)
{
    wsn_ota_ack_pkt_t ack = {
        .session_id = session_id,
        .node_id = s_node_id,
        .status = status,
        .next_seq = next_seq,
    };
    wsn_pkt_finalize(&ack, sizeof(ack));
    send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_OTA_ACK,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, &ack, sizeof(ack));
}

static esp_err_t handle_custom_cluster_msg(const esp_zb_zcl_custom_cluster_command_message_t *msg)
{
    ESP_RETURN_ON_FALSE(msg != NULL, ESP_FAIL, TAG, "null zcl msg");
    if (msg->info.status != ESP_ZB_ZCL_STATUS_SUCCESS || msg->info.cluster != WSN_ZB_CLUSTER_ID) {
        return ESP_OK;
    }

    const void *buf = msg->data.value;
    uint16_t len = msg->data.size;
    uint8_t cmd = msg->info.command.id;

    switch (cmd) {
    case WSN_CMD_TELEMETRY_ACK:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_telemetry_ack_pkt_t))) {
            wsn_telemetry_ack_pkt_t ack;
            memcpy(&ack, buf, sizeof(ack));
            if (ack.node_id == s_node_id && s_cbs.on_telemetry_ack) {
                s_cbs.on_telemetry_ack(&ack);
            }
        }
        break;

    case WSN_CMD_SET_CONFIG:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_cfg_pkt_t))) {
            wsn_cfg_pkt_t cfg;
            memcpy(&cfg, buf, sizeof(cfg));
            if (cfg.node_id == 0 || cfg.node_id == s_node_id) {
                if (s_cbs.on_set_config) {
                    s_cbs.on_set_config(&cfg);
                }
            }
        }
        break;

    case WSN_CMD_PING_REQ:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ping_pkt_t))) {
            wsn_ping_pkt_t ping;
            memcpy(&ping, buf, sizeof(ping));

            node_link_info_t li;
            fill_link_info_unlocked(&li);

            wsn_ping_rsp_pkt_t rsp = {
                .cmd_id = ping.cmd_id,
                .token = ping.token,
                .gw_tx_us_low = ping.gw_tx_us_low,
                .node_id = s_node_id,
                .hops = li.hops,
                .parent_short = li.parent_short,
                .parent_rssi = li.parent_rssi,
                .parent_lqi = li.parent_lqi,
            };
            wsn_pkt_finalize(&rsp, sizeof(rsp));
            send_custom_cmd_unlocked(msg->info.src_address.u.short_addr,
                                     msg->info.src_endpoint,
                                     WSN_CMD_PING_RSP,
                                     ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI,
                                     &rsp, sizeof(rsp));
            board_led_pulse(25);
            ESP_LOGI(TAG, "PING_REQ token=%u -> replied PING_RSP (hops=%u, parent=0x%04X)",
                     ping.token, rsp.hops, rsp.parent_short);
        }
        break;

    case WSN_CMD_IDENTIFY:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_identify_pkt_t))) {
            wsn_identify_pkt_t id_pkt;
            memcpy(&id_pkt, buf, sizeof(id_pkt));
            if (id_pkt.node_id == 0 || id_pkt.node_id == s_node_id) {
                if (s_cbs.on_identify) {
                    s_cbs.on_identify(&id_pkt);
                } else {
                    board_led_identify(id_pkt.seconds);
                }
                wsn_cmd_ack_pkt_t cack = {
                    .cmd_id = id_pkt.cmd_id,
                    .node_id = s_node_id,
                    .status = 0,
                };
                wsn_pkt_finalize(&cack, sizeof(cack));
                send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_CONFIG_ACK,
                                         ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, &cack, sizeof(cack));
            }
        }
        break;

    case WSN_CMD_OTA_START:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_start_pkt_t))) {
            wsn_ota_start_pkt_t start;
            memcpy(&start, buf, sizeof(start));
            if (start.node_id != 0 && start.node_id != s_node_id) {
                break;
            }
            uint8_t st = node_ota_begin(&start);
            if (st == WSN_OTA_STATUS_OK) {
                /* Keep the radio awake long enough to receive the 8-chunk
                 * window that follows each PULL (sleepy leaf otherwise
                 * waits for the 3 s parent poll between frames). */
                if (esp_zb_sleep_is_enable()) {
                    esp_zb_sleep_set_threshold(2500);
                }
                send_ota_pull_unlocked(start.session_id, 0);
                ESP_LOGI(TAG, "OTA START session=%u size=%u crc=%08x -> PULL(0)",
                         (unsigned)start.session_id, (unsigned)start.total_size,
                         (unsigned)start.image_crc32);
            } else {
                send_ota_ack_unlocked(start.session_id, st, 0);
                ESP_LOGW(TAG, "OTA START rejected (status=%u)", st);
            }
        }
        break;

    case WSN_CMD_OTA_DATA:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_data_pkt_t))) {
            wsn_ota_data_pkt_t chunk;
            memcpy(&chunk, buf, sizeof(chunk));
            bool pull_now = false;
            uint8_t st = node_ota_write(chunk.session_id, chunk.seq, chunk.data,
                                        chunk.len, &pull_now);
            if (st != WSN_OTA_STATUS_OK) {
                send_ota_ack_unlocked(chunk.session_id, st, node_ota_next_seq());
                ESP_LOGW(TAG, "OTA DATA seq=%u failed (status=%u)", chunk.seq, st);
            } else if (pull_now) {
                send_ota_pull_unlocked(chunk.session_id, node_ota_next_seq());
            }
        }
        break;

    case WSN_CMD_OTA_END:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_end_pkt_t))) {
            wsn_ota_end_pkt_t end_pkt;
            memcpy(&end_pkt, buf, sizeof(end_pkt));
            uint8_t st = node_ota_finish(&end_pkt);
            send_ota_ack_unlocked(end_pkt.session_id, st,
                                  st == WSN_OTA_STATUS_OK ? end_pkt.total_chunks
                                                          : node_ota_next_seq());
            if (esp_zb_sleep_is_enable()) {
                esp_zb_sleep_set_threshold(40);
            }
            if (st == WSN_OTA_STATUS_OK) {
                ESP_LOGI(TAG, "OTA END OK -> ACK sent, rebooting");
                node_ota_schedule_reboot(800);
            } else {
                ESP_LOGE(TAG, "OTA END failed (status=%u)", st);
            }
        }
        break;

    case WSN_CMD_OTA_ABORT:
        if (wsn_pkt_validate(buf, len, sizeof(wsn_ota_abort_pkt_t))) {
            wsn_ota_abort_pkt_t abort_pkt;
            memcpy(&abort_pkt, buf, sizeof(abort_pkt));
            if (abort_pkt.node_id == 0 || abort_pkt.node_id == s_node_id) {
                bool was_active = node_ota_in_progress();
                node_ota_abort();
                if (esp_zb_sleep_is_enable()) {
                    esp_zb_sleep_set_threshold(40);
                }
                if (was_active) {
                    send_ota_ack_unlocked(abort_pkt.session_id, WSN_OTA_STATUS_OK, 0);
                }
                ESP_LOGW(TAG, "OTA ABORT session=%u", (unsigned)abort_pkt.session_id);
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
    case ESP_ZB_CORE_IDENTIFY_EFFECT_CB_ID:
        board_led_identify(5);
        return ESP_OK;
    default:
        return ESP_OK;
    }
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct)
{
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;

    switch (sig_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Zigbee stack initialized, starting BDB init");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err_status == ESP_OK) {
            esp_zb_set_tx_power(s_tx_power_dbm);
            bool fn = esp_zb_bdb_is_factory_new();
            ESP_LOGI(TAG, "Node %u (%s) boot: factory_new=%d, tx_pwr=%d dBm",
                     s_node_id, s_is_relay ? "RELAY/ZR" : "LEAF/ZED", (int)fn, (int)s_tx_power_dbm);
            if (fn) {
                s_joined = false;
                s_steering_busy = true;
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            } else {
                s_joined = esp_zb_bdb_dev_joined();
                s_steering_busy = false;
                ESP_LOGI(TAG, "Resumed PAN=0x%04X ch=%u short=0x%04X",
                         esp_zb_get_pan_id(), esp_zb_get_current_channel(), esp_zb_get_short_address());
                board_led_pulse(120);
            }
        } else {
            s_joined = false;
            s_steering_busy = true;
            ESP_LOGW(TAG, "Reboot/rejoin failed (%s) -> retry steering in 2s", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 2000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err_status == ESP_OK) {
            s_joined = true;
            s_steering_busy = false;
            node_link_info_t li;
            fill_link_info_unlocked(&li);
            ESP_LOGI(TAG, "JOINED PAN=0x%04X ch=%u short=0x%04X parent=0x%04X hops=%u rssi=%d lqi=%u",
                     li.pan_id, li.channel, li.self_short, li.parent_short,
                     li.hops, (int)li.parent_rssi, li.parent_lqi);
            board_led_pulse(250);
        } else {
            s_joined = false;
            ESP_LOGW(TAG, "Steering failed (%s), retrying in 3s...", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 3000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_TC_REJOIN_DONE:
        if (err_status == ESP_OK) {
            s_joined = true;
            s_steering_busy = false;
            node_link_info_t li;
            fill_link_info_unlocked(&li);
            ESP_LOGI(TAG, "TC REJOIN OK -> new parent=0x%04X hops=%u", li.parent_short, li.hops);
            board_led_pulse(150);
        } else {
            s_joined = false;
            ESP_LOGW(TAG, "TC Rejoin failed (%s) -> steering in 2s", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 2000);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        s_joined = false;
        ESP_LOGW(TAG, "Left Zigbee network -> restarting steering in 2s");
        esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_commission_cb,
                               ESP_ZB_BDB_MODE_NETWORK_STEERING, 2000);
        break;

    case ESP_ZB_NWK_SIGNAL_NO_ACTIVE_LINKS_LEFT:
        ESP_LOGW(TAG, "No active router links left!");
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE:
        if (s_is_relay) {
            esp_zb_zdo_signal_device_annce_params_t *da =
                (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p_sg_p);
            if (da) {
                ESP_LOGI(TAG, "[RELAY] Child/peer announced: short=0x%04X", da->device_short_addr);
            }
        }
        break;

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        if (err_status == ESP_OK) {
            uint8_t dur = *(uint8_t *)esp_zb_app_signal_get_params(p_sg_p);
            ESP_LOGI(TAG, "Permit-Join window: %u s", dur);
        }
        break;

#ifdef CONFIG_ZB_ZED
    case ESP_ZB_COMMON_SIGNAL_CAN_SLEEP:
        /* Put radio + MCU into Light Sleep until next Zigbee or FreeRTOS wakeup */
        esp_zb_sleep_now();
        break;
#endif

    default:
        ESP_LOGD(TAG, "ZDO signal: %s (0x%x) status=%s",
                 esp_zb_zdo_signal_to_string(sig_type), sig_type, esp_err_to_name(err_status));
        break;
    }
}

static esp_err_t power_save_init(void)
{
#if defined(CONFIG_PM_ENABLE) && defined(CONFIG_ZB_ZED)
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
        .light_sleep_enable = true,
#endif
    };
    ESP_RETURN_ON_ERROR(esp_pm_configure(&pm_cfg), TAG, "esp_pm_configure failed");
    ESP_LOGI(TAG, "Sleepy End Device Light-Sleep PM enabled");
#endif
    return ESP_OK;
}

static void zigbee_main_task(void *arg)
{
    (void)arg;
    esp_zb_cfg_t zb_nwk_cfg;
    memset(&zb_nwk_cfg, 0, sizeof(zb_nwk_cfg));

#ifdef CONFIG_ZB_ZED
    /* Leaf Sleepy End Device (RFD, rx_on_when_idle = false) */
    zb_nwk_cfg.esp_zb_role = ESP_ZB_DEVICE_TYPE_ED;
    zb_nwk_cfg.install_code_policy = false;
    zb_nwk_cfg.nwk_cfg.zed_cfg.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_16MIN;
    /* Poll parent every 3000 ms while awake/associated so downlink commands arrive promptly */
    zb_nwk_cfg.nwk_cfg.zed_cfg.keep_alive = 3000;
    esp_zb_sleep_enable(true);
    esp_zb_sleep_set_threshold(40);
#else
    /* Relay Router (FFD, rx_on_when_idle = true, multi-hop packet forwarding) */
    zb_nwk_cfg.esp_zb_role = ESP_ZB_DEVICE_TYPE_ROUTER;
    zb_nwk_cfg.install_code_policy = false;
    zb_nwk_cfg.nwk_cfg.zczr_cfg.max_children = 16;
#endif

    esp_zb_init(&zb_nwk_cfg);

#ifndef CONFIG_ZB_ZED
    /* Faster link-status exchange (10 s) so Relay failure & LQI cost updates react faster (Test T6) */
    esp_zb_nwk_set_link_status_period(10);
#endif

    /* Build Endpoint 10: Standard HA Temperature Sensor + Custom WSN Cluster (0xFF10) */
    esp_zb_temperature_sensor_cfg_t temp_cfg = ESP_ZB_DEFAULT_TEMPERATURE_SENSOR_CONFIG();
    temp_cfg.temp_meas_cfg.min_value = -4000;  /* -40.00 C */
    temp_cfg.temp_meas_cfg.max_value = 12500;  /* +125.00 C */
    temp_cfg.temp_meas_cfg.measured_value = 2500;

    esp_zb_cluster_list_t *cluster_list = esp_zb_temperature_sensor_clusters_create(&temp_cfg);
    esp_zb_attribute_list_t *basic_cluster =
        esp_zb_cluster_list_get_cluster(cluster_list, ESP_ZB_ZCL_CLUSTER_ID_BASIC, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    if (basic_cluster) {
        esp_zb_basic_cluster_add_attr(basic_cluster, ESP_ZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, s_manuf_name);
        esp_zb_basic_cluster_add_attr(basic_cluster, ESP_ZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, s_model_id);
    }

    esp_zb_attribute_list_t *wsn_srv = esp_zb_zcl_attr_list_create(WSN_ZB_CLUSTER_ID);
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(cluster_list, wsn_srv, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE));

    esp_zb_attribute_list_t *wsn_cli = esp_zb_zcl_attr_list_create(WSN_ZB_CLUSTER_ID);
    ESP_ERROR_CHECK(esp_zb_cluster_list_add_custom_cluster(cluster_list, wsn_cli, ESP_ZB_ZCL_CLUSTER_CLIENT_ROLE));

    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();
    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint = WSN_ZB_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_TEMPERATURE_SENSOR_DEVICE_ID,
        .app_device_version = 1,
    };
    ESP_ERROR_CHECK(esp_zb_ep_list_add_ep(ep_list, cluster_list, ep_cfg));
    ESP_ERROR_CHECK(esp_zb_device_register(ep_list));

    esp_zb_core_action_handler_register(zb_action_handler);

    uint32_t primary_mask = (s_primary_channel >= 11 && s_primary_channel <= 26)
                                ? (1UL << s_primary_channel)
                                : ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK;
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(primary_mask));
    ESP_ERROR_CHECK(esp_zb_set_secondary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK));

    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

esp_err_t node_zb_start(uint8_t node_id, bool is_relay, int8_t tx_power_dbm,
                        uint8_t primary_channel, const node_zb_callbacks_t *cbs)
{
    s_node_id = node_id;
    s_is_relay = is_relay;
    s_tx_power_dbm = tx_power_dbm;
    s_primary_channel = primary_channel;
    if (cbs) {
        s_cbs = *cbs;
    }

    ESP_RETURN_ON_ERROR(power_save_init(), TAG, "PM init failed");

    esp_zb_platform_config_t platform_cfg = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config  = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_RETURN_ON_ERROR(esp_zb_platform_config(&platform_cfg), TAG, "platform_config failed");

    BaseType_t ok = xTaskCreate(zigbee_main_task, "zb_main", 6144, NULL, 6, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool node_zb_is_joined(void)
{
    return s_joined;
}

void node_zb_get_link_info(node_link_info_t *out)
{
    if (!out) {
        return;
    }
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(500))) {
        fill_link_info_unlocked(out);
        esp_zb_lock_release();
    } else {
        memset(out, 0, sizeof(*out));
    }
}

esp_err_t node_zb_send_telemetry(const wsn_telemetry_pkt_t *pkt)
{
    ESP_RETURN_ON_FALSE(pkt != NULL, ESP_ERR_INVALID_ARG, TAG, "null pkt");
    if (!s_joined) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }

    /* Keep standard ZCL Temperature Measurement (0x0402) attribute synchronized */
    int16_t zcl_temp = pkt->temp_c100;
    esp_zb_zcl_set_attribute_val(WSN_ZB_ENDPOINT,
                                 ESP_ZB_ZCL_CLUSTER_ID_TEMP_MEASUREMENT,
                                 ESP_ZB_ZCL_CLUSTER_SERVER_ROLE,
                                 ESP_ZB_ZCL_ATTR_TEMP_MEASUREMENT_VALUE_ID,
                                 &zcl_temp, false);

    send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_TELEMETRY,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_SRV, pkt, sizeof(*pkt));
    esp_zb_lock_release();
    return ESP_OK;
}

esp_err_t node_zb_send_cmd_ack(uint32_t cmd_id, uint8_t node_id, uint8_t status)
{
    if (!s_joined) {
        return ESP_ERR_INVALID_STATE;
    }
    wsn_cmd_ack_pkt_t ack = {
        .cmd_id = cmd_id,
        .node_id = node_id,
        .status = status,
    };
    wsn_pkt_finalize(&ack, sizeof(ack));

    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_CONFIG_ACK,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, &ack, sizeof(ack));
    esp_zb_lock_release();
    return ESP_OK;
}

esp_err_t node_zb_send_ota_pull(uint32_t session_id, uint16_t next_seq)
{
    if (!s_joined) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    wsn_ota_pull_pkt_t pull = {
        .session_id = session_id,
        .node_id = s_node_id,
        .next_seq = next_seq,
    };
    wsn_pkt_finalize(&pull, sizeof(pull));
    send_custom_cmd_unlocked(0x0000U, WSN_ZB_ENDPOINT, WSN_CMD_OTA_PULL,
                             ESP_ZB_ZCL_CMD_DIRECTION_TO_CLI, &pull, sizeof(pull));
    esp_zb_lock_release();
    node_ota_note_pull_sent();
    return ESP_OK;
}

esp_err_t node_zb_open_local_permit_join(uint8_t duration_s)
{
    if (!s_is_relay || !s_joined) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = esp_zb_bdb_open_network(duration_s);
    esp_zb_lock_release();
    ESP_LOGI(TAG, "[RELAY] Local permit-join opened for %u s (err=%s)", duration_s, esp_err_to_name(err));
    return err;
}

void node_zb_request_rejoin(void)
{
    if (s_steering_busy) {
        return;
    }
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(500))) {
        s_steering_busy = true;
        ESP_LOGW(TAG, "Triggering BDB steering/rejoin after consecutive link failures...");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        esp_zb_lock_release();
    }
}

void node_zb_factory_reset(void)
{
    ESP_LOGW(TAG, "Performing Zigbee factory reset!");
    if (esp_zb_lock_acquire(pdMS_TO_TICKS(1000))) {
        esp_zb_factory_reset();
        esp_zb_lock_release();
    }
}
