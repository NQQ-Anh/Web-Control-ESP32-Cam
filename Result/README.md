# Firmware ESP32-CAM AI-Thinker (v3.0.0)

Firmware hoàn toàn tích hợp sẵn nhận diện khuôn mặt & lòng bàn tay theo kiến trúc **vector đặc trưng (không cần Edge Impulse, không cần model 4-block cũ, server 512 MB RAM không chạy AI)**.

## 1. Yêu cầu biên dịch (Arduino IDE)
- **Board:** `AI Thinker ESP32-CAM` (**esp32 core `2.0.14`**)
- **PSRAM:** `Enabled`
- **Partition Scheme:** `Huge APP (3MB No OTA/1MB SPIFFS)` (hỗ trợ `LittleFS` và model `esp-dl`)
- **Thư viện cần cài:** `ArduinoJson` (6.x hoặc 7.x) — **không còn phụ thuộc Edge Impulse**.

## 2. Cơ sở dữ liệu Supabase
Chạy các migration SQL theo thứ tự trên Supabase SQL Editor:
1. `back-end/supabase/migrations/202611040001_audit_logs.sql` (nếu chưa chạy)
2. `back-end/supabase/migrations/202611040002_safety_rpcs.sql`
3. `back-end/supabase/migrations/202611160001_door_state_and_lock_command.sql`
4. **`back-end/supabase/migrations/202612040001_biometrics_and_lockdown.sql`** (mới)

## 3. Tính năng chính trên ESP32-CAM
- **Lưu trữ tối đa 5 người trên `LittleFS` (`/bio_slots.bin`):**
  - `Slot 0`: Chủ nhà (`owner`)
  - `Slot 1..4`: Người nhà (`member`)
  - Mỗi slot lưu tối đa **5 mẫu vector khuôn mặt** (`NGUONG_KHUON_MAT = 0.85f` trong `config.h`) + **5 mẫu vector lòng bàn tay** (`NGUONG_BAN_TAY = 0.80f` trong `config.h`).
- **Tích hợp sẵn trong Firmware (`biometric_engine.cpp`):**
  - Khuôn mặt: Detector 2 tầng `HumanFaceDetectMSR01` + `HumanFaceDetectMNP01` của `arduino-esp32 2.0.14` + `FaceRecognition112V1S8` (tự động fallback sang bộ căn chỉnh mắt + Gabor 160-d nếu build không xuất embedding thô).
  - Lòng bàn tay: Gabor Competitive Code 6 hướng + chuẩn hóa ánh sáng cục bộ 160 chiều.
- **Live Stream trên Web:** Truyền QVGA MJPEG ~5.5 FPS dùng chung 1 kết nối TLS (`s_tlsClient`) khi có người xem trên Web.
- **Khóa Web & Failsafe 5 phút mất Wi-Fi:**
  - Lệnh `Khóa cửa & Tắt sinh trắc` từ Web sẽ khóa GPIO 13 và vô hiệu hóa nhận diện mặt/tay (`bio_lock` lưu trong NVS).
  - Khi mất Wi-Fi liên tục **5 phút (`OFFLINE_LOCKDOWN_FAILSAFE_MS = 300000 ms`)** hoặc nhập lệnh Serial `u`, sinh trắc học được tự động kích hoạt lại cục bộ; ngay khi kết nối lại Wi-Fi sẽ đồng bộ và khôi phục trạng thái khóa từ Web.

## 4. Bảng lệnh Serial Monitor (`115200 baud`)
| Lệnh | Tác dụng |
|---|---|
| `enroll <0..4> <face\|palm> [Tên]` | Đăng ký mẫu mặt/tay offline ngay tại ESP32-CAM (tự đánh dấu đồng bộ 2 chiều khi có Wi-Fi) |
| `del <0..4>` | Xóa 1 slot khỏi `LittleFS` |
| `v` hoặc `list` | Xem danh sách 5 slot hiện tại |
| `u` hoặc `unlock` | Mở cửa 5s và bật tạm sinh trắc học khi mất Wi-Fi |
| `s` | Ép đồng bộ 2 chiều ngay với Backend |
| `f` / `p` | Test nhận diện khuôn mặt / lòng bàn tay 1 lần |
| `a` / `t` / `r` | Bật-tắt tự quét / chế độ thử / đặt lại nền tĩnh |
| `i` | Xem trạng thái Wi-Fi, Failsafe 5 phút, Heap/PSRAM và 5 slot |
| `l` / `x` / `h` | Xem nhật ký / Xóa nhật ký / Hiện hướng dẫn |
