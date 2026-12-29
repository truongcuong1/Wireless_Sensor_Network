# Hợp đồng API: Gateway (ESP32-C6) ⇄ Server (FastAPI) ⇄ Dashboard

> Tài liệu này là "nguồn sự thật" cho cả firmware gateway lẫn server. Mọi thay đổi phải sửa ở đây trước.

Quy ước chung
- JSON UTF-8. Thời gian: **epoch mili-giây UTC** (`*_ms`) khi đi giữa gateway ↔ server. Server lưu `DATETIME(3)` UTC.
- Nhiệt độ: `°C` kiểu float (node gửi `temp_c100` = 0.01 °C, gateway chia 100).
- `node_id` : số logic 1..5 gán cứng trong firmware node (Kconfig). `ieee` : địa chỉ EUI-64 dạng `"aa:bb:cc:dd:ee:ff:00:11"`.
- Khoá duy nhất 1 bản tin: `(node_id, boot_id, seq)`. Server phải **idempotent** (nhận trùng thì bỏ qua, không lỗi).

## 1. Gateway → Server: `POST /api/v1/gateway/sync`

Header: `X-Gateway-Key: <GATEWAY_API_KEY>`; `Content-Type: application/json`.
Gateway gọi endpoint này **định kỳ (mặc định 5 s)** và ngay khi có dữ liệu; vừa đẩy uplink vừa nhận lệnh downlink.

Request:
```json
{
  "gw_id": "GW-C6-01",
  "gw_epoch_ms": 1765950000000,
  "uptime_s": 1234,
  "wifi_rssi": -55,
  "zb": {"pan_id": 12345, "channel": 25, "permit_join_s": 0, "nodes_known": 5},
  "readings": [
    {
      "node_id": 3, "ieee": "60:55:f9:ff:fe:12:34:56", "short_addr": 4660,
      "role": "leaf",
      "boot_id": 2, "seq": 120,
      "node_uptime_ms": 3600000,
      "temp_c": 25.44,
      "flags": 0,
      "retry": 0,
      "period_s": 30,
      "hops": 2,
      "parent_short": 22136,
      "rssi": -61, "lqi": 210,
      "gw_rx_ms": 1765949999000
    }
  ],
  "nodes": [
    {
      "node_id": 3, "ieee": "60:55:f9:ff:fe:12:34:56", "short_addr": 4660, "role": "leaf",
      "parent_short": 22136, "parent_node_id": 1, "hops": 2,
      "lqi": 210, "rssi": -61, "online": true, "last_seen_ms": 1765949999000,
      "report_period_s": 30, "sample_period_s": 10,
      "alert_high_c": 35.0, "alert_low_c": 10.0,
      "fw": "1.0.0"
    }
  ],
  "events": [
    {"ts_ms": 1765949999000, "type": "node_offline", "node_id": 1, "detail": "no packet for 95 s"}
  ],
  "pings": [
    {"ts_ms": 1765949999000, "node_id": 3, "token": 77, "rtt_ms": 41.2, "aps_ack_ms": 18.0, "hops": 2, "ok": true}
  ],
  "cmd_acks": [
    {"cmd_id": 12, "status": "ok", "detail": ""}
  ]
}
```
`flags` bit-field của node: bit0 `TEMP_HIGH` (≥ alert_high), bit1 `TEMP_LOW` (≤ alert_low), bit2 `SENSOR_ERR`, bit3 `HW_ALERT` (cờ comparator MCP9808), bit4 `LATE` (bản tin lưu đệm, gửi bù sau khi mất đường), bit5 `IS_RELAY`.
`role`: `"relay"` | `"leaf"`. Các trường có thể thiếu: `hops`, `parent_short`, `parent_node_id`, `rssi`, `lqi` (null hoặc bỏ qua).
`event.type` ∈ `gw_boot, node_joined, node_left, node_online, node_offline, relay_lost, relay_recovered, route_changed, permit_join, duplicate_dropped, wifi_reconnect, info`.

Response `200`:
```json
{
  "ok": true,
  "server_epoch_ms": 1765950000123,
  "accepted": {"readings": 1, "duplicates": 0},
  "commands": [
    {"cmd_id": 12, "type": "set_config", "node_id": 3,
     "params": {"report_period_s": 60, "sample_period_s": 20, "alert_high_c": 33.0, "alert_low_c": 12.0}},
    {"cmd_id": 13, "type": "ping", "node_id": 3, "params": {"count": 5}},
    {"cmd_id": 14, "type": "permit_join", "node_id": null, "params": {"seconds": 120, "target": "gateway"}},
    {"cmd_id": 15, "type": "identify", "node_id": 2, "params": {"seconds": 10}}
  ]
}
```
- `set_config.params`: tập con bất kỳ của `report_period_s` (5..3600), `sample_period_s` (2..600), `alert_high_c`, `alert_low_c`.
- `permit_join.params.target` ∈ `gateway` | `node` (khi `node`, `node_id` là relay cần mở permit join).
- Lệnh chỉ được trả **một lần** (đánh dấu `sent`); gateway báo lại qua `cmd_acks` (`ok`/`fail`). Lệnh `sent` mà quá 60 s không có ack → `timeout`.

## 2. Dashboard REST (JWT Bearer, `Authorization: Bearer <token>`)

Vai trò: `admin` (đọc + ghi/cấu hình/lệnh), `viewer` (chỉ đọc).

| Method | Path | Mô tả |
|---|---|---|
| POST | `/api/v1/auth/login` | body `{username,password}` → `{access_token, token_type, role, expires_in}` |
| GET | `/api/v1/auth/me` | thông tin user |
| GET | `/api/v1/nodes` | danh sách node + trạng thái + reading mới nhất (không phân trang, ≤ 5-50 node) |
| GET | `/api/v1/nodes/{id}` | chi tiết 1 node |
| GET | `/api/v1/nodes/{id}/readings?limit=50&before_id=` | **cursor pagination** (lazy loading bảng lịch sử), mới → cũ. Trả `{items:[...], next_before_id: int|null}`. Có lọc `from_ms`,`to_ms` |
| GET | `/api/v1/nodes/{id}/series?from_ms=&to_ms=&max_points=300` | chuỗi thời gian đã **downsample** (bucket avg/min/max) cho biểu đồ |
| GET | `/api/v1/readings?limit=50&before_id=&node_id=` | feed toàn bộ node, cursor |
| GET | `/api/v1/alerts?state=open|all&limit=50&before_id=` | cảnh báo |
| POST | `/api/v1/alerts/{id}/ack` | (admin) xác nhận cảnh báo |
| GET | `/api/v1/events?limit=50&before_id=` | sự kiện mạng (offline/online/relay_lost…) |
| GET | `/api/v1/topology` | `{gateway:{...}, nodes:[{node_id,role,online,hops,parent_node_id,lqi,rssi}], links:[{child,parent}]}` (parent = `0` ⇒ gateway) |
| GET | `/api/v1/thresholds` ; PUT `/api/v1/thresholds` (admin) | ngưỡng mặc định + riêng từng node `{node_id|null, high_c, low_c}` |
| POST | `/api/v1/nodes/{id}/config` (admin) | body = `set_config.params`; tạo command, trả `{cmd_id}` |
| POST | `/api/v1/nodes/{id}/ping` (admin) | body `{count}`; tạo command |
| POST | `/api/v1/network/permit-join` (admin) | body `{seconds, target, node_id?}` |
| GET | `/api/v1/commands?limit=` | trạng thái các lệnh đã tạo |
| GET | `/api/v1/stats/network?from_ms=&to_ms=` | theo node: `expected`, `received`, `pdr_pct`, `avg_retry`, `avg_rssi`, `avg_lqi`, `hops`, `gap_count` ; tính PDR theo khoảng trống `seq` trong từng `boot_id` |
| GET | `/api/v1/stats/pings?node_id=&limit=` | RTT: `n`, `avg`, `p50`, `p95`, `max`, `loss_pct`, cùng danh sách thô |
| GET | `/api/v1/export/readings.csv?node_id=&from_ms=&to_ms=` | CSV (UTF-8 BOM, mở được bằng Excel); stream, không nạp hết RAM |
| GET | `/api/v1/export/readings.xlsx?...` | Excel (openpyxl, write_only) |
| GET | `/api/v1/export/pings.csv`, `/export/events.csv` | log thô cho báo cáo T2/T3/T6 |
| WS | `/ws/live?token=` | đẩy realtime: `{"type":"reading"|"alert"|"node"|"event", "data":{...}}` |
| GET | `/healthz` | `{"status":"ok","db":true}` |
| GET | `/` | dashboard tĩnh (SPA nhẹ, lazy loading) |

Cảnh báo (server tính, ngoài cờ của node)
- `temp_high` / `temp_low`: so với ngưỡng riêng của node → fallback ngưỡng chung; có **hysteresis 0.5 °C** và chỉ mở 1 alert `open` cho mỗi (node, loại); tự `closed` khi trở lại bình thường.
- `node_offline`: không có reading/status mới quá `3 × period_s + 15 s` (tác vụ nền 10 s/lần) hoặc gateway gửi event `node_offline`; tự đóng khi có lại dữ liệu.
- `relay_lost`: relay offline (severity cao hơn); `hw_alert`: cờ bit3.

## 3. Lazy loading (dashboard)
- Thẻ node: biểu đồ chỉ nạp (`/series`) khi thẻ cuộn vào viewport (`IntersectionObserver`), thư viện chart nạp động bằng `import()`/script on-demand.
- Bảng lịch sử: infinite scroll theo `next_before_id`.
- Các tab (Topology, Alerts, Network stats, Admin) là module JS nạp khi mở tab lần đầu.

## 4. Cơ sở dữ liệu MySQL (tối thiểu)
`gateways`, `nodes`, `readings` (UNIQUE `node_id,boot_id,seq`; index `node_id, id DESC` và `node_id, gw_rx_at`), `alerts`, `events`, `pings`, `commands`, `thresholds`, `users`. `server/sql/schema.sql` phải khớp models SQLAlchemy.

## OTA (cập nhật firmware từ xa)

| Method | Path | Mô tả |
|---|---|---|
| POST | `/api/v1/firmware?version=1.1.0&filename=node.bin&notes=` | (admin) upload **raw body** (không multipart), 1 KiB..1 MiB; server tính CRC32 + SHA-256, lưu `data/firmware/{id}.bin`, trả `{id, version, size_bytes, crc32, sha256}` |
| GET | `/api/v1/firmware` | danh sách image đã upload (mới → cũ) |
| GET | `/api/v1/firmware/{id}/download` | (gateway key) tải image; header `X-Firmware-Version`, `X-Firmware-Crc32` |
| POST | `/api/v1/ota/jobs` (admin) | body `{node_id, image_id}` → tạo `OtaJob` (state `queued`) + command type `ota`; trả job (`id`, `state`, `percent`, `version`, `command`) |
| GET | `/api/v1/ota/jobs?limit=` | danh sách job + tiến độ `%` |
| GET | `/api/v1/ota/jobs/{id}` | chi tiết 1 job |
| POST | `/api/v1/ota/jobs/{id}/abort` (admin) | huỷ job đang chạy; 409 nếu đã kết thúc; enqueue command `ota_abort` |

Luồng: `upload → POST /ota/jobs → gateway sync nhận command "ota" → gateway GET /firmware/{id}/download (X-Gateway-Key) → lưu staging → OTA_START tới node → node PULL từng cửa sổ 24 chunk × 32 B → OTA_END + CRC32 → node ACK success rồi reboot vào slot mới → sau reboot node join + telemetry đầu tiên thì `esp_ota_mark_app_valid_cancel_rollback()`; nếu quá 120 s chưa xác nhận thì bootloader rollback → gateway gửi `ota_progress` trong `/gateway/sync` → server cập nhật `ota_jobs` + `nodes.fw`.

- Lệnh OTA **không bị timeout** bởi `cmd_timeout_s` (command_queue bỏ qua type `ota` khi job chưa kết thúc).
- Trạng thái job: `queued → downloading → pushing → success | failed | aborted`.
- Sự kiện WS: `ota` (kèm `job_id, state, progress_bytes, total_bytes`).
