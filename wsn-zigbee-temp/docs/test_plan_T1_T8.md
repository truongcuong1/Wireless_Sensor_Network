# Kế hoạch Kiểm thử & Nghiệm thu Thực nghiệm T1 – T8 (EE4552)

Tài liệu này hướng dẫn quy trình thực hiện trọn vẹn **8 bài kiểm thử bắt buộc (T1..T8)** trong mục 5 của Đề bài EE4552 bằng chính phần cứng và phần mềm của dự án.

---

## T1. Đo & Đối chiếu Nhiệt độ (MCP9808-E/MS)
- **Mục tiêu**: Kiểm chứng độ chính xác, sai số hệ thống (bias) và độ lặp lại của 5 nút cảm biến so với nhiệt kế chuẩn tham chiếu.
- **Thiết lập**: Đặt 5 PCB Node (`Relay 1, Relay 2, Leaf 3, Leaf 4, Leaf 5`) cạnh đầu đo nhiệt kế tham chiếu trong phòng kín gió (ổn định nhiệt 10 phút), chu kỳ lấy mẫu `10 s`, chu kỳ gửi `10 s`, thu `N = 50` mẫu/nút tại 2–3 mức nhiệt độ (phòng điều hòa ~22°C, phòng thường ~28°C, gần nguồn ấm ~36°C để đồng thời kiểm tra chân phần cứng `IO12_Alert` và cờ `WSN_FLAG_TEMP_HIGH` / `WSN_FLAG_HW_ALERT`).
- **Công thức báo cáo**:
  - Sai số trung bình: $\overline{e}_i = \frac{1}{N}\sum_{k=1}^{N} (T_{i,k} - T_{\text{ref},k})$ (so sánh với datasheet MCP9808: $\pm 0.25^\circ\text{C}$ typ, $\pm 0.5^\circ\text{C}$ max).
  - Độ lệch chuẩn (độ lặp lại): $s_i = \sqrt{\frac{1}{N-1}\sum_{k=1}^{N}(T_{i,k} - \overline{T}_i)^2}$.
- **Xuất dữ liệu**: Trên Dashboard → **Chi tiết Node** → bấm **Xuất CSV / Xuất Excel**.

---

## T2. Truyền thông 1-Hop (Đối chứng)
- **Mục tiêu**: Đánh giá PDR, độ trễ RTT và RSSI/LQI ở khoảng cách truyền trực tiếp 1 chặng (`Node -> Gateway`, `hops = 1`).
- **Thiết lập**: Bật `Gateway (ESP32-C6)` (Kênh 25, `TX Power = +8 dBm`) và `Relay 1` (hoặc `Leaf 3` join trực tiếp vào Gateway khi mở Permit-Join trên Gateway). Đặt cách nhau 3 m, 8 m, 15 m (LOS - tầm nhìn thẳng). Chu kỳ gửi `5 s`, thu tối thiểu **100 bản tin nguồn** (`~8.5 phút`).
- **Đo độ trễ RTT** (đúng quy định đề bài khi không dùng đồng hồ GPS chung):
  - Trên Dashboard → tab **Quản trị** → chọn Node → bấm **Ping RTT** (`count = 20` gói × 5 lần = 100 mẫu RTT).
  - Xem ngay `avg`, `p50`, `p95`, `max`, `loss_pct` ở tab **Thống kê mạng** và bấm **Xuất `pings.csv`**.

---

## T3. Truyền thông Đa chặng ≥ 2-Hop (Điều kiện bắt buộc nghiệm thu!)
- **Mục tiêu**: Chứng minh dữ liệu từ `Leaf 3, 4, 5` đi qua `Relay 1 / Relay 2` rồi mới tới `Gateway` (`hops = 2`), ghi nhận đầy đủ sơ đồ tuyến, log tại Source / Relay / Gateway và độ trễ 2-hop.
- **Cách ép cấu hình 2-Hop chuẩn 100% (kể cả khi demo trên bàn bảo vệ đồ án)**:
  1. Cấp nguồn `Gateway` và `Relay 1`, `Relay 2` trước → đợi Relay 1 và Relay 2 hiện `ONLINE (hops = 1, parent = Gateway)` trên sơ đồ **Topology**.
  2. Trên Dashboard → tab **Quản trị → Permit Join**: chọn **`Mục tiêu: Relay cụ thể (Node 1 hoặc Node 2)`**, thời gian `180 giây` → bấm **Mở Permit Join**. (Lệnh này đóng MAC Association trên Gateway `0x0000` và chỉ mở nhận con trên Relay được chọn!).
  3. Cấp nguồn (hoặc giữ nút `BOOT` 3 giây để Factory Reset) trên `Leaf 3, 4, 5` → Leaf sẽ kết nối bắt buộc qua Relay, hiển thị ngay trên sơ đồ SVG: `Gateway (0x0000) ──► Relay 1 ──► Leaf 3 (2 hops)`!
  4. *(Tùy chọn bổ sung)*: Giảm `CONFIG_WSN_ZB_TX_POWER_DBM=-10` và đặt Gateway ở Phòng A, Relay ở Hành lang, Leaf ở Phòng B khuất tường bê tông.
- **Minh chứng thu thập**:
  - Ảnh/video tab **Topology** hiển thị cây 2 chặng, `parent_node_id = 1` hoặc `2`, `hops = 2`.
  - Log USB Serial đồng thời trên `Leaf 3` (`[TX OK] seq=... hops=2 parent=0x...`), `Relay 1`, và `Gateway` (`[CSV_RAW],...,hops=2,...`).
  - So sánh RTT 1-hop (T2) vs RTT 2-hop (T3) từ `pings.csv` (RTT 2-hop tăng thêm chi phí xử lý chuyển tiếp tại Relay + 1 lần CSMA/CA CCA).

---

## T4. Tải Đa Nút (1 vs 3 vs 5 Nút phát đồng thời)
- **Mục tiêu**: Đánh giá hiệu quả của CSMA/CA + Periodic Jitter + Truncated BEB khi tăng mật độ lưu lượng.
- **Thiết lập**: Dùng chức năng **Cấu hình từ xa** trên Dashboard đặt `report_period_s = 5 s` lần lượt cho: (a) chỉ 1 nút; (b) 3 nút; (c) toàn bộ 5 nút (2 Relay + 3 Leaf). Mỗi cấu hình thu ≥ **100 bản tin/nút**.
- **Chỉ tiêu phân tích** (lấy trực tiếp từ tab **Thống kê mạng** `/api/v1/stats/network`):
  - Tỷ lệ giao gói thành công:
    $$\text{PDR}_i = \frac{N_{\text{received},i}}{\text{seq}_{\max,i} - \text{seq}_{\min,i} + 1} \times 100\%$$
  - Số lần phát lại trung bình `avg_retry` và độ trễ `RTT p95` khi số nút tăng từ 1 → 3 → 5.

---

## T5. Vị trí & Vật cản trong Tòa nhà
- **Mục tiêu**: Khảo sát suy hao đường truyền 2.4 GHz qua tường gạch, cửa gỗ/kính, góc khuất hành lang hoặc khác tầng.
- **Thiết lập**: Giữ cố định Gateway, di chuyển nút đo tại 4 kịch bản: (1) Cùng phòng 5 m LOS; (2) Cách 1 tường gạch 8 m NLOS; (3) Cách 2 tường / góc hành lang chữ L 15 m (1-hop suy giảm mạnh vs đặt thêm Relay ở góc hành lang thành 2-hop!); (4) Khác tầng qua cầu thang.
- **Phân tích**: Lập đồ thị `RSSI (dBm)`, `LQI`, `PDR (%)`, `avg_retry` theo vị trí; chỉ ra ngưỡng RSSI/LQI mà liên kết 1-hop bắt đầu rớt gói và chứng minh vai trò của Relay khôi phục PDR lên ~99–100%.

---

## T6. Lỗi Mạng & Tự Phục hồi khi Ngắt Relay (Fault Tolerance & Rerouting)
- **Mục tiêu**: Đo thời gian phát hiện mất Relay, trạng thái cảnh báo trên Dashboard, khả năng tự chuyển tuyến (reroute) của Leaf sang Relay dự phòng và xả gói lưu đệm (`WSN_FLAG_LATE`).
- **Quy trình thực hiện**:
  1. Cho mạng chạy ổn định ở cấu hình: `Leaf 3` đi 2-hop qua `Relay 1`, `Relay 2` đặt ở vị trí phủ sóng chồng lấn, chu kỳ gửi `10 s`.
  2. Ghi lại mốc thời gian $t_0$: **Rút nguồn `Relay 1`**.
  3. Quan sát và ghi mốc thời gian:
     - $t_{\text{detect}}$: Thời điểm Gateway/Server phát cảnh báo đỏ **`relay_lost` (Node 1 OFFLINE)** trên Dashboard & tab Sự kiện ($\Delta t_{\text{detect}} = t_{\text{detect}} - t_0 \approx 3 \times T_{\text{rep}} + 15\text{ s}$).
     - $t_{\text{reroute}}$: Thời điểm `Leaf 3` sau 2 lần mất ACK tự động kích hoạt Rejoin sang `Relay 2`, sơ đồ Topology cập nhật cạnh nối `Leaf 3 ──► Relay 2` kèm sự kiện **`route_changed`** và các gói tin lưu đệm có cờ `LATE` (`bit 4`) đổ về không mất mẫu nhiệt độ!
  4. Cấp nguồn lại cho `Relay 1` → ghi nhận thời gian sự kiện **`relay_recovered`**.

---

## T7. Đo Tiêu thụ Năng lượng & Phân tích Đánh đổi (Header J5)
- **Mục tiêu**: Đo dòng các trạng thái (`I_sleep`, `I_sensor`, `I_TX`, `I_RX`), tính duty cycle, dòng trung bình $I_{\text{avg}}$ và ước tính tuổi thọ pin ở ít nhất **2 chu kỳ gửi** (`T_rep = 10 s` vs `T_rep = 60 s`).
- **Cách đo trên PCB tự thiết kế**:
  1. Cấp pin 3.7 V vào `J2` (rút cáp USB để mạch Mux `Q1` dùng hoàn toàn dòng từ pin và không nuôi khối USB).
  2. **Rút nắp chụp jumper trên Header `J5` (`V_IN_BUS` ↔ `LDO_IN`)**, mắc nối tiếp thiết bị đo dòng (Nordic PPK2 / Otii Arc / đồng hồ vạn năng thang µA–mA hoặc điện trở shunt $10\,\Omega$ + Oscilloscope; có thể kẹp thêm kênh số của Oscilloscope vào `J4 Pin 1 - IO2` để thấy rõ sườn xung lúc phát TX!).
  3. Chạy công cụ tính toán đối chiếu lý thuyết & thực nghiệm đi kèm dự án:
     ```powershell
     python tools/energy_model.py --capacity-mah 2000 --csv energy_T7.csv
     ```
  4. Phân tích đánh đổi **Độ trễ cập nhật / Thời gian phát hiện lỗi** ($\propto T_{\text{rep}}$) $\leftrightarrow$ **Tuổi thọ pin** (Leaf ngủ Light Sleep đạt hàng trăm ngày, trong khi Relay luôn mở RX ~21.5 mA cần nguồn cắm điện hoặc pin dung lượng lớn).

---

## T8. Tích hợp Đầu-Cuối (End-to-End Acceptance Demo)
- **Checklist nghiệm thu đầy đủ trên bàn bảo vệ**:
  - [x] 5 Node phần cứng thật (2 Relay + 3 Leaf) + 1 Gateway ESP32-C6 + Server FastAPI + MySQL + Dashboard.
  - [x] Sơ đồ Topology chứng minh trực quan đường truyền ≥ 2-hop.
  - [x] Hiển thị nhiệt độ theo từng Node ID realtime qua WebSocket + lịch sử cuộn Lazy Loading.
  - [x] Hơ ấm cảm biến MCP9808 vượt ngưỡng → bật ngay cảnh báo `temp_high` & `hw_alert`; nguội xuống dưới `high - 0.5°C` (hysteresis) → tự động đóng cảnh báo.
  - [x] Đổi chu kỳ gửi từ xa trên Dashboard → Node nhận lệnh, lưu NVS và gửi theo chu kỳ mới.
  - [x] Rút nguồn Relay 1 → báo `relay_lost` + Leaf tự reroute sang Relay 2.
  - [x] Xuất file CSV & Excel mở trực tiếp trên Microsoft Excel hiển thị chuẩn tiếng Việt.

## OT. OTA Update (kiểm thử riêng cho tính năng cập nhật firmware)

| ID | Mục tiêu | Cách thực hiện | Kỳ vọng |
|---|---|---|---|
| OT1 | Upload firmware | `curl -X POST "http://localhost:8000/api/v1/firmware?version=1.1.0&filename=node.bin" --data-binary @build/wsn_zigbee_node.bin -H "Authorization: Bearer <admin>"` | 201, `size_bytes` đúng, `crc32` khớp `zlib.crc32` |
| OT2 | Từ chối file rác | upload file 100 B / 2 MiB | 400/413, không tạo image |
| OT3 | Tạo job | `POST /api/v1/ota/jobs {node_id:4, image_id:1}` | `job_id`, command `ota` xuất hiện trong `/commands` |
| OT4 | Gateway tải image | bật gateway, xem log | `gw_ota: downloading image`, staging CRC khớp header |
| OT5 | Truyền theo cửa sổ | log node/gateway | mỗi PULL trả 24 chunk × 32 B; tiến độ tăng đều; không mất chunk (retry PULL) |
| OT6 | CRC sai | cố tình sửa 1 byte trong staging (test) | node trả `bad_crc`, gateway `fail`, job `failed` |
| OT7 | Rollback | firmware mới không join được | sau 120 s node tự `esp_ota_mark_app_invalid_rollback_and_reboot`, chạy lại bản cũ, job `failed` |
| OT8 | Thành công | firmware hợp lệ | node reboot, join, telemetry đầu tiên → `success`; `nodes.fw` đổi thành `1.1.0`; dashboard hiển thị |
| OT9 | Abort | `POST /ota/jobs/{id}/abort` khi đang push | gateway dừng sau ≤ 2 s, node nhận OTA_ABORT, job `aborted` |
| OT10 | Mất điện giữa chừng | rút nguồn node khi đang push | node khởi động lại bản cũ (chưa `set_boot_partition`), job `failed` do watchdog 30 s |

Ghi chú: OTA dùng partition `ota_0/ota_1` (node) + `ota_stage` (gateway); bật `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`.
