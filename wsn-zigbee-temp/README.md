# Hệ thống Mạng Cảm biến Không dây Đa chặng Zigbee Giám sát Nhiệt độ Tòa nhà (EE4552)

> **Đề tài học phần EE4552 – Mạng Cảm biến Không dây (ĐH Bách Khoa Hà Nội)**:  
> *Thiết kế và Đánh giá Mạng Cảm biến Không dây Đa chặng Dạng Cây / Mesh (Zigbee 3.0 / IEEE 802.15.4) Giám sát Nhiệt độ trong Tòa nhà.*

---

## 1. Tổng quan Kiến trúc Hệ thống

- **5 Nút Cảm biến Nhiệt độ (PCB tự thiết kế: `ESP32-H2-MINI-1-H4S` + `MCP9808-E/MS` + `RT9080-33G` + `AO3401A`)**:
  - **Node 1 & Node 2 (`Relay Router - ZR`)**: Thiết bị FFD luôn bật thu RF để chuyển tiếp gói tin đa chặng, duy trì bảng láng giềng/định tuyến Mesh (AODV + Link Status LQI), lưu đệm bản tin gián tiếp (Indirect Transmission) cho nút con ngủ, đồng thời tự đo nhiệt độ tại chỗ.
  - **Node 3, Node 4 & Node 5 (`Leaf Sleepy End Device - ZED`)**: Thiết bị RFD tiết kiệm năng lượng, kết nối qua Relay (**chứng minh đường truyền ≥ 2 hop**), ngủ **Light Sleep** (~18 µA) và đưa cảm biến `MCP9808` về **Shutdown** (0.1 µA) giữa các chu kỳ đo.
- **1 Gateway Đa Giao thức bên ngoài (`ESP32-C6`)**:
  - Chạy đồng thời **Zigbee 3.0 Coordinator** (Kênh 25 – 2475 MHz) và **Wi-Fi 6 Station** trên cùng một chip nhờ bộ phân xử đồng tồn tại RF (`esp_coex_wifi_i154_enable()`).
  - Khử trùng lặp LRU `(node_id, boot_id, seq)`, đệm RAM 128 gói chống đứt mạng, đồng bộ hai chiều với Server qua `POST /api/v1/gateway/sync` (`X-Gateway-Key`) và xuất song song log CSV chuẩn `[CSV_RAW]` qua cổng USB Serial.
- **Backend Server (`Python FastAPI` + `MySQL 8.0`)**:
  - Lưu trữ lịch sử bền vững, chống trùng lặp nguyên tử (`UNIQUE KEY (node_id, boot_id, seq)`), phát hiện lỗi mạng (`node_offline`, `relay_lost`, `route_changed`), cảnh báo nhiệt độ có trễ **Hysteresis 0.5°C**, thống kê chất lượng mạng (**PDR, RTT p50/p95, RSSI, LQI**), xuất **CSV (UTF-8 BOM)** & **Excel (.xlsx)** dạng stream, đẩy dữ liệu thời gian thực qua **WebSocket `/ws/live`**.
- **Web Dashboard Tiếng Việt (3-Tier Lazy Loading SPA)**:
  - **Tầng 1**: Code-splitting nạp động từng tab bằng ES Module `import()`.
  - **Tầng 2**: `IntersectionObserver` chỉ tải dữ liệu chuỗi thời gian `/series` và nạp `chart.umd.min.js` khi thẻ node cuộn vào khung nhìn.
  - **Tầng 3**: Bảng lịch sử bản tin/sự kiện cuộn vô tận (**Cursor Infinite Scroll** với `before_id`, không dùng `OFFSET`).

---

## 2. Cấu trúc Thư mục Toàn Dự án

```text
wsn-zigbee-temp/
├── README.md                           # Tổng quan & Hướng dẫn vận hành đầu-cuối
├── docs/
│   ├── api_contract.md                 # Hợp đồng giao tiếp Gateway ⇄ FastAPI ⇄ Dashboard
│   ├── hardware_and_bom.md             # Phân tích schematic Altium, bảng chân GPIO & BOM
│   ├── wsn_theory_and_protocol.md      # Lý thuyết CSMA/CA, Multi-hop AODV, Khung tin 39B, Kiến trúc GW
│   └── test_plan_T1_T8.md              # Kịch bản thực nghiệm & công thức cho 8 bài đo T1..T8
├── firmware/
│   ├── README.md                       # Hướng dẫn cấu hình & nạp ESP-IDF
│   ├── build_all.bat / build_all.ps1   # Script build/flash tự động 5 Node + Gateway
│   ├── components/
│   │   ├── wsn_proto/                  # Giao thức nhị phân ứng dụng WSN + CRC-8
│   │   └── wsn_backoff/                # Periodic Jitter + Truncated Binary Exponential Backoff
│   ├── node/                           # Project ESP-IDF cho ESP32-H2-MINI-1-H4S + MCP9808
│   │   ├── profiles/                   # relay1, relay2, leaf3, leaf4, leaf5 (.defaults)
│   │   ├── components/                 # board, mcp9808, node_store, node_zb, node_app
│   │   └── main/
│   └── gateway/                        # Project ESP-IDF cho ESP32-C6 Coordinator + Wi-Fi
│       ├── components/                 # gw_wifi, gw_time, gw_registry, gw_zb, gw_cmd, gw_uplink
│       └── main/
├── server/
│   ├── README.md                       # Hướng dẫn MySQL 8.0, FastAPI & Simulator
│   ├── requirements.txt
│   ├── .env.example
│   ├── run.ps1
│   ├── sql/schema.sql                  # Schema MySQL 8.0 chuẩn InnoDB utf8mb4 DATETIME(3)
│   ├── app/                            # FastAPI chia module: routers/, services/, static/
│   ├── tools/simulator.py              # Giả lập Gateway + 5 Node đa chặng + kịch bản đứt Relay
│   └── tests/                          # Bộ kiểm thử tự động pytest (10/10 PASS)
└── tools/
    ├── energy_model.py                 # Mô hình tính Duty Cycle, dòng trung bình & tuổi thọ pin (T7)
    └── serial_csv_logger.py            # Thu log CSV thô & tính PDR trực tiếp từ USB Gateway (T2-T6)
```

---

## 3. Hướng dẫn Vận hành Nhanh từ Đầu đến Cuối

### Bước 1: Khởi tạo Cơ sở dữ liệu MySQL 8.0
Mở **MySQL Command Line Client** (hoặc MySQL Workbench) với quyền `root` và chạy:
```sql
CREATE DATABASE IF NOT EXISTS wsn_zigbee CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
CREATE USER IF NOT EXISTS 'wsn_user'@'localhost' IDENTIFIED BY 'wsn_pass';
GRANT ALL PRIVILEGES ON wsn_zigbee.* TO 'wsn_user'@'localhost';
FLUSH PRIVILEGES;
```
Sau đó nạp bảng (tùy chọn — FastAPI cũng tự động khởi tạo bảng khi chạy lần đầu):
```powershell
mysql -u wsn_user -pwsn_pass wsn_zigbee < server\sql\schema.sql
```

### Bước 2: Chạy FastAPI Server & Mở Dashboard
```powershell
cd server
Copy-Item .env.example .env
# Mặc định .env đã trỏ sẵn tới MySQL: mysql+pymysql://wsn_user:wsn_pass@127.0.0.1:3306/wsn_zigbee?charset=utf8mb4
# (Nếu muốn chạy thử ngay không cần MySQL, bỏ dấu # ở dòng DATABASE_URL=sqlite:///./wsn_dev.db trong .env)

.\.venv\Scripts\uvicorn.exe app.main:app --host 0.0.0.0 --port 8000
```
Mở trình duyệt tại **`http://localhost:8000`**:
- Tài khoản Quản trị (toàn quyền cấu hình từ xa, ping, permit-join, ack): `admin` / `admin123`
- Tài khoản Quan sát (chỉ xem & xuất dữ liệu): `viewer` / `viewer123`

### Bước 3: Chạy Thử nghiệm Giả lập 5 Node Đa chặng (chưa cần cắm mạch thật)
Mở một cửa sổ PowerShell thứ hai:
```powershell
cd server
# Chạy 5 node (2 Relay 1-hop + 3 Leaf 2-hop), giả lập ngắt Relay #1 ở giây thứ 20 để xem tự động Reroute!
.\.venv\Scripts\python.exe tools\simulator.py --server http://127.0.0.1:8000 --period 3 --kill-relay 20
```

### Bước 4: Biên dịch & Nạp Firmware cho Phần cứng Thật (1 ESP32-C6 + 5 PCB ESP32-H2)
1. Sửa SSID/Password Wi-Fi và IP máy chủ FastAPI trong `firmware/gateway/main/Kconfig.projbuild` (hoặc qua `menuconfig`).
2. Biên dịch và nạp lần lượt bằng `firmware\build_all.bat`:
```bat
cd firmware
build_all.bat gateway flash COM6
build_all.bat relay1  flash COM7
build_all.bat relay2  flash COM8
build_all.bat leaf3   flash COM9
build_all.bat leaf4   flash COM10
build_all.bat leaf5   flash COM11
```
3. Để chứng minh truyền **≥ 2 hop** ngay trên bàn thí nghiệm: bật `Gateway` + `Relay 1` + `Relay 2` trước → trên Dashboard vào tab **Quản trị → Permit Join** → chọn **`Chỉ mở trên Relay Node #1`** → bật nguồn `Leaf 3, 4, 5` (giữ nút `BOOT` 3 giây nếu Leaf từng ghép mạng cũ). Sơ đồ **Topology** sẽ hiển thị rõ cây đa chặng `Gateway → Relay 1 → Leaf 3/4/5 (2 hops)`.

### Cập nhật firmware OTA
1. Build node: `idf.py build` → `build/wsn_zigbee_node.bin`.
2. Upload: `POST /api/v1/firmware?version=<ver>&filename=node.bin` (admin, raw body).
3. Tạo job: `POST /api/v1/ota/jobs {"node_id":4,"image_id":1}` (admin) hoặc trên dashboard (tab Admin).
4. Theo dõi: `GET /api/v1/ota/jobs`, log gateway `gw_ota`, log node `node_ota`.
5. Huỷ: `POST /api/v1/ota/jobs/{id}/abort`.

Chi tiết giao thức/partition/rollback: `docs/api_contract.md` mục OTA và `docs/test_plan_T1_T8.md` mục OT.
