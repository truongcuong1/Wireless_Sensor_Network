#include "node_app.h"
#include <string.h>
#include "board.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mcp9808.h"
#include "node_ota.h"
#include "node_store.h"
#include "node_zb.h"
#include "wsn_backoff.h"
#include "wsn_proto.h"

static const char *TAG = "node_app";

/* Event bits waking the node application state machine */
#define EV_ACK_RECEIVED     (1U << 0)
#define EV_CFG_UPDATED      (1U << 1)
#define EV_FORCE_REPORT     (1U << 2)
#define EV_BTN_PermitJoin   (1U << 3)
#define EV_FACTORY_RESET    (1U << 4)

/* Store-and-forward ring buffer capacity during relay/parent outage (Test T6) */
#define TX_RING_CAP         16U

typedef struct {
    uint32_t seq;
    uint32_t uptime_ms;
    int16_t  temp_c100;
    uint8_t  flags;
} staged_sample_t;

static node_app_init_t s_init;
static node_runtime_cfg_t s_cfg;
static SemaphoreHandle_t s_lock = NULL;
static EventGroupHandle_t s_ev = NULL;

static bool s_sensor_ok = false;
static uint32_t s_seq_counter = 0;
static volatile uint32_t s_last_acked_seq = 0;
static uint32_t s_consecutive_tx_failures = 0;

/* Store-and-forward ring buffer */
static staged_sample_t s_ring[TX_RING_CAP];
static size_t s_ring_head = 0;
static size_t s_ring_count = 0;

/* Exponential Moving Average / smoothing accumulator between report intervals */
static int32_t s_acc_temp_c100 = 0;
static uint32_t s_acc_samples = 0;
static uint8_t s_latched_flags = 0;
static int16_t s_last_temp_c100 = 2500;
static bool s_prev_threshold_alert = false;

static void ring_push(const staged_sample_t *item)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ring_count == TX_RING_CAP) {
        /* Drop oldest when buffer is full, advance head */
        s_ring_head = (s_ring_head + 1U) % TX_RING_CAP;
        s_ring_count--;
    }
    size_t tail = (s_ring_head + s_ring_count) % TX_RING_CAP;
    s_ring[tail] = *item;
    s_ring_count++;
    xSemaphoreGive(s_lock);
}

static bool ring_peek(staged_sample_t *out)
{
    bool has = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ring_count > 0) {
        *out = s_ring[s_ring_head];
        has = true;
    }
    xSemaphoreGive(s_lock);
    return has;
}

static void ring_pop(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ring_count > 0) {
        s_ring_head = (s_ring_head + 1U) % TX_RING_CAP;
        s_ring_count--;
    }
    xSemaphoreGive(s_lock);
}

static void on_button_event(board_btn_event_t ev, void *ctx)
{
    (void)ctx;
    if (!s_ev) {
        return;
    }
    if (ev == BOARD_BTN_LONG_PRESS) {
        xEventGroupSetBits(s_ev, EV_FACTORY_RESET);
    } else if (ev == BOARD_BTN_SHORT_PRESS) {
        if (s_init.is_relay) {
            xEventGroupSetBits(s_ev, EV_BTN_PermitJoin | EV_FORCE_REPORT);
        } else {
            xEventGroupSetBits(s_ev, EV_FORCE_REPORT);
        }
    }
}

static void on_zb_telemetry_ack(const wsn_telemetry_ack_pkt_t *ack)
{
    if (ack->boot_id == s_cfg.boot_id) {
        s_last_acked_seq = ack->seq;
        if (s_ev) {
            xEventGroupSetBits(s_ev, EV_ACK_RECEIVED);
        }
    }
}

static void on_zb_set_config(const wsn_cfg_pkt_t *cmd)
{
    uint8_t status = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    node_runtime_cfg_t updated = s_cfg;

    if (cmd->field_mask & WSN_CFG_MASK_REPORT_PERIOD) {
        if (cmd->report_period_s >= WSN_REPORT_PERIOD_MIN_S &&
            cmd->report_period_s <= WSN_REPORT_PERIOD_MAX_S) {
            updated.report_period_s = cmd->report_period_s;
        } else {
            status = 1;
        }
    }
    if (cmd->field_mask & WSN_CFG_MASK_SAMPLE_PERIOD) {
        if (cmd->sample_period_s >= WSN_SAMPLE_PERIOD_MIN_S &&
            cmd->sample_period_s <= WSN_SAMPLE_PERIOD_MAX_S) {
            updated.sample_period_s = cmd->sample_period_s;
        } else {
            status = 2;
        }
    }
    if (cmd->field_mask & WSN_CFG_MASK_ALERT_HIGH) {
        updated.alert_high_c100 = cmd->alert_high_c100;
    }
    if (cmd->field_mask & WSN_CFG_MASK_ALERT_LOW) {
        updated.alert_low_c100 = cmd->alert_low_c100;
    }
    if (updated.alert_low_c100 >= updated.alert_high_c100) {
        status = 3;
    }
    if (status == 0) {
        if (updated.sample_period_s > updated.report_period_s) {
            updated.sample_period_s = updated.report_period_s;
        }
        s_cfg = updated;
    }
    xSemaphoreGive(s_lock);

    if (status == 0) {
        (void)node_store_save_cfg(&updated);
        if (s_sensor_ok) {
            (void)mcp9808_set_alert_window(updated.alert_high_c100, updated.alert_low_c100, !s_init.is_relay);
        }
        ESP_LOGI(TAG, "Remote config applied (cmd_id=%lu): report=%us sample=%us high=%.2fC low=%.2fC",
                 (unsigned long)cmd->cmd_id, updated.report_period_s, updated.sample_period_s,
                 updated.alert_high_c100 / 100.0f, updated.alert_low_c100 / 100.0f);
        if (s_ev) {
            xEventGroupSetBits(s_ev, EV_CFG_UPDATED);
        }
    }
    board_led_pulse(80);
    extern volatile uint32_t g_wsn_pending_cfg_cmd_id;
    extern volatile uint8_t  g_wsn_pending_cfg_status;
    g_wsn_pending_cfg_cmd_id = cmd->cmd_id;
    g_wsn_pending_cfg_status = status;
    if (s_ev) {
        xEventGroupSetBits(s_ev, EV_CFG_UPDATED);
    }
}

volatile uint32_t g_wsn_pending_cfg_cmd_id = 0;
volatile uint8_t  g_wsn_pending_cfg_status = 0;

static void on_zb_identify(const wsn_identify_pkt_t *id_cmd)
{
    ESP_LOGI(TAG, "Identify command: blink LED for %u s", id_cmd->seconds);
    board_led_identify(id_cmd->seconds);
}

static void perform_sensor_sample(bool *out_urgent_alert)
{
    if (out_urgent_alert) {
        *out_urgent_alert = false;
    }

    mcp9808_sample_t smp = {0};
    esp_err_t err = s_sensor_ok ? mcp9808_read(&smp) : ESP_ERR_NOT_FOUND;

    uint8_t flags = s_init.is_relay ? WSN_FLAG_IS_RELAY : 0U;

    if (err != ESP_OK) {
        if (s_init.allow_mock_sensor) {
            /* Optional bench-test wave (~25.00..28.50 C) when devkit has no MCP9808 attached */
            int64_t sec = esp_timer_get_time() / 1000000LL;
            int16_t wave = (int16_t)((sec % 70) * 5);
            smp.temp_c100 = (int16_t)(2500 + (int16_t)s_init.node_id * 35 + wave);
            smp.temp_c = smp.temp_c100 / 100.0f;
        } else {
            flags |= WSN_FLAG_SENSOR_ERR;
            smp.temp_c100 = s_last_temp_c100;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int16_t hi = s_cfg.alert_high_c100;
    int16_t lo = s_cfg.alert_low_c100;
    xSemaphoreGive(s_lock);

    if (!(flags & WSN_FLAG_SENSOR_ERR)) {
        s_last_temp_c100 = smp.temp_c100;
        if (smp.temp_c100 >= hi) {
            flags |= WSN_FLAG_TEMP_HIGH;
        }
        if (smp.temp_c100 <= lo) {
            flags |= WSN_FLAG_TEMP_LOW;
        }
        if (smp.flag_t_crit || smp.flag_t_upper || smp.flag_t_lower || board_mcp_alert_is_active()) {
            flags |= WSN_FLAG_HW_ALERT;
        }
        s_acc_temp_c100 += smp.temp_c100;
        s_acc_samples++;
    }

    s_latched_flags |= flags;

    bool now_alert = (flags & (WSN_FLAG_TEMP_HIGH | WSN_FLAG_TEMP_LOW | WSN_FLAG_HW_ALERT)) != 0;
    if (now_alert && !s_prev_threshold_alert && out_urgent_alert) {
        *out_urgent_alert = true; /* Edge-triggered immediate report on threshold crossing */
    }
    s_prev_threshold_alert = now_alert;

    ESP_LOGI(TAG, "[Sample] T=%.2f C (flags=0x%02X, hw_alert_pin=%d)",
             smp.temp_c100 / 100.0f, flags, (int)board_mcp_alert_is_active());
}

static void stage_report_packet(void)
{
    int16_t report_temp = s_last_temp_c100;
    if (s_acc_samples > 0) {
        report_temp = (int16_t)(s_acc_temp_c100 / (int32_t)s_acc_samples);
    }
    uint8_t flags = s_latched_flags | (s_init.is_relay ? WSN_FLAG_IS_RELAY : 0U);

    s_acc_temp_c100 = 0;
    s_acc_samples = 0;
    s_latched_flags = 0;

    s_seq_counter++;
    staged_sample_t item = {
        .seq = s_seq_counter,
        .uptime_ms = (uint32_t)(esp_timer_get_time() / 1000ULL),
        .temp_c100 = report_temp,
        .flags = flags,
    };
    ring_push(&item);
}

static bool transmit_one_staged_with_backoff(const staged_sample_t *item, bool is_backlog)
{
    if (!node_zb_is_joined()) {
        return false;
    }

    wsn_backoff_t bo;
    wsn_backoff_init(&bo, 280, 3200, s_init.max_app_retries);

    node_runtime_cfg_t cfg_snap;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cfg_snap = s_cfg;
    xSemaphoreGive(s_lock);

    while (true) {
        node_link_info_t li;
        node_zb_get_link_info(&li);
        if (!li.joined) {
            return false;
        }

        wsn_telemetry_pkt_t pkt;
        memset(&pkt, 0, sizeof(pkt));
        pkt.node_id = s_init.node_id;
        pkt.flags = item->flags | (is_backlog ? WSN_FLAG_LATE : 0U);
        memcpy(pkt.ieee, li.ieee, 8);
        pkt.boot_id = cfg_snap.boot_id;
        pkt.seq = item->seq;
        pkt.uptime_ms = item->uptime_ms;
        pkt.temp_c100 = item->temp_c100;
        pkt.retry = bo.attempt;
        pkt.hops = li.hops;
        pkt.report_period_s = cfg_snap.report_period_s;
        pkt.sample_period_s = cfg_snap.sample_period_s;
        pkt.alert_high_c100 = cfg_snap.alert_high_c100;
        pkt.alert_low_c100 = cfg_snap.alert_low_c100;
        pkt.parent_short = li.parent_short;
        pkt.parent_rssi = li.parent_rssi;
        pkt.parent_lqi = li.parent_lqi;
        wsn_pkt_finalize(&pkt, sizeof(pkt));

        xEventGroupClearBits(s_ev, EV_ACK_RECEIVED);
        board_tx_marker_set(true);
        int64_t t_tx_us = esp_timer_get_time();
        esp_err_t tx_err = node_zb_send_telemetry(&pkt);

        if (tx_err == ESP_OK) {
            EventBits_t bits = xEventGroupWaitBits(
                s_ev, EV_ACK_RECEIVED, pdTRUE, pdFALSE,
                pdMS_TO_TICKS(s_init.ack_timeout_ms));
            board_tx_marker_set(false);

            if ((bits & EV_ACK_RECEIVED) && s_last_acked_seq == item->seq) {
                int64_t ack_rtt_ms = (esp_timer_get_time() - t_tx_us) / 1000LL;
                s_consecutive_tx_failures = 0;
                board_led_pulse(20);
                ESP_LOGI(TAG, "[TX OK] seq=%lu T=%.2fC retry=%u hops=%u parent=0x%04X rssi=%d lqi=%u ack_rtt=%lldms",
                         (unsigned long)pkt.seq, pkt.temp_c100 / 100.0f, pkt.retry,
                         pkt.hops, pkt.parent_short, (int)pkt.parent_rssi, pkt.parent_lqi,
                         (long long)ack_rtt_ms);
                return true;
            }
        } else {
            board_tx_marker_set(false);
        }

        uint32_t backoff_ms = 0;
        if (!wsn_backoff_next_delay(&bo, &backoff_ms)) {
            s_consecutive_tx_failures++;
            ESP_LOGW(TAG, "[TX FAIL] seq=%lu unacknowledged after %u retries (consec_fail=%lu)",
                     (unsigned long)item->seq, s_init.max_app_retries,
                     (unsigned long)s_consecutive_tx_failures);
            if (s_consecutive_tx_failures >= 2U) {
                /* Proactive self-healing rejoin when Relay/parent dies (Test T6) */
                node_zb_request_rejoin();
            }
            return false;
        }

        ESP_LOGW(TAG, "[BEB Retry %u/%u] seq=%lu waiting %lu ms before retransmit...",
                 bo.attempt, s_init.max_app_retries,
                 (unsigned long)item->seq, (unsigned long)backoff_ms);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
    }
}

static void flush_tx_ring(void)
{
    staged_sample_t item;
    size_t sent_this_cycle = 0;
    while (sent_this_cycle < 4U && ring_peek(&item)) {
        uint32_t age_ms = (uint32_t)(esp_timer_get_time() / 1000ULL) - item.uptime_ms;
        bool is_backlog = (age_ms > 5000U);
        if (transmit_one_staged_with_backoff(&item, is_backlog)) {
            ring_pop();
            sent_this_cycle++;
        } else {
            /* Keep in store-and-forward ring for next recovery cycle */
            break;
        }
    }
}

static void node_app_task(void *arg)
{
    (void)arg;

    int64_t now_ms = esp_timer_get_time() / 1000LL;
    int64_t next_sample_ms = now_ms + 1000LL;
    int64_t next_report_ms = now_ms + (int64_t)wsn_jitter_period_ms(s_cfg.report_period_s * 1000U, 15);

    while (true) {
        board_poll_button();

        /* OTA: confirm/rollback a freshly flashed image, and retry a lost
         * data window by re-sending PULL(next_seq). */
        node_ota_tick(node_zb_is_joined(), s_last_acked_seq > 0U);
        uint32_t ota_session = 0;
        uint16_t ota_next_seq = 0;
        if (node_ota_pull_due(&ota_session, &ota_next_seq)) {
            (void)node_zb_send_ota_pull(ota_session, ota_next_seq);
        }

        now_ms = esp_timer_get_time() / 1000LL;
        int64_t wait_sample = next_sample_ms - now_ms;
        int64_t wait_report = next_report_ms - now_ms;
        int64_t sleep_ms = (wait_sample < wait_report) ? wait_sample : wait_report;
        if (sleep_ms < 20LL) {
            sleep_ms = 20LL;
        }
        /* Cap slice when button is held so 3s long-press detection stays responsive */
        if (gpio_get_level(BOARD_PIN_BTN_BOOT) == 0 && sleep_ms > 100LL) {
            sleep_ms = 100LL;
        }

        EventBits_t bits = xEventGroupWaitBits(
            s_ev,
            EV_CFG_UPDATED | EV_FORCE_REPORT | EV_BTN_PermitJoin | EV_FACTORY_RESET,
            pdTRUE, pdFALSE,
            pdMS_TO_TICKS((uint32_t)sleep_ms));

        board_poll_button();

        if (bits & EV_FACTORY_RESET) {
            board_led_identify(2);
            vTaskDelay(pdMS_TO_TICKS(500));
            node_zb_factory_reset();
        }

        if (bits & EV_BTN_PermitJoin) {
            (void)node_zb_open_local_permit_join(180);
            board_led_identify(2);
        }

        if (bits & EV_CFG_UPDATED) {
            uint32_t cid = g_wsn_pending_cfg_cmd_id;
            uint8_t st = g_wsn_pending_cfg_status;
            if (cid != 0) {
                g_wsn_pending_cfg_cmd_id = 0;
                (void)node_zb_send_cmd_ack(cid, s_init.node_id, st);
            }
            now_ms = esp_timer_get_time() / 1000LL;
            next_sample_ms = now_ms + 200LL;
            next_report_ms = now_ms + (int64_t)wsn_jitter_period_ms(s_cfg.report_period_s * 1000U, 10);
        }

        now_ms = esp_timer_get_time() / 1000LL;
        bool urgent = false;
        if (now_ms >= next_sample_ms || (bits & EV_FORCE_REPORT)) {
            perform_sensor_sample(&urgent);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint32_t smp_ms = (uint32_t)s_cfg.sample_period_s * 1000U;
            xSemaphoreGive(s_lock);
            next_sample_ms = (esp_timer_get_time() / 1000LL) + (int64_t)smp_ms;
        }

        now_ms = esp_timer_get_time() / 1000LL;
        if (now_ms >= next_report_ms || urgent || (bits & EV_FORCE_REPORT)) {
            stage_report_packet();
            flush_tx_ring();

            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint32_t rep_ms = (uint32_t)s_cfg.report_period_s * 1000U;
            xSemaphoreGive(s_lock);
            /* Periodic desynchronization jitter (+/-10%) avoids multi-node synchronized collisions */
            next_report_ms = (esp_timer_get_time() / 1000LL) + (int64_t)wsn_jitter_period_ms(rep_ms, 10);
        } else if (s_ring_count > 0 && node_zb_is_joined()) {
            /* Opportunistically drain backlog once rejoined */
            flush_tx_ring();
        }
    }
}

esp_err_t node_app_start(const node_app_init_t *init)
{
    if (!init) {
        return ESP_ERR_INVALID_ARG;
    }
    s_init = *init;
    s_lock = xSemaphoreCreateMutex();
    s_ev = xEventGroupCreate();

    ESP_ERROR_CHECK(board_init(on_button_event, NULL));
    ESP_ERROR_CHECK(node_ota_init());

    /* Load persisted runtime config and increment monotonic boot_id */
    s_cfg.report_period_s = init->default_report_s;
    s_cfg.sample_period_s = init->default_sample_s;
    s_cfg.alert_high_c100 = init->default_high_c100;
    s_cfg.alert_low_c100 = init->default_low_c100;
    ESP_ERROR_CHECK(node_store_init_and_load(&s_cfg));

    /* Initialize MCP9808-E/MS on GPIO10 (SDA) / GPIO11 (SCL) at 0x18 */
    mcp9808_config_t mcfg = {
        .sda_io = BOARD_PIN_I2C_SDA,
        .scl_io = BOARD_PIN_I2C_SCL,
        .i2c_addr = BOARD_MCP9808_I2C_ADDR,
        .scl_speed_hz = 100000U,
        .resolution = MCP9808_RES_0_0625C,
        /* Leaf nodes shut MCP9808 down (0.1 uA) between samples to maximize battery life */
        .low_power_shutdown_between_reads = !init->is_relay,
    };
    if (mcp9808_init(&mcfg) == ESP_OK) {
        s_sensor_ok = true;
        (void)mcp9808_set_alert_window(s_cfg.alert_high_c100, s_cfg.alert_low_c100, !init->is_relay);
    } else {
        s_sensor_ok = false;
        ESP_LOGW(TAG, "MCP9808 init failed (mock_fallback=%d)", (int)init->allow_mock_sensor);
    }

    node_zb_callbacks_t cbs = {
        .on_telemetry_ack = on_zb_telemetry_ack,
        .on_set_config = on_zb_set_config,
        .on_identify = on_zb_identify,
    };
    ESP_ERROR_CHECK(node_zb_start(init->node_id, init->is_relay, init->zb_tx_power_dbm,
                                  init->zb_channel, &cbs));

    BaseType_t ok = xTaskCreate(node_app_task, "wsn_node_app", 4096, NULL, 5, NULL);
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}
