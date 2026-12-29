#include "gw_cmd.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "gw_ota.h"
#include "gw_registry.h"
#include "gw_zb.h"
#include "wsn_proto.h"

static const char *TAG = "gw_cmd";

static void handle_one_command(const cJSON *item)
{
    const cJSON *j_id = cJSON_GetObjectItemCaseSensitive(item, "cmd_id");
    const cJSON *j_type = cJSON_GetObjectItemCaseSensitive(item, "type");
    const cJSON *j_node = cJSON_GetObjectItemCaseSensitive(item, "node_id");
    const cJSON *j_params = cJSON_GetObjectItemCaseSensitive(item, "params");

    if (!cJSON_IsNumber(j_id) || !cJSON_IsString(j_type) || !j_type->valuestring) {
        return;
    }
    uint32_t cmd_id = (uint32_t)j_id->valuedouble;
    const char *type = j_type->valuestring;
    uint8_t node_id = cJSON_IsNumber(j_node) ? (uint8_t)j_node->valueint : 0;

    if (strcmp(type, "permit_join") == 0) {
        int seconds = 120;
        const char *target = "gateway";
        if (cJSON_IsObject(j_params)) {
            const cJSON *js = cJSON_GetObjectItemCaseSensitive(j_params, "seconds");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(j_params, "target");
            if (cJSON_IsNumber(js)) {
                seconds = js->valueint;
            }
            if (cJSON_IsString(jt) && jt->valuestring) {
                target = jt->valuestring;
            }
        }
        if (seconds < 0) seconds = 0;
        if (seconds > 254) seconds = 254;

        if (strcmp(target, "node") == 0 && node_id > 0) {
            uint16_t r_short = 0;
            bool is_relay = false;
            if (!gw_registry_find_short_by_node_id(node_id, &r_short, &is_relay) || !is_relay) {
                gw_registry_push_cmd_ack(cmd_id, "fail", "target relay unknown or not a router");
                return;
            }
            esp_err_t err = gw_zb_set_permit_join(true, r_short, (uint8_t)seconds);
            gw_registry_push_cmd_ack(cmd_id, (err == ESP_OK) ? "ok" : "fail", "relay permit_join sent");
            char det[64];
            snprintf(det, sizeof(det), "permit_join %ds exclusively on Relay #%u (0x%04X)",
                     seconds, node_id, r_short);
            gw_registry_push_event("permit_join", node_id, det);
        } else {
            esp_err_t err = gw_zb_set_permit_join(false, 0x0000U, (uint8_t)seconds);
            gw_registry_push_cmd_ack(cmd_id, (err == ESP_OK) ? "ok" : "fail", "gateway permit_join set");
            char det[64];
            snprintf(det, sizeof(det), "permit_join %ds on network", seconds);
            gw_registry_push_event("permit_join", -1, det);
        }
        return;
    }

    /* Commands below require a known node_id -> short_addr */
    uint16_t dst_short = 0;
    if (node_id == 0 || !gw_registry_find_short_by_node_id(node_id, &dst_short, NULL)) {
        gw_registry_push_cmd_ack(cmd_id, "fail", "node_id not yet registered on gateway");
        return;
    }

    if (strcmp(type, "ota") == 0) {
        uint32_t job_id = 0, image_id = 0, size = 0, crc32 = 0;
        const char *version = "unknown";
        if (cJSON_IsObject(j_params)) {
            const cJSON *jj = cJSON_GetObjectItemCaseSensitive(j_params, "job_id");
            const cJSON *ji = cJSON_GetObjectItemCaseSensitive(j_params, "image_id");
            const cJSON *jv = cJSON_GetObjectItemCaseSensitive(j_params, "version");
            const cJSON *js = cJSON_GetObjectItemCaseSensitive(j_params, "size");
            const cJSON *jc = cJSON_GetObjectItemCaseSensitive(j_params, "crc32");
            if (cJSON_IsNumber(jj)) job_id = (uint32_t)jj->valuedouble;
            if (cJSON_IsNumber(ji)) image_id = (uint32_t)ji->valuedouble;
            if (cJSON_IsString(jv) && jv->valuestring) version = jv->valuestring;
            if (cJSON_IsNumber(js)) size = (uint32_t)js->valuedouble;
            if (cJSON_IsNumber(jc)) crc32 = (uint32_t)jc->valuedouble;
        }
        esp_err_t err = gw_ota_start_job(cmd_id, job_id, image_id, node_id, version, size, crc32);
        if (err != ESP_OK) {
            gw_registry_push_cmd_ack(cmd_id, "fail", "cannot start OTA job");
            return;
        }
        ESP_LOGI(TAG, "OTA job %lu queued for node %u (image %lu, %lu bytes)",
                 (unsigned long)job_id, node_id, (unsigned long)image_id,
                 (unsigned long)size);
        return;
    }

    if (strcmp(type, "ota_abort") == 0) {
        uint32_t job_id = 0;
        if (cJSON_IsObject(j_params)) {
            const cJSON *jj = cJSON_GetObjectItemCaseSensitive(j_params, "job_id");
            if (cJSON_IsNumber(jj)) {
                job_id = (uint32_t)jj->valuedouble;
            }
        }
        esp_err_t err = gw_ota_abort_job(job_id);
        if (err == ESP_OK) {
            gw_registry_push_cmd_ack(cmd_id, "ok", "aborting OTA job");
        } else {
            gw_registry_push_cmd_ack(cmd_id, "fail", "OTA job not running");
        }
        return;
    }

    if (strcmp(type, "set_config") == 0) {
        wsn_cfg_pkt_t pkt = {0};
        pkt.cmd_id = cmd_id;
        pkt.node_id = node_id;

        if (cJSON_IsObject(j_params)) {
            const cJSON *j_rep = cJSON_GetObjectItemCaseSensitive(j_params, "report_period_s");
            const cJSON *j_smp = cJSON_GetObjectItemCaseSensitive(j_params, "sample_period_s");
            const cJSON *j_hi  = cJSON_GetObjectItemCaseSensitive(j_params, "alert_high_c");
            const cJSON *j_lo  = cJSON_GetObjectItemCaseSensitive(j_params, "alert_low_c");

            if (cJSON_IsNumber(j_rep)) {
                pkt.field_mask |= WSN_CFG_MASK_REPORT_PERIOD;
                pkt.report_period_s = (uint16_t)j_rep->valueint;
            }
            if (cJSON_IsNumber(j_smp)) {
                pkt.field_mask |= WSN_CFG_MASK_SAMPLE_PERIOD;
                pkt.sample_period_s = (uint16_t)j_smp->valueint;
            }
            if (cJSON_IsNumber(j_hi)) {
                pkt.field_mask |= WSN_CFG_MASK_ALERT_HIGH;
                pkt.alert_high_c100 = (int16_t)lround(j_hi->valuedouble * 100.0);
            }
            if (cJSON_IsNumber(j_lo)) {
                pkt.field_mask |= WSN_CFG_MASK_ALERT_LOW;
                pkt.alert_low_c100 = (int16_t)lround(j_lo->valuedouble * 100.0);
            }
        }
        if (pkt.field_mask == 0) {
            gw_registry_push_cmd_ack(cmd_id, "fail", "empty set_config params");
            return;
        }
        wsn_pkt_finalize(&pkt, sizeof(pkt));
        esp_err_t err = gw_zb_send_set_config(dst_short, &pkt);
        if (err != ESP_OK) {
            gw_registry_push_cmd_ack(cmd_id, "fail", "zigbee send failed");
        } else {
            ESP_LOGI(TAG, "Dispatched SET_CONFIG cmd_id=%lu -> node %u (0x%04X)",
                     (unsigned long)cmd_id, node_id, dst_short);
        }
    } else if (strcmp(type, "ping") == 0) {
        int count = 5;
        if (cJSON_IsObject(j_params)) {
            const cJSON *jc = cJSON_GetObjectItemCaseSensitive(j_params, "count");
            if (cJSON_IsNumber(jc)) {
                count = jc->valueint;
            }
        }
        esp_err_t err = gw_zb_start_ping_burst(cmd_id, node_id, dst_short, (uint8_t)count);
        if (err != ESP_OK) {
            gw_registry_push_cmd_ack(cmd_id, "fail", "failed to start ping burst");
        }
    } else if (strcmp(type, "identify") == 0) {
        int secs = 10;
        if (cJSON_IsObject(j_params)) {
            const cJSON *js = cJSON_GetObjectItemCaseSensitive(j_params, "seconds");
            if (cJSON_IsNumber(js)) {
                secs = js->valueint;
            }
        }
        if (secs < 1) secs = 5;
        wsn_identify_pkt_t idp = {
            .cmd_id = cmd_id,
            .node_id = node_id,
            .seconds = (uint16_t)secs,
        };
        wsn_pkt_finalize(&idp, sizeof(idp));
        if (gw_zb_send_identify(dst_short, &idp) != ESP_OK) {
            gw_registry_push_cmd_ack(cmd_id, "fail", "zigbee identify send failed");
        }
    } else {
        gw_registry_push_cmd_ack(cmd_id, "fail", "unsupported command type");
    }
}

void gw_cmd_dispatch_array(const cJSON *commands_arr)
{
    if (!cJSON_IsArray(commands_arr)) {
        return;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, commands_arr) {
        handle_one_command(item);
    }
}
