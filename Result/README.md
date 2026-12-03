# Firmware Khóa Cửa Thông Minh ESP32-CAM (`Result`)

Dự án tích hợp hoàn chỉnh **F2 (Nhận diện khuôn mặt - Edge Impulse)** + **F1 (Nhận diện lòng bàn tay - PalmAlgorithm)** + **Kết nối Backend/Web Control** để nạp trực tiếp vào **AI-Thinker ESP32-CAM** qua Arduino IDE.

---

## 1. Cấu trúc thư mục `Result/`

- `Result.ino`: Chương trình chính (tự động quét nhận diện, chạy song song `networkTask` trên Core 0 và AI trên Core 1 để lệnh Web không bị trễ khi đang quét lòng bàn tay).
- `config.h`: Toàn bộ cấu hình Wi-Fi, API Backend, `DEVICE_ID`, `DEVICE_CREDENTIAL`, `ROOT_CA_CERT`, ngưỡng nhận diện, chân GPIO và **placeholder UUID người dùng**.
- `app_types.h`: Định nghĩa kiểu dữ liệu dùng chung cho sketch Arduino.
- `PalmAlgorithm.h`, `model_spec.h`, `model_runtime.h`, `model_runtime.cpp`, `deflate_inflate.h`, `generated_model.h`: Thư viện nhận diện lòng bàn tay `F1` được đóng gói sẵn và nén trọng số (giải nén vào PSRAM khi suy luận) để vừa gọn trong phân vùng `Huge APP (3MB No OTA/1MB SPIFFS)`.

---

## 2. Sơ đồ nối dây (3 chân điều khiển)

| Chức năng | Chân ESP32-CAM | Mức logic (`config.h`) |
|---|---|---|
| Điều khiển khóa (`PIN_KHOA`) | **GPIO 13** | `HIGH` = Mở khóa, `LOW` = Đóng khóa |
| Đèn LED xanh (`PIN_LED_XANH`) | **GPIO 15** | `HIGH` = Sáng |
| Đèn LED đỏ (`PIN_LED_DO`) | **GPIO 14** | `HIGH` = Sáng |

> **Lưu ý phần cứng:** GPIO 13, 14, 15 dùng chung chân khe thẻ nhớ microSD trên board AI-Thinker ESP32-CAM, vì vậy **không cắm thẻ nhớ microSD** khi sử dụng. GPIO 15 đồng thời là chân strapping (`MTDO`), cần đảm bảo mạch LED xanh không kéo sai trạng thái bất thường lúc cấp nguồn.

### Ý nghĩa trạng thái LED

| Trạng thái | LED Xanh (GPIO 15) | LED Đỏ (GPIO 14) |
|---|---|---|
| Đang chờ quét tự động | Tắt | Tắt |
| Đang nhận diện (khuôn mặt / lòng bàn tay) | Nhấp nháy nhanh | Tắt |
| Đã mở khóa (5 giây sinh trắc / 5 giây lệnh Web theo `config.h`) | Sáng liên tục | Tắt |
| Từ chối / Sai nhận diện (1.5 giây) | Tắt | Sáng liên tục |
| Tạm khóa 60 giây (sau 5 lần sai liên tiếp) | Tắt | Nhấp nháy (0.5s) |

---

## 3. Các nâng cấp hiệu năng, bộ nhớ và nhận diện

1. **Tăng tốc xử lý mô hình `F1` (`model_runtime.cpp`):**
   - Bật tối ưu hóa `-O3` (`#pragma GCC optimize("O3")`) riêng cho phần tính toán mô hình (giữ bộ giải nén `deflate_inflate.h` ở `-Os` để tiết kiệm Flash).
   - Loại bỏ hiện tượng thrashing PSRAM trong `convolution()` bằng bộ đệm dải zero-padded (`8` hàng) và bộ tích lũy `4` kênh đầu ra nằm hoàn toàn trong Internal SRAM/FPU, đồng thời đổi trọng số `int8 -> float` 1 lần mỗi kênh đầu vào thay vì lặp lại trên từng pixel.
   - Đẩy `streamedGabor()` (trọng số `g_gabor_bank` + đệm biên `78x78` + `TILE_X=16`) chạy song song 2 nhân (`Core 0` + `Core 1`) hoàn toàn trong Internal DRAM (tránh rủi ro cache PSRAM không đồng bộ giữa 2 nhân trên ESP32 cổ điển).
   - Tái sử dụng **1 vùng nhớ PSRAM duy nhất** (`weightScratch`, ~576 KB) cho toàn bộ các tầng giải nén của `F1`, triệt tiêu 9 lần `malloc`/`free` gây phân mảnh PSRAM.
2. **Tối ưu bộ nhớ, mạng TLS & phản hồi tức thì (`Result.ino`):**
   - Lưu bộ nhớ đệm quyền truy cập & trạng thái `completed` từ `/device/sync` (`cachedAccessList`) để quyết định mở khóa GPIO 13 hoặc từ chối **ngay lập tức** (`< 10 ms`) sau khi nhận diện, đồng thời đẩy log `allowed`/`denied` vào hàng đợi nền `accessEventQueue` để đồng bộ lên Backend mà không chặn cửa (tự động khóa và ép đồng bộ lại nếu Backend báo quyền vừa bị thu hồi).
   - Tái sử dụng kết nối TLS (`http.setReuse(true)` qua `s_tlsClient`), tắt tiết kiệm năng lượng RF (`WiFi.setSleep(false)`) và giảm timeout socket xuống `20s`, tránh bắt tay lại TLS hay trễ beacon DTIM ở mỗi request.
   - Nhận lệnh Web qua **HTTP Long-Polling** (`/device/commands/pending?wait_ms=2500`) với fallback tự động xuống `350 ms` cho Backend cũ; kích hoạt chốt GPIO 13 trước khi ghi Flash NVS và bỏ heartbeat trùng lặp khi thực thi `unlock`/`lock`.
   - Di chuyển bộ đệm `palmRoi` (`4 KB`) từ `.bss` (Internal SRAM) sang PSRAM, đồng thời cấp phát trước dung lượng chuỗi trong `apiRequest()` để giảm phân mảnh heap và giữ biên an toàn `80 KB` Internal SRAM cho `WiFiClientSecure`/TLS.
   - Nâng độ ưu tiên `networkTask` trên Core 0 lên `2` (cao hơn worker AI mức `1`) để lệnh mở/khóa Web, heartbeat và đồng bộ quyền không bị chậm trễ khi đang suy luận.
   - Lệnh `i` trên Serial Monitor hiển thị thêm `Cache`, `InternalFree`, `MinHeap` và `LastF1`.
3. **Nâng cao tốc độ luồng & độ chính xác nhận diện (`Result.ino`):**
   - Xả 1 khung DMA cũ (`flushOld = true`) và tự chờ thêm `120 ms` nếu đối tượng vẫn đang chuyển động (`frameMad >= 6`) trước khi chạy `F1` **1 lượt duy nhất** (loại bỏ bước chạy lặp `F1` 2 lần gây chậm gấp đôi).
   - Tách rõ khuôn mặt và bàn tay: khi `F2` đã nhận diện `nguoi_la` hoặc dấu hiệu `chu_nha` (`>= 0.55`), hệ thống xác nhận nhanh bằng `F2` và từ chối/mở ngay, không chạy nhầm `F1` qua 4 block.
   - Chặn khung quá tối (`roiMean < 18`) hoặc cháy sáng (`roiMean > 245`) trước khi chạy `F1` và tính lỗi.
   - Sửa lỗi nhánh cảnh tĩnh hấp thụ nhầm bàn tay/khuôn mặt đứng yên vào ảnh nền (`refGray`), đồng thời bỏ qua kiểm tra sai phân khung đầu tiên sau khi reset `hasPrevGray`.
   - Thoát sớm vòng xác nhận khuôn mặt `chu_nha` khi cửa sổ trượt không còn khả năng đạt `CAN_DAT_MAT`.

---

## 4. Cấu hình trước khi nạp code (`config.h`)

Mở file `config.h` (tab thứ 2 trong Arduino IDE) và điền **UUID người dùng** từ trang Web quản trị (mục **Người dùng** -> chi tiết người dùng / bảng `access_users` trên Supabase):

```cpp
static const char FACE_OWNER_USER_ID[] = "PASTE_UUID_CHU_NHA_KHUON_MAT";

static const char *const PALM_USER_IDS[4] = {
  "PASTE_UUID_PERSON_01", // person_01
  "PASTE_UUID_PERSON_02", // person_02
  "PASTE_UUID_PERSON_03", // person_03
  "PASTE_UUID_PERSON_04"  // person_04
};
```

- Vị trí nào chưa dùng thì giữ nguyên `"PASTE_..."`.
- Trên Web quản trị, hãy tạo **Quyền truy cập** (`is_allowed = true`) và yêu cầu **Enrollment** (`pending`) cho các UUID tương ứng với thiết bị này. Khi ESP32-CAM kết nối và chạy `/device/sync` (hoặc bạn bấm **Đồng bộ quyền** trên Web), firmware sẽ tự xác nhận các enrollment khớp UUID sang trạng thái `completed`.
- Ngưỡng lòng bàn tay hiện đặt tại `NGUONG_BAN_TAY = 0.2f` trong `config.h`.
- Khi mất Wi-Fi / Backend không phản hồi, firmware cho phép mở cục bộ 5 giây (`ALLOW_OFFLINE_LOCAL_UNLOCK = true`).
- Các sự kiện bị từ chối (`nguoi_la` / `unknown_palm`) sẽ được gửi lên nhật ký Web (`REPORT_DENIED_EVENTS = true`).

---

## 5. Hướng dẫn nạp qua Arduino IDE

1. Mở trực tiếp file `Result/Result.ino` bằng Arduino IDE.
2. Đảm bảo đã cài thư viện:
   - **ArduinoJson** (6.x hoặc 7.x) qua Library Manager.
   - Thư viện Edge Impulse khuôn mặt của bạn (`KhoaCua_inferencing` — nếu tên khác, sửa dòng `#include <KhoaCua_inferencing.h>` ở đầu `Result.ino`).
3. Chọn cấu hình trong menu **Tools**:
   - **Board**: `AI Thinker ESP32-CAM`
   - **PSRAM**: `Enabled`
   - **Partition Scheme**: `Huge APP (3MB No OTA/1MB SPIFFS)`
   - **Upload Speed**: `115200` (hoặc `460800`)
4. **Lưu ý nếu gặp lỗi vượt dung lượng Flash (`Sketch too big`):**
   - Do mô hình lòng bàn tay (`generated_model.h`) đã được nén xuống ~1.60 MB Flash để ghép chung với Edge Impulse + Wi-Fi/TLS trong phân vùng `Huge APP` (~3.14 MB).
   - Nếu chỉnh sửa thêm mô hình lớn hơn, có thể chuyển Board sang `ESP32 Dev Module` (hoặc `ESP32 Wrover Module` có **PSRAM Enabled**, **Flash Size: 4MB**, **Partition Scheme: Custom**) để tăng `app0`, hoặc giảm kích thước ảnh/mô hình Edge Impulse khi export.

---

## 6. Điều khiển & Kiểm tra qua Serial Monitor (`115200` baud)

Gửi 1 ký tự qua Serial Monitor để kiểm tra nhanh:
- `a` : Bật/tắt chế độ tự động quét (khi tạm tắt vẫn điều khiển qua Web và test bằng `s`/`f`).
- `r` : Lấy lại mẫu nền tĩnh mới (khi dời góc đặt camera).
- `i` : Xem trạng thái Wi-Fi, NTP, Token, GPIO 13 (`locked`/`unlocked`), bộ nhớ Heap/InternalFree/MinHeap/PSRAM, thời gian suy luận F1 gần nhất (`LastF1`) và trạng thái UUID.
- `t` : Bật/tắt chế độ **THỬ** (in điểm khuôn mặt F2 + lòng bàn tay F1 liên tục, không mở khóa và không gửi log lên Web — dùng để cân chỉnh ngưỡng).
- `s` : Chụp 1 khung và test riêng nhận diện lòng bàn tay `F1`.
- `f` : Chụp 1 khung và test riêng nhận diện khuôn mặt `F2`.
- `l` : In 50 dòng nhật ký gần nhất lưu trong NVS.
- `x` : Xóa nhật ký NVS.
