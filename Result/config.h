#pragma once
#include <Arduino.h>

// =============================================================================
// 1. CAU HINH WI-FI & BACKEND (GIU NGUYEN TU Firmware.ino)
// =============================================================================
static const char WIFI_SSID[] = "Canopy Studyspace T1_5G";
static const char WIFI_PASSWORD[] = "maidennhe";

// Co /api o cuoi, vi du: https://api.example.com/api
static const char API_BASE_URL[] = "https://web-control-esp32-cam.onrender.com/api";
static const char DEVICE_ID[] = "9cb7ac34-adfd-4785-ae43-023e321d2dcb";
static const char DEVICE_CREDENTIAL[] = "T6iY_T_zQMbD-0_K0Rq4B-Mz-O65MkZLBtvhOi2CvmU";
static const char FIRMWARE_VERSION[] = "3.0.0";

// Chung chi Root CA (PEM) xac thuc server HTTPS
static const char ROOT_CA_CERT[] PROGMEM = R"PEM(
-----BEGIN CERTIFICATE-----
MIIDdTCCAl2gAwIBAgILBAAAAAABFUtaw5QwDQYJKoZIhvcNAQEFBQAwVzELMAkG
A1UEBhMCQkUxGTAXBgNVBAoTEEdsb2JhbFNpZ24gbnYtc2ExEDAOBgNVBAsTB1Jv
b3QgQ0ExGzAZBgNVBAMTEkdsb2JhbFNpZ24gUm9vdCBDQTAeFw05ODA5MDExMjAw
MDBaFw0yODAxMjgxMjAwMDBaMFcxCzAJBgNVBAYTAkJFMRkwFwYDVQQKExBHbG9i
YWxTaWduIG52LXNhMRAwDgYDVQQLEwdSb290IENBMRswGQYDVQQDExJHbG9iYWxT
aWduIFJvb3QgQ0EwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDaDuaZ
jc6j40+Kfvvxi4Mla+pIH/EqsLmVEQS98GPR4mdmzxzdzxtIK+6NiY6arymAZavp
xy0Sy6scTHAHoT0KMM0VjU/43dSMUBUc71DuxC73/OlS8pF94G3VNTCOXkNz8kHp
1Wrjsok6Vjk4bwY8iGlbKk3Fp1S4bInMm/k8yuX9ifUSPJJ4ltbcdG6TRGHRjcdG
snUOhugZitVtbNV4FpWi6cgKOOvyJBNPc1STE4U6G7weNLWLBYy5d4ux2x8gkasJ
U26Qzns3dLlwR5EiUWMWea6xrkEmCMgZK9FGqkjWZCrXgzT/LCrBbBlDSgeF59N8
9iFo7+ryUp9/k5DPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNVHRMBAf8E
BTADAQH/MB0GA1UdDgQWBBRge2YaRQ2XyolQL30EzTSo//z9SzANBgkqhkiG9w0B
AQUFAAOCAQEA1nPnfE920I2/7LqivjTFKDK1fPxsnCwrvQmeU79rXqoRSLblCKOz
yj1hTdNGCbM+w6DjY1Ub8rrvrTnhQ7k4o+YviiY776BQVvnGCv04zcQLcFGUl5gE
38NflNUVyRRBnMRddWQVDf9VMOyGj/8N7yy5Y0b2qvzfvGn9LhJIZJrglfCm7ymP
AbEVtQwdpf5pLGkkeB6zpxxxYu7KyJesF12KwvhHhm4qxFYxldBniYUr+WymXUad
DKqC5JlR3XC321Y9YeRq4VzW9v493kHMB65jUr9TU/Qr6cf9tveCX4XSQRjbgbME
HMUfpIBvFSDJ3gyICh3WZlXi/EjJKSZp4A==
-----END CERTIFICATE-----
)PEM";

// =============================================================================
// 2. CHINH SACH SINH TRAC HOC & DUNG LUONG LUU TRU TREN ESP32-CAM
// =============================================================================
// Toi da 5 nguoi tren ESP32-CAM: Slot 0 = Chu nha, Slot 1..4 = Nguoi nha.
// Du lieu vector duoc luu o LittleFS (/bio_slots.bin) va dong bo 2 chieu voi Web.
static constexpr int MAX_BIO_SLOTS            = 5;
static constexpr int MAX_SAMPLES_PER_MODALITY = 5;

// Nguong mo cua theo dung yeu cau cau hinh:
static constexpr float NGUONG_KHUON_MAT = 0.85f;
static constexpr float NGUONG_BAN_TAY   = 0.80f;

// Tich hop model esp-dl co san trong arduino-esp32 2.0.14 (1 = bat neu SDK co san)
#define USE_ESP_DL_FACE_S8 1

// Khi mat Wi-Fi / khong ket noi duoc Backend:
// true = cho phep mo cua cuc bo (5s) neu sinh trac hoc hop le.
static constexpr bool ALLOW_OFFLINE_LOCAL_UNLOCK = true;

// Failsafe khi Web da gui khoa (vo hieu hoa sinh trac hoc) nhung bi mat Wi-Fi:
// Dem thoi gian mat Wi-Fi lien tuc, du 5 phut (300.000 ms) se tu bat lai sinh trac hoc
// (hoac mo bang lenh Serial). Khi ket noi lai duoc Wi-Fi se tiep tuc vo hieu hoa neu Web van khoa.
static constexpr uint32_t OFFLINE_LOCKDOWN_FAILSAFE_MS = 300000UL;

// Gui su kien denied (nguoi la / ban tay khong khop) len nhat ky Web
static constexpr bool REPORT_DENIED_EVENTS = true;

// =============================================================================
// 3. CHAN KET NOI PHAN CUNG (ESP32-CAM AI-THINKER)
// =============================================================================
// Luu y: GPIO 13, 14, 15 dung chung bus the nho microSD -> KHONG cam the SD.
#define PIN_KHOA      13
#define PIN_LED_XANH  15
#define PIN_LED_DO    14
#define PIN_FLASH      4   // Den flash onboard (0 = tat)

static constexpr uint8_t DOOR_UNLOCK_LEVEL = HIGH;   // LOW = mo khoa
static constexpr uint8_t DOOR_LOCK_LEVEL   = LOW;  // HIGH = dong khoa
static constexpr uint8_t LED_ON_LEVEL      = HIGH;
static constexpr uint8_t LED_OFF_LEVEL     = LOW;
static constexpr uint8_t FLASH_DUTY        = 0;     // 0 = tat, 10..40 = sang nhe

// Chan camera AI-Thinker OV2640
#define PWDN_GPIO_NUM  32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM   0
#define SIOD_GPIO_NUM  26
#define SIOC_GPIO_NUM  27
#define Y9_GPIO_NUM    35
#define Y8_GPIO_NUM    34
#define Y7_GPIO_NUM    39
#define Y6_GPIO_NUM    36
#define Y5_GPIO_NUM    21
#define Y4_GPIO_NUM    19
#define Y3_GPIO_NUM    18
#define Y2_GPIO_NUM     5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM  23
#define PCLK_GPIO_NUM  22

// =============================================================================
// 4. THAM SO QUET TU DONG, STREAMING & THOI GIAN HOAT DONG
// =============================================================================
static constexpr int  NGUONG_CHUYEN_DONG_ROI   = 18;    // Chenh lech vung trung tam so voi nen tinh
static constexpr int  NGUONG_CHUYEN_DONG_KHUNG = 5;     // Chenh lech giua 2 khung lien tiep
static constexpr int  NGUONG_MAU_DA_ROI        = 14;    // % toi thieu diem anh mau da (YCbCr) trong ROI tay
static constexpr bool AUTO_SCAN_DEFAULT        = true;  // true = tu dong quet; go 'a' qua Serial de bat/tat

// --- Thoi gian khoa/mo, streaming & bao loi ---
static constexpr uint32_t THOI_GIAN_MO_SINH_TRAC_MS = 5000;   // Mo 5s khi nhan dien mat/tay
static constexpr uint32_t THOI_GIAN_MO_TU_XA_MS     = 5000;   // Tu dong khoa lai sau 5s khi Web mo khoa (van giu bat sinh trac)
static constexpr uint32_t THOI_GIAN_BAO_LOI_MS      = 1500;   // Den do bao loi 1.5s
static constexpr uint32_t THOI_GIAN_TAM_KHOA_MS     = 60000;  // Tam khoa 60s neu sai lien tiep
static constexpr int      SO_LAN_SAI_TOI_DA         = 5;
static constexpr uint32_t SCAN_IDLE_DELAY_MS        = 220;    // Chu ky kiem tra khi ranh (ms)
static constexpr uint32_t POST_UNLOCK_SETTLE_MS     = 1500;   // Cho on dinh khung hinh sau khi cua khoa lai
static constexpr uint32_t STREAM_FRAME_INTERVAL_MS  = 20;     // Tu dieu toc FPS cao khi Web dang xem truc tiep

// --- Mang & Dong bo Backend ---
static constexpr uint32_t HEARTBEAT_MS     = 30000;
static constexpr uint32_t COMMAND_POLL_MS  = 1000;
static constexpr uint32_t SYNC_INTERVAL_MS = 60000;
static constexpr uint32_t AUTH_RETRY_MS    = 60000;
static constexpr uint32_t WIFI_RETRY_MS    = 15000;
static constexpr int      WDT_TIMEOUT_S    = 90;
