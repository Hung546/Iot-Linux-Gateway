# ĐỒ ÁN 1 (CE201) – NHÓM N06
## Mạng Node Thu Thập Dữ Liệu Môi Trường Trên Nền Tảng Nhúng Linux i.MX6 (MYIR) Truyền Về Nền Tảng IoT

- **Giảng viên hướng dẫn**: ThS. Nguyễn Duy Xuân Bách
- **Thành viên thực hiện**:
  - **Mai Thế Hùng** (`24520598`, Trưởng nhóm) – *Gateway Linux nhúng trên board MYIR MYS-6ULX-IND*
  - **Phan Xuân Hoàng** (`24520566`) – *Firmware 2 node ESP32 & tích hợp cảm biến*
- **Kho mã nguồn chính thức**:
  - **Linux Gateway (Repository hiện tại)**: `https://github.com/Hung546/Iot-Linux-Gateway.git`
  - **ESP32 Sensor Nodes**: `https://github.com/PhanHoang2911/-Iot-ESP32-Sensor-Node.git`
- **Phần cứng Gateway**: **MYIR MYS-6ULX-IND** (NXP i.MX 6ULL ARM Cortex-A7, Embedded Linux 4.1.15 `armv7l`)
- **Phần cứng Node**: ≥ 2 node **ESP32** (`esp32_01`, `esp32_02`)

---

## 1. Kiến Trúc Tổng Thể Hệ Thống

```text
[ESP32 Nodes: esp32_01, esp32_02]
        │  Wi-Fi / MQTT QoS 1 Publish (topic: UIT_N06/IoT/Linux/ESP/Gateway)
        ▼
[EMQX Public Broker: broker.emqx.io:1883]
        │  MQTT QoS 1 Subscribe (Clean Session = 0, poll 2s + PINGREQ 25s)
        ▼
[MYIR i.MX6 Gateway: gateway_c/UIT_N06_Gateway]
  ├─ Đồng bộ thời gian chuẩn UTC qua SNTP (UDP port 123)
  ├─ Phân giải DNS Type A qua UDP port 53 (cache 300s + fallback IP)
  ├─ Kiểm tra JSON (cJSON), chống trùng lặp theo message_id (cache 1000 SENT)
  ├─ Lưu đệm bền vững atomic (.tmp -> rename) vào gateway_records.dat (10.800 bản tin)
  ├─ Luồng Store-and-Forward theo lô MQTT QoS 1 gắn {"ts": <epoch_ms>, "values": {...}}
  ├─ HTTP API giám sát & điều khiển (port 8080) + tự ghi log CSV mỗi 60s
  └─ Dịch vụ tự khởi chạy & tự phục hồi SysVinit (/etc/init.d/uit_n06_gateway)
        │  MQTT 3.1.1 QoS 1 Publish (topic: v1/devices/me/telemetry)
        ▼
[ThingsBoard Cloud: thingsboard.cloud:1883 (Device: iMX6_Gateway)]
```

> **Ghi chú minh bạch về cảm biến (tính đến Mốc M4 – 14/12/2026):** `esp32_01` đọc **dữ liệu thật** từ cảm biến **SHT30** (`temperature_c`, `humidity_pct`), còn **PM2.5** (`esp32_01`) và **CO₂** (`esp32_02`) được sinh giá trị mô phỏng trong firmware do nhóm chưa hoàn thiện đủ linh kiện mạch chuyển mức (điện trở/diode) cho PMS5003 và cảm biến CO₂. Toàn bộ đường truyền từ 2 mạch ESP32 thật → EMQX → Gateway Linux MYIR → ThingsBoard Cloud và cơ chế Store-and-Forward đều chạy thực nghiệm trên phần cứng thật.

---

## 2. Cấu Trúc Thư Mục

```text
DO_AN_1/
├── gateway_c/                      # [Chính] Gateway C thuần biên dịch tĩnh (-static) cho i.MX6
│   ├── gateway_server.c            # Mã nguồn chính (MQTT Sub/Pub QoS 1, DNS, SNTP, SNF, HTTP API)
│   ├── gateway_config.json         # Cấu hình broker, token ThingsBoard, fallback IP & chu kỳ SNF
│   ├── gateway_service.sh          # Script SysVinit watchdog (tự khởi chạy & tự restart sau 3s)
│   ├── Makefile                    # Build native/ARM, deploy scp -O & chạy trên mys6ul14x14.local
│   ├── cJSON.c / cJSON.h           # Thư viện phân tích/tạo JSON nhúng
│   └── UIT_N06_Gateway             # Binary ARMv7l (-static) đã biên dịch sẵn cho board MYIR
├── scripts/                        # Công cụ kiểm thử, theo dõi M4 và tạo báo cáo
│   ├── m4_monitor.py               # Theo dõi API /api/v1/health & tự động hóa bài test ngắt mạng 30p
│   ├── build_m4_thesis_docx.py     # Sinh báo cáo .docx chuẩn khóa luận (trắng-đen, Arial, mục lục bấm được)
│   ├── simulate_nodes.py           # Giả lập node ESP32 gửi MQTT khi test trên Ubuntu
│   └── run_gateway.sh / run_demo_m2.sh / deploy_board.sh
├── logs/                           # Dữ liệu log thực nghiệm M4 (CSV)
│   ├── m4_outage_30m.csv           # 148 mẫu ghi nhận thử nghiệm ngắt mạng 30 phút (13/12/2026)
│   └── m4_14dec_board.csv          # 512 mẫu tự ghi mỗi 60s trên board trong phiên chạy 8h31m (14/12/2026)
├── docs/                           # Tài liệu kỹ thuật, mẫu trang bìa LaTeX và tài liệu hướng dẫn
│   ├── bia_m4.tex                  # Trang bìa LaTeX cho báo cáo M4
│   ├── ARCHITECTURE.md
│   └── DEPLOY_MYS6ULX.md
├── gateway/                        # Prototype Gateway Python + SQLite WAL từ Mốc M2
├── systemd/                        # Unit tham khảo cho hệ thống dùng systemd
├── tests/                          # Bộ kiểm thử đơn vị cho prototype Python M2
└── README.md
```

---

## 3. Biên Dịch, Triển Khai & Vận Hành Trên Board MYIR

### 3.1. Cross-compile và nạp lên board (`mys6ul14x14.local`)
Trên máy tính Ubuntu đã cài `gcc-arm-linux-gnueabihf`:

```bash
cd gateway_c
make arm          # Biên dịch tĩnh (-static) -> gateway_c/UIT_N06_Gateway
make deploy       # Dừng service trên board và chép binary + config qua scp -O
make run-board    # Chạy nền trực tiếp trên board (hoặc dùng SysVinit service bên dưới)
```

Mặc định `BOARD_IP ?= mys6ul14x14.local` (có thể ghi đè `BOARD_IP=192.168.x.x make deploy`).

### 3.2. Tự khởi động và tự phục hồi qua SysVinit trên board
Board MYIR BSP chạy **SysVinit** (không dùng `systemd`). Dịch vụ được cài đặt bằng `gateway_c/gateway_service.sh` tại `/etc/init.d/uit_n06_gateway` (liên kết `S98` trong `rc2.d`–`rc5.d` và `K02` trong `rc0.d`, `rc1.d`, `rc6.d`):

```bash
# Kiểm tra hoặc điều khiển trực tiếp qua SSH trên board:
ssh root@mys6ul14x14.local "/etc/init.d/uit_n06_gateway status"
ssh root@mys6ul14x14.local "/etc/init.d/uit_n06_gateway restart"
```

### 3.3. Tắt board an toàn
Để dịch vụ kịp lưu `gateway_records.dat` và `sync` bộ nhớ Flash trước khi rút nguồn:

```bash
ssh root@mys6ul14x14.local "sync && (sleep 1; poweroff) >/dev/null 2>&1 & exit"
```

---

## 4. API Giám Sát & Cấu Hình Động (Port `8080`)

- **Kiểm tra sức khỏe tổng thể, tỉ lệ giao nhận, độ trễ & nhiệt độ SoC:**
  ```bash
  curl -s http://mys6ul14x14.local:8080/api/v1/health
  ```
- **Tải tệp CSV log tự ghi mỗi 60 giây trên board (`/home/root/m4_24h_board.csv`):**
  ```bash
  curl -s http://mys6ul14x14.local:8080/api/v1/m4/csv -o m4_board.csv
  ```
- **Thay đổi chu kỳ Store-and-Forward trên Gateway không cần nạp lại code:**
  ```bash
  curl -s -X POST http://mys6ul14x14.local:8080/api/v1/control/config \
    -H "Content-Type: application/json" -d '{"snf_interval_sec": 10}'
  ```
- **Giả lập ngắt/mở kết nối Cloud phục vụ đo Store-and-Forward:**
  ```bash
  curl -s -X POST http://mys6ul14x14.local:8080/api/v1/control/cloud \
    -H "Content-Type: application/json" -d '{"online": false}'
  ```
- **Đặt lại bộ đếm thống kê phiên đo mới:**
  ```bash
  curl -s -X POST http://mys6ul14x14.local:8080/api/v1/control/reset_stats
  ```
- **Đổi chu kỳ đọc/gửi động trên cả 2 Node ESP32 (MQTT + NVS):** publish JSON `{"interval_sec": 10}` vào topic `UIT_N06/IoT/Linux/ESP/Config` trên `broker.emqx.io:1883`.

---

## 5. Kết Quả Thực Nghiệm Định Lượng Mốc M4 (13 – 14/12/2026)

| Bài kiểm thử | Kết quả đo thực tế | Đánh giá |
| :--- | :--- | :---: |
| **Đổi chu kỳ cấu hình động (`5s → 10s → 5s`)** | Cả Gateway (`POST /api/v1/control/config`) và 2 ESP32 (`MQTT Config + NVS`) áp dụng ngay không cần biên dịch/nạp lại firmware. | **Đạt** |
| **Ngắt mạng Cloud 30 phút (`1800s`)** | Đệm tối đa **736 bản tin** vào `gateway_records.dat`; khi khôi phục tự xả hết toàn bộ + 88 tin mới về `pending = 0` trong **3 phút 40 giây**, **`1.677/1.677 = 100%`**, biểu đồ ThingsBoard điền đầy theo mốc `ts` gốc ([logs/m4_outage_30m.csv](logs/m4_outage_30m.csv)). | **Đạt (0% mất mát)** |
| **Độ trễ End-to-End & Gateway (đợt 14/12)** | Trên `11.884` mẫu: **E2E** Avg `3.717 ms` (Min `259 ms`); **Gateway → Cloud** Avg `3.023 ms` (Min `243 ms`). | **Đạt** |
| **Vận hành dài hạn độc lập qua router (14/12)** | Chạy liên tục **8 giờ 31 phút** (`30.651s`, 512 mẫu trong [logs/m4_14dec_board.csv](logs/m4_14dec_board.csv)): `11.968` bản tin, `0` crash, `emqx_reconnects = 0`, **Gateway→TB `100%`**, **E2E `99,44%`** (`esp32_01`: `99,75%`, `esp32_02`: `99,12%`), SoC `43,76–47,01°C` (đang tiếp tục duy trì đủ mốc 24h cho M5). | **Đạt ≥ 99%** |

---

## 6. Trạng Thái Tiến Độ Đồ Án (Cập nhật 14/12/2026)

- [x] **M0/M1 (18/10/2026):** Thống nhất định dạng bản tin JSON (`schema_version = 1`), xử lý lỗi cảm biến, hoàn thành báo cáo khảo sát giải pháp.
- [x] **M2 (09/11/2026):** Hoàn thiện prototype Gateway Python (`gateway/`), SQLite WAL, 12 unit/integration tests và demo Store-and-Forward.
- [x] **M3 (30/11/2026):** Viết lại Gateway bằng C thuần (`gateway_c/gateway_server.c`), biên dịch tĩnh cho ARM i.MX6 và chạy thông luồng End-to-End trên phần cứng thật.
- [x] **M4 (14/12/2026):** Khắc phục toàn bộ lỗi tồn đọng M3 (`poll()` keepalive, UDP DNS, batch QoS 1 gắn `ts`, SNTP UTC sync, atomic storage, SysVinit watchdog, tự ghi CSV), hoàn thành kiểm chứng đổi chu kỳ động, ngắt mạng 30 phút (`100%`), đo độ trễ và chạy dài hạn đạt `≥ 99%`, hoàn thiện báo cáo M4.
- [ ] **M5 (Hạn 28/12/2026):** Chốt log phiên chạy trọn **24 giờ liên tục**, hoàn thiện phần cứng mạch chuyển mức cho PMS5003/CO₂ (nếu kịp tiến độ linh kiện), dọn dẹp mã nguồn, hoàn thiện tài liệu hướng dẫn, video demo và báo cáo tổng kết cuối kỳ.
