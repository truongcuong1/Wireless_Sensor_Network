#include "gw_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "gw_registry.h"
#include "gw_zb.h"
#include "wsn_proto.h"

static const char *TAG = "gw_ota";

#define OTA_STAGE_LABEL   "ota_stage"
#define OTA_HTTP_TIMEOUT_MS 15000
#define OTA_QUEUE_LEN     8

typedef enum {
    EV_START = 0,
    EV_PULL,
    EV_ACK,
} ota_ev_type_t;

typedef struct {
    ota_ev_type_t type;
    uint32_t cmd_id;
    uint32_t job_id;
    uint32_t image_id;
    uint8_t  node_id;
    char     version[32];
    uint32_t image_size;
    uint32_t image_crc32;
    wsn_ota_pull_pkt_t pull;
    wsn_ota_ack_pkt_t  ack;
} ota_ev_t;

typedef enum {
    ST_WAIT_START = 0,
    ST_STREAM,
    ST_WAIT_END,
} ota_state_t;

typedef struct {
    bool     active;
    uint32_t cmd_id;
    uint32_t job_id;
    uint32_t image_id;
    uint8_t  node_id;
    uint16_t dst_short;
    char     version[32];
    uint32_t total_size;
    uint32_t total_chunks;
    uint32_t crc32;
    uint32_t next_seq;
    uint32_t session_id;
    ota_state_t state;
    int64_t  last_activity_ms;
    int64_t  start_deadline_ms;
} ota_job_t;

static gw_ota_cfg_t s_cfg;
static volatile uint32_t s_abort_request; /* job_id cần huỷ, 0 = không có */
static QueueHandle_t s_queue;
static volatile bool s_busy;
static ota_job_t s_job;
static const esp_partition_t *s_stage;

/* ------------------------------------------------------------------ */
/* Callbacks from the Zigbee task (must stay short: only enqueue)      */
/* ------------------------------------------------------------------ */

static void ota_pull_cb(const wsn_ota_pull_pkt_t *pull, uint16_t src_short)
{
    (void)src_short;
    ota_ev_t ev = { .type = EV_PULL };
    ev.pull = *pull;
    if (s_queue) {
        (void)xQueueSend(s_queue, &ev, 0);
    }
}

static void ota_ack_cb(const wsn_ota_ack_pkt_t *ack, uint16_t src_short)
{
    (void)src_short;
    ota_ev_t ev = { .type = EV_ACK };
    ev.ack = *ack;
    if (s_queue) {
        (void)xQueueSend(s_queue, &ev, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static void report_progress(const char *state, uint32_t offset, const char *detail)
{
    gw_ota_progress_record_t rec = { 0 };
    rec.job_id = s_job.job_id;
    rec.image_id = s_job.image_id;
    rec.node_id = s_job.node_id;
    rec.offset = offset;
    rec.total = s_job.total_size;
    snprintf(rec.state, sizeof(rec.state), "%s", state);
    snprintf(rec.detail, sizeof(rec.detail), "%s", detail ? detail : "");
    gw_registry_push_ota_progress(&rec);
}

static void send_abort_best_effort(const char *reason)
{
    if (s_job.dst_short == 0 || s_job.session_id == 0) {
        return;
    }
    wsn_ota_abort_pkt_t abort_pkt = {
        .session_id = s_job.session_id,
        .node_id = s_job.node_id,
    };
    wsn_pkt_finalize(&abort_pkt, sizeof(abort_pkt));
    (void)gw_zb_send_ota_abort(s_job.dst_short, &abort_pkt);
    ESP_LOGW(TAG, "OTA abort sent to node %u (%s)", s_job.node_id, reason);
}

static void fail_job(const char *detail)
{
    ESP_LOGE(TAG, "OTA job %lu (node %u) FAILED: %s",
             (unsigned long)s_job.job_id, s_job.node_id, detail);
    send_abort_best_effort(detail);
    report_progress("failed", s_job.next_seq * WSN_OTA_CHUNK_SIZE, detail);
    if (s_job.cmd_id != 0) {
        gw_registry_push_cmd_ack(s_job.cmd_id, "fail", detail);
    }
    gw_registry_push_event("ota_failed", s_job.node_id, detail);
    memset(&s_job, 0, sizeof(s_job));
    s_busy = false;
}

static void finish_job(void)
{
    ESP_LOGI(TAG, "OTA job %lu (node %u) SUCCESS, fw=%s",
             (unsigned long)s_job.job_id, s_job.node_id, s_job.version);
    report_progress("success", s_job.total_size, "node rebooted into new image");
    if (s_job.cmd_id != 0) {
        gw_registry_push_cmd_ack(s_job.cmd_id, "ok", "firmware updated");
    }
    gw_registry_set_node_fw(s_job.node_id, s_job.version);
    gw_registry_push_event("ota_done", s_job.node_id, s_job.version);
    memset(&s_job, 0, sizeof(s_job));
    s_busy = false;
}

/* ------------------------------------------------------------------ */
/* Image download (HTTP -> staging partition)                          */
/* ------------------------------------------------------------------ */

static esp_err_t download_image(uint32_t image_id, uint32_t expect_size,
                                uint32_t expect_crc, uint32_t *out_crc,
                                uint32_t *out_size)
{
    s_stage = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                       ESP_PARTITION_SUBTYPE_DATA_UNDEFINED,
                                       OTA_STAGE_LABEL);
    if (!s_stage) {
        ESP_LOGE(TAG, "staging partition '%s' missing", OTA_STAGE_LABEL);
        return ESP_ERR_NOT_FOUND;
    }

    char url[256];
    snprintf(url, sizeof(url), "%s/api/v1/firmware/%lu/download",
             s_cfg.server_base_url, (unsigned long)image_id);

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return ESP_ERR_NO_MEM;
    }
    esp_http_client_set_header(client, "X-Gateway-Key", s_cfg.gateway_key);

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }
    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ESP_LOGE(TAG, "HTTP %d for %s", status, url);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Downloading image #%lu (%d bytes) from %s",
             (unsigned long)image_id, content_len, url);

    if (content_len > 0) {
        if ((uint32_t)content_len > WSN_OTA_MAX_IMAGE_BYTES) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ESP_ERR_INVALID_SIZE;
        }
        err = esp_partition_erase_range(s_stage, 0,
                                        ((uint32_t)content_len + 0xFFFU) & ~0xFFFU);
        if (err != ESP_OK) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return err;
        }
    }

    uint8_t *buf = malloc(4096);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }

    uint32_t crc = wsn_crc32_begin();
    uint32_t total = 0;
    bool ok = true;
    while (true) {
        int n = esp_http_client_read(client, (char *)buf, 4096);
        if (n < 0) {
            ESP_LOGE(TAG, "HTTP read error at %lu", (unsigned long)total);
            ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        if (total + (uint32_t)n > WSN_OTA_MAX_IMAGE_BYTES) {
            ESP_LOGE(TAG, "image larger than %u bytes", WSN_OTA_MAX_IMAGE_BYTES);
            ok = false;
            break;
        }
        if (esp_partition_write(s_stage, total, buf, (size_t)n) != ESP_OK) {
            ESP_LOGE(TAG, "flash write failed at %lu", (unsigned long)total);
            ok = false;
            break;
        }
        crc = wsn_crc32_update(crc, buf, (size_t)n);
        total += (uint32_t)n;
    }
    free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (!ok) {
        return ESP_FAIL;
    }
    crc = wsn_crc32_end(crc);

    if (expect_size != 0 && total != expect_size) {
        ESP_LOGE(TAG, "size mismatch: got %lu, expected %lu",
                 (unsigned long)total, (unsigned long)expect_size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (expect_crc != 0 && crc != expect_crc) {
        ESP_LOGE(TAG, "crc mismatch: got %08lx, expected %08lx",
                 (unsigned long)crc, (unsigned long)expect_crc);
        return ESP_ERR_INVALID_CRC;
    }
    if (total < 64) {
        ESP_LOGE(TAG, "downloaded image too small (%lu bytes)", (unsigned long)total);
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "Image staged: %lu bytes crc=%08lx", (unsigned long)total,
             (unsigned long)crc);
    *out_crc = crc;
    *out_size = total;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Chunk streaming                                                     */
/* ------------------------------------------------------------------ */

static void send_end_packet(void)
{
    wsn_ota_end_pkt_t end_pkt = {
        .session_id = s_job.session_id,
        .total_chunks = (uint16_t)s_job.total_chunks,
        .image_crc32 = s_job.crc32,
    };
    wsn_pkt_finalize(&end_pkt, sizeof(end_pkt));
    if (gw_zb_send_ota_end(s_job.dst_short, &end_pkt) != ESP_OK) {
        ESP_LOGW(TAG, "failed to send OTA_END");
    }
    s_job.state = ST_WAIT_END;
    s_job.last_activity_ms = now_ms();
}

static void send_window(uint32_t from_seq)
{
    s_job.next_seq = from_seq;
    uint32_t sent = 0;
    while (s_job.next_seq < s_job.total_chunks && sent < WSN_OTA_WINDOW) {
        uint32_t seq = s_job.next_seq;
        uint32_t off = seq * WSN_OTA_CHUNK_SIZE;
        uint32_t remain = s_job.total_size - off;
        uint8_t n = (remain > WSN_OTA_CHUNK_SIZE) ? WSN_OTA_CHUNK_SIZE : (uint8_t)remain;

        wsn_ota_data_pkt_t pkt = {
            .session_id = s_job.session_id,
            .seq = (uint16_t)seq,
            .len = n,
        };
        if (esp_partition_read(s_stage, off, pkt.data, n) != ESP_OK) {
            fail_job("staging read failed");
            return;
        }
        wsn_pkt_finalize(&pkt, sizeof(pkt));
        if (gw_zb_send_ota_data(s_job.dst_short, &pkt) != ESP_OK) {
            fail_job("zigbee send failed");
            return;
        }
        s_job.next_seq++;
        sent++;
        /* Small pacing gap so the parent router can relay each frame and
         * the node's radio stays in RX without overflowing APS queues. */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_job.last_activity_ms = now_ms();

    if (s_job.next_seq >= s_job.total_chunks) {
        send_end_packet();
    }
}

/* ------------------------------------------------------------------ */
/* Worker                                                              */
/* ------------------------------------------------------------------ */

static void handle_start(const ota_ev_t *ev)
{
    if (s_busy) {
        if (ev->cmd_id) {
            gw_registry_push_cmd_ack(ev->cmd_id, "fail", "gateway busy with another OTA job");
        }
        return;
    }
    uint16_t dst_short = 0;
    if (!gw_registry_find_short_by_node_id(ev->node_id, &dst_short, NULL)) {
        gw_registry_push_cmd_ack(ev->cmd_id, "fail", "node not registered on gateway");
        return;
    }

    memset(&s_job, 0, sizeof(s_job));
    s_job.active = true;
    s_job.cmd_id = ev->cmd_id;
    s_job.job_id = ev->job_id;
    s_job.image_id = ev->image_id;
    s_job.node_id = ev->node_id;
    s_job.dst_short = dst_short;
    snprintf(s_job.version, sizeof(s_job.version), "%s", ev->version);
    s_job.session_id = (uint32_t)(now_ms() & 0x7FFFFFFFU) ^ (ev->job_id << 8) ^ ev->node_id;
    if (s_job.session_id == 0) {
        s_job.session_id = 1;
    }
    s_busy = true;

    report_progress("downloading", 0, "fetching image from server");
    gw_registry_push_event("ota_started", s_job.node_id, s_job.version);

    uint32_t crc = 0;
    uint32_t actual_size = 0;
    esp_err_t err = download_image(ev->image_id, ev->image_size, ev->image_crc32,
                                   &crc, &actual_size);
    if (err != ESP_OK) {
        fail_job("firmware download failed");
        return;
    }
    s_job.crc32 = crc;
    s_job.total_size = actual_size;
    s_job.total_chunks = (s_job.total_size + WSN_OTA_CHUNK_SIZE - 1) / WSN_OTA_CHUNK_SIZE;
    if (s_job.total_chunks > 0xFFFFU) {
        fail_job("image has too many chunks");
        return;
    }
    s_job.next_seq = 0;
    s_job.state = ST_WAIT_START;
    s_job.start_deadline_ms = now_ms() + WSN_OTA_START_TIMEOUT_MS;
    s_job.last_activity_ms = now_ms();

    wsn_ota_start_pkt_t start_pkt = {
        .session_id = s_job.session_id,
        .image_id = s_job.image_id,
        .node_id = s_job.node_id,
        .total_size = s_job.total_size,
        .image_crc32 = s_job.crc32,
    };
    wsn_pkt_finalize(&start_pkt, sizeof(start_pkt));
    if (gw_zb_send_ota_start(s_job.dst_short, &start_pkt) != ESP_OK) {
        fail_job("failed to send OTA_START");
        return;
    }
    report_progress("pushing", 0, "OTA_START sent");
    ESP_LOGI(TAG, "OTA_START session=%lu node=%u size=%lu chunks=%lu crc=%08lx",
             (unsigned long)s_job.session_id, s_job.node_id,
             (unsigned long)s_job.total_size, (unsigned long)s_job.total_chunks,
             (unsigned long)s_job.crc32);
}

static void handle_pull(const ota_ev_t *ev)
{
    if (!s_busy || !s_job.active) {
        return;
    }
    if (ev->pull.session_id != s_job.session_id || ev->pull.node_id != s_job.node_id) {
        return;
    }
    s_job.last_activity_ms = now_ms();

    if (s_job.state == ST_WAIT_START) {
        s_job.state = ST_STREAM;
        ESP_LOGI(TAG, "node %u ready, streaming from seq %u", s_job.node_id,
                 (unsigned)ev->pull.next_seq);
    }
    if (s_job.state == ST_WAIT_END || ev->pull.next_seq >= s_job.total_chunks) {
        send_end_packet();
        return;
    }
    if (ev->pull.next_seq < s_job.next_seq) {
        /* Node missed part of the last window: rewind to what it asks for. */
        ESP_LOGW(TAG, "node asks for seq %u (sent %lu), rewinding",
                 (unsigned)ev->pull.next_seq, (unsigned long)s_job.next_seq);
    }
    uint32_t from = ev->pull.next_seq;
    if (from >= s_job.total_chunks) {
        send_end_packet();
        return;
    }
    send_window(from);
}

static void handle_ack(const ota_ev_t *ev)
{
    if (!s_busy || !s_job.active) {
        return;
    }
    if (ev->ack.session_id != s_job.session_id || ev->ack.node_id != s_job.node_id) {
        return;
    }
    s_job.last_activity_ms = now_ms();
    if (ev->ack.status != WSN_OTA_STATUS_OK) {
        char det[64];
        snprintf(det, sizeof(det), "node rejected OTA (status=%u)", ev->ack.status);
        fail_job(det);
        return;
    }
    if (s_job.state == ST_WAIT_END && ev->ack.next_seq >= s_job.total_chunks) {
        finish_job();
    }
}

static void ota_task(void *arg)
{
    (void)arg;
    ota_ev_t ev;
    while (true) {
        if (xQueueReceive(s_queue, &ev, pdMS_TO_TICKS(500)) == pdPASS) {
            switch (ev.type) {
            case EV_START: handle_start(&ev); break;
            case EV_PULL:  handle_pull(&ev);  break;
            case EV_ACK:   handle_ack(&ev);   break;
            default: break;
            }
        }
        if (s_busy) {
            uint32_t req = s_abort_request;
            if (req != 0 && s_job.job_id == req) {
                s_abort_request = 0;
                fail_job("aborted by server");
                continue;
            }
            int64_t now = now_ms();
            if (s_job.state == ST_WAIT_START && now > s_job.start_deadline_ms) {
                fail_job("node did not answer OTA_START");
            } else if (now - s_job.last_activity_ms > WSN_OTA_PROGRESS_TIMEOUT_MS) {
                fail_job("OTA progress timeout");
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

esp_err_t gw_ota_start(const gw_ota_cfg_t *cfg)
{
    if (!cfg || !cfg->server_base_url || !cfg->gateway_key) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    s_queue = xQueueCreate(OTA_QUEUE_LEN, sizeof(ota_ev_t));
    if (!s_queue) {
        return ESP_ERR_NO_MEM;
    }
    gw_zb_register_ota_callbacks(ota_ack_cb, ota_pull_cb);
    BaseType_t ok = xTaskCreate(ota_task, "gw_ota", 6144, NULL, 5, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t gw_ota_start_job(uint32_t cmd_id, uint32_t job_id, uint32_t image_id,
                           uint8_t node_id, const char *version,
                           uint32_t image_size, uint32_t image_crc32)
{
    if (!s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (node_id == 0 || image_id == 0 || image_size == 0 ||
        image_size > WSN_OTA_MAX_IMAGE_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    ota_ev_t ev = {
        .type = EV_START,
        .cmd_id = cmd_id,
        .job_id = job_id,
        .image_id = image_id,
        .node_id = node_id,
        .image_size = image_size,
        .image_crc32 = image_crc32,
    };
    snprintf(ev.version, sizeof(ev.version), "%s", version ? version : "unknown");
    return (xQueueSend(s_queue, &ev, pdMS_TO_TICKS(100)) == pdPASS) ? ESP_OK
                                                                    : ESP_ERR_TIMEOUT;
}

bool gw_ota_busy(void)
{
    return s_busy;
}

esp_err_t gw_ota_abort_job(uint32_t job_id)
{
    if (job_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_busy || s_job.job_id != job_id) {
        return ESP_ERR_INVALID_STATE; /* job đã xong hoặc không phải job đang chạy */
    }
    s_abort_request = job_id;
    return ESP_OK;
}
