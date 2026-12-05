/*
 * Result.ino - Khoa cua thong minh ESP32-CAM AI-Thinker (v3.0.0)
 * Tich hop:
 *   - Nhan dien khuon mat (esp-dl MSR01 + MNP01 + Face S8/Aligned Gabor) - nguong 0.85
 *   - Nhan dien long ban tay (Gabor Competitive Code 160-d + chuan hoa sang) - nguong 0.80
 *   - Luu toi da 5 nguoi tren LittleFS (Slot 0 = Chu nha, Slot 1..4 = Nguoi nha), toi da 5 mau/loai
 *   - Live Stream QVGA MJPEG qua 1 ket noi TLS duy nhat (on-demand)
 *   - Web Lockdown + Failsafe 5 phut mat Wi-Fi + Lenh Serial offline
 *
 * Arduino IDE:
 *   - Board            : AI Thinker ESP32-CAM (esp32 core 2.0.14)
 *   - PSRAM            : Enabled
 *   - Partition Scheme : Huge APP (3MB No OTA/1MB SPIFFS)
 *   - Thu vien can cai : ArduinoJson (6.x hoac 7.x)
 */

#include "config.h"
#include "app_types.h"
#include "biometric_store.h"
#include "biometric_engine.h"
#include "ws_stream.h"

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <esp_camera.h>
#include <img_converters.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp_system.h>
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <strings.h>

// Stack cho loopTask (chay camera + AI); networkTask dung stack rieng 16 KB
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

static constexpr int CAM_W = 320;
static constexpr int CAM_H = 240;
static constexpr int MOTION_W = 160;
static constexpr int MOTION_H = 120;
static constexpr int MOTION_ROI_X = 32;
static constexpr int MOTION_ROI_Y = 12;
static constexpr int MOTION_ROI_SIDE = 96;
static constexpr int SO_DONG_NHAT_KY = 50;
static constexpr size_t MAX_STREAM_JPEG_BYTES = 64 * 1024;

// ----------------- Dong bo da luong (FreeRTOS) -----------------
static SemaphoreHandle_t stateMutex = nullptr;
static SemaphoreHandle_t streamMutex = nullptr;
static SemaphoreHandle_t reportDoneSem = nullptr;
static QueueHandle_t accessEventQueue = nullptr;
static TaskHandle_t networkTaskHandle = nullptr;

static BiometricStore bioStore;
static BiometricEngine bioEngine;

static DoorMode doorMode = DOOR_LOCKED;
static uint32_t doorUnlockAtMs = 0;
static uint32_t doorUnlockDurationMs = 0;
static bool doorStateDirty = false;

static TrangThai trangThai = TT_CHO;
static uint32_t mocThoiGian = 0;
static uint32_t postUnlockUntilMs = 0;
static int soLanSai = 0;
static uint32_t soLanKhoiDong = 0;
static bool autoScanEnabled = AUTO_SCAN_DEFAULT;
static bool cheDoThu = false;
static bool forcePalmTest = false;
static bool forceFaceTest = false;

// Trang thai vo hieu hoa sinh trac hoc tu Web + failsafe 5 phut mat Wi-Fi
static bool bioLockedRemote = false;
static bool offlineFailsafeActive = false;
static bool localSerialOverride = false;
static uint32_t wifiLostSinceMs = 0;

// Trang thai mang (so huu boi networkTask, chia se qua stateMutex)
static Preferences prefsDoor;
static String accessToken;
static uint32_t tokenUntil = 0;
static uint32_t lastAuthAttempt = 0;
static uint32_t lastHeartbeat = 0;
static uint32_t lastCommandPoll = 0;
static uint32_t lastSyncMs = 0;
static uint32_t lastWifiAttempt = 0;
static uint32_t ntpStartMs = 0;
static bool authAttempted = false;
static bool configurationReady = false;
static bool clockReady = false;
static bool ntpStarted = false;
static bool onlineReady = false;
static bool sharedClockReady = false;
static bool sharedTokenReady = false;
static bool palmScanning = false;
static long lastPermissionVersion = -1;
static long sharedPermissionVersion = -1;
static bool cacheSyncedOnce = false;
static bool forceSyncNow = false;
static uint32_t lastCacheSyncMs = 0;
static constexpr int MAX_CACHED_USERS = 32;
static CachedUserAccess cachedAccessList[MAX_CACHED_USERS];
static PendingAccessReport pendingReport;

// Streaming & chup mau tu xa
static bool remoteStreamActive = false;
static uint8_t *streamJpegBuf = nullptr;
static uint8_t *streamUploadBuf = nullptr;
static size_t streamJpegLen = 0;
static uint32_t lastStreamFrameUploadMs = 0;
static uint32_t s_lastTlsOkMs = 0;
static uint32_t lastStreamCmdSeq = 0;
static bool hasStreamCmdSeq = false;
static bool streamNeedsCommandPoll = false;
static WsStreamClient wsStream;
static uint32_t wsInFlight = 0;
static constexpr uint32_t MAX_WS_IN_FLIGHT = 3;
static constexpr uint32_t WS_MIN_FRAME_INTERVAL_MS = 55;
static uint32_t wsLastSendMs = 0;
static uint32_t wsLastAckMs = 0;
static uint32_t wsRetryAfterMs = 0;
static RemoteCaptureJob captureJob{};
static RemoteCaptureResult captureResult{};
static char lastHandledCaptureId[48] = {0};

// Bo dem camera, chuyen dong & vector (PSRAM - tranh tran stack FreeRTOS)
static uint8_t *anhRgb = nullptr;           // 320x240x3 BGR888 trong PSRAM
static uint8_t *gray160x120 = nullptr;      // 160x120 grayscale trong PSRAM
static uint8_t *refGray160x120 = nullptr;   // Nen tinh 160x120 trong PSRAM
static uint8_t *prevGray160x120 = nullptr;  // Khung truoc do 160x120 trong PSRAM
static float *loopVecBuf = nullptr;         // 512 floats dung chung tren Core 1
static RemoteCaptureResult *loopCapTmp = nullptr; // Buffer chup mau Web tren Core 1
static bool hasRefGray = false;
static bool hasPrevGray = false;
static int staticBgTicks = 0;
static uint32_t lastBioLatencyMs = 0;

// =====================================================================
//                         TIEN ICH KIEM TRA CAU HINH
// =====================================================================
static void lockMutex() {
  if (stateMutex) xSemaphoreTake(stateMutex, portMAX_DELAY);
}

static void unlockMutex() {
  if (stateMutex) xSemaphoreGive(stateMutex);
}

static bool isValidUuid(const char *s) {
  if (!s || strlen(s) != 36) return false;
  for (int i = 0; i < 36; i++) {
    char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!isxdigit((unsigned char)c)) {
      return false;
    }
  }
  char ver = s[14];
  if (ver < '1' || ver > '8') return false;
  char var = (char)tolower((unsigned char)s[19]);
  if (var != '8' && var != '9' && var != 'a' && var != 'b') return false;
  return true;
}

static uint32_t parseIsoUtcEpoch(const char *iso) {
  if (!iso || !*iso) return 0;
  int Y = 0, M = 0, D = 0, h = 0, m = 0, s = 0;
  if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) < 3) return 0;
  if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31) return 0;
  int64_t y = Y - (M <= 2 ? 1 : 0);
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  uint32_t yoe = (uint32_t)(y - era * 400);
  uint32_t doy = (153U * (uint32_t)(M + (M > 2 ? -3 : 9)) + 2U) / 5U + (uint32_t)D - 1U;
  uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
  int64_t days = era * 146097LL + (int64_t)doe - 719468LL;
  int64_t sec = days * 86400LL + (int64_t)h * 3600LL + (int64_t)m * 60LL + (int64_t)s;
  const char *tz = strchr(iso, 'T');
  if (tz) {
    for (const char *p = tz + 1; *p; ++p) {
      if (*p == '+' || *p == '-') {
        int oh = 0, om = 0;
        if (sscanf(p + 1, "%2d:%2d", &oh, &om) >= 1) {
          int64_t off = (int64_t)(oh * 3600 + om * 60);
          sec += (*p == '+') ? -off : off;
        }
        break;
      }
      if (*p == 'Z') break;
    }
  }
  if (sec <= 0 || sec > 4294967294LL) return 0;
  return (uint32_t)sec;
}

static CachedUserAccess *findOrAllocCacheSlotLocked(const char *userId) {
  if (!isValidUuid(userId)) return nullptr;
  int freeIdx = -1;
  for (int i = 0; i < MAX_CACHED_USERS; i++) {
    if (cachedAccessList[i].used) {
      if (strcasecmp(cachedAccessList[i].userId, userId) == 0) {
        return &cachedAccessList[i];
      }
    } else if (freeIdx < 0) {
      freeIdx = i;
    }
  }
  int targetIdx = (freeIdx >= 0) ? freeIdx : 0;
  CachedUserAccess &slot = cachedAccessList[targetIdx];
  slot = CachedUserAccess{};
  slot.used = true;
  snprintf(slot.userId, sizeof(slot.userId), "%s", userId);
  return &slot;
}

static bool evaluateLocalCacheLocked(const char *userId, time_t nowEpoch,
                                     const char *&outDenyReason, bool &outExpired) {
  outDenyReason = nullptr;
  outExpired = false;
  if (!cacheSyncedOnce) return false;
  for (int i = 0; i < MAX_CACHED_USERS; i++) {
    const CachedUserAccess &slot = cachedAccessList[i];
    if (!slot.used || strcasecmp(slot.userId, userId) != 0) continue;
    if (slot.hasDenyPerm) {
      outDenyReason = "explicit_denial";
      return false;
    }
    if (!slot.hasAllowPerm) {
      outDenyReason = "no_valid_permission";
      return false;
    }
    if (slot.allowValidUntilEpoch != 0 && nowEpoch > 1760000000 &&
        (uint32_t)nowEpoch >= slot.allowValidUntilEpoch) {
      outDenyReason = "no_valid_permission";
      outExpired = true;
      return false;
    }
    if (!slot.hasCompletedEnrollment) {
      outDenyReason = "no_completed_enrollment";
      return false;
    }
    return true;
  }
  outDenyReason = "no_valid_permission";
  return false;
}

static bool configured() {
  String ca = ROOT_CA_CERT;
  return String(WIFI_SSID).indexOf("YOUR_") < 0 &&
         String(WIFI_PASSWORD).indexOf("YOUR_") < 0 &&
         String(API_BASE_URL).startsWith("https://") &&
         String(API_BASE_URL).indexOf("YOUR_") < 0 &&
         isValidUuid(DEVICE_ID) &&
         String(DEVICE_CREDENTIAL).indexOf("PASTE_") < 0 &&
         strlen(DEVICE_CREDENTIAL) >= 32 &&
         ca.indexOf("-----BEGIN CERTIFICATE-----") >= 0 &&
         ca.indexOf("-----END CERTIFICATE-----") >= 0;
}

// =====================================================================
//                    FAILSAFE & KHOA SINH TRAC HOC
// =====================================================================
static bool isBiometricAllowedNow() {
  lockMutex();
  bool allowed = !bioLockedRemote || offlineFailsafeActive || localSerialOverride;
  unlockMutex();
  return allowed;
}

static void tickWifiFailsafe() {
  const bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  bool logFailsafeActivated = false;
  bool logFailsafeCleared = false;

  lockMutex();
  if (wifiConnected) {
    wifiLostSinceMs = 0;
    if (offlineFailsafeActive || localSerialOverride) {
      offlineFailsafeActive = false;
      localSerialOverride = false;
      forceSyncNow = true;
      logFailsafeCleared = true;
    }
  } else if (bioLockedRemote) {
    if (wifiLostSinceMs == 0) {
      wifiLostSinceMs = millis();
    } else if (!offlineFailsafeActive &&
               (uint32_t)(millis() - wifiLostSinceMs) >= OFFLINE_LOCKDOWN_FAILSAFE_MS) {
      offlineFailsafeActive = true;
      logFailsafeActivated = true;
    }
  } else {
    wifiLostSinceMs = 0;
    offlineFailsafeActive = false;
  }
  unlockMutex();

  if (logFailsafeActivated) {
    Serial.println("[FAILSAFE] Mat Wi-Fi lien tuc du 5 phut trong che do khoa Web -> tu dong bat lai sinh trac hoc cuc bo!");
  }
  if (logFailsafeCleared) {
    Serial.println("[FAILSAFE] Da ket noi lai Wi-Fi -> tat failsafe cuc bo & ap dung lai trang thai khoa tu Web.");
  }
}

static void setRemoteBioLockState(bool locked, bool persistNvs) {
  bool changed = false;
  lockMutex();
  if (bioLockedRemote != locked) {
    bioLockedRemote = locked;
    changed = true;
  }
  if (!locked) {
    offlineFailsafeActive = false;
    localSerialOverride = false;
    wifiLostSinceMs = 0;
  }
  unlockMutex();

  if (persistNvs && changed) {
    prefsDoor.putBool("bio_lock", locked);
    Serial.printf("[LOCKDOWN] Sinh trac hoc: %s\n", locked ? "VO HIEU HOA (Web lock)" : "HOAT DONG");
  }
}

// =====================================================================
//                       DIEU KHIEN PHAN CUNG & CUA
// =====================================================================
static void datFlash(uint8_t duty) {
  if (duty == 0) {
    pinMode(PIN_FLASH, OUTPUT);
    digitalWrite(PIN_FLASH, LOW);
    return;
  }
  static bool daGan = false;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  if (!daGan) { ledcAttach(PIN_FLASH, 5000, 8); daGan = true; }
  ledcWrite(PIN_FLASH, duty);
#else
  if (!daGan) { ledcSetup(7, 5000, 8); ledcAttachPin(PIN_FLASH, 7); daGan = true; }
  ledcWrite(7, duty);
#endif
}

static const char *getDoorStateStr() {
  lockMutex();
  const char *st = (doorMode == DOOR_LOCKED) ? "locked" : "unlocked";
  unlockMutex();
  return st;
}

static bool isDoorUnlocked() {
  lockMutex();
  bool unlocked = (doorMode != DOOR_LOCKED);
  unlockMutex();
  return unlocked;
}

static bool isSystemOnline() {
  lockMutex();
  bool ok = onlineReady;
  unlockMutex();
  return ok;
}

static void setDoorUnlocked(bool isRemote, const char *sourceLabel) {
  lockMutex();
  digitalWrite(PIN_KHOA, DOOR_UNLOCK_LEVEL);
  doorMode = isRemote ? DOOR_UNLOCKED_REMOTE : DOOR_UNLOCKED_BIO;
  doorUnlockAtMs = millis();
  doorUnlockDurationMs = isRemote ? THOI_GIAN_MO_TU_XA_MS : THOI_GIAN_MO_SINH_TRAC_MS;
  doorStateDirty = true;
  if (isRemote) {
    soLanSai = 0;
    trangThai = TT_MO_KHOA;
    mocThoiGian = doorUnlockAtMs;
  }
  digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
  digitalWrite(PIN_LED_XANH, LED_ON_LEVEL);
  unlockMutex();

  Serial.printf("[DOOR] MO KHOA (%s) - tu dong khoa sau %lu ms\n",
                sourceLabel ? sourceLabel : "?",
                (unsigned long)(isRemote ? THOI_GIAN_MO_TU_XA_MS : THOI_GIAN_MO_SINH_TRAC_MS));
}

static void setDoorLocked(const char *reasonLabel) {
  lockMutex();
  digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);
  doorMode = DOOR_LOCKED;
  doorStateDirty = true;
  digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
  unlockMutex();

  Serial.printf("[DOOR] DONG KHOA (%s)\n", reasonLabel ? reasonLabel : "?");
}

static void tickDoorAutoLock() {
  bool autoLocked = false;
  bool wasRemote = false;

  lockMutex();
  if (doorMode != DOOR_LOCKED &&
      (uint32_t)(millis() - doorUnlockAtMs) >= doorUnlockDurationMs) {
    wasRemote = (doorMode == DOOR_UNLOCKED_REMOTE);
    digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);
    doorMode = DOOR_LOCKED;
    doorStateDirty = true;
    digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
    trangThai = TT_CHO;
    mocThoiGian = millis();
    autoLocked = true;
  }
  unlockMutex();

  if (autoLocked) {
    Serial.println(wasRemote
                       ? "[DOOR] Da tu dong khoa lai sau lenh mo tu Web (sinh trac van bat)."
                       : "[DOOR] Da tu dong khoa lai sau 5s.");
  }
}

static void dungLai(const char *loi, bool coTheKhoiDongLai) {
  digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);
  digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
  Serial.println(loi);
  uint32_t batDau = millis();
  while (true) {
    digitalWrite(PIN_LED_DO, LED_ON_LEVEL);
    delay(150);
    digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
    delay(150);
    if (coTheKhoiDongLai && millis() - batDau > 10000) ESP.restart();
  }
}

// =====================================================================
//                    NHAT KY NVS (vong tron 50 dong)
// =====================================================================
static void ghiNhatKy(const char *ketQua, float diem) {
  String dong = String("boot#") + soLanKhoiDong +
                " t=" + (millis() / 1000) + "s" +
                " kq=" + ketQua +
                " score=" + String(diem, 2);
  Serial.println("[NHAT KY] " + dong);

  Preferences p;
  if (!p.begin("nhatky", false)) return;
  uint32_t idx = p.getUInt("idx", 0);
  char khoa[8];
  snprintf(khoa, sizeof(khoa), "d%u", (unsigned)(idx % SO_DONG_NHAT_KY));
  p.putString(khoa, dong);
  p.putUInt("idx", idx + 1);
  p.end();
}

static void inNhatKy() {
  Preferences p;
  if (!p.begin("nhatky", true)) {
    Serial.println("(nhat ky trong)");
    return;
  }
  uint32_t idx = p.getUInt("idx", 0);
  uint32_t n = (idx < (uint32_t)SO_DONG_NHAT_KY) ? idx : (uint32_t)SO_DONG_NHAT_KY;
  Serial.println("------ NHAT KY ------");
  for (uint32_t i = idx - n; i < idx; i++) {
    char khoa[8];
    snprintf(khoa, sizeof(khoa), "d%u", (unsigned)(i % SO_DONG_NHAT_KY));
    Serial.println(p.getString(khoa, ""));
  }
  if (n == 0) Serial.println("(nhat ky trong)");
  Serial.println("---------------------");
  p.end();
}

static void xoaNhatKy() {
  Preferences p;
  if (p.begin("nhatky", false)) {
    p.clear();
    p.end();
  }
  Serial.println("Da xoa nhat ky");
}

// =====================================================================
//                         MANG & BACKEND API
// =====================================================================
static String randomHex(size_t count) {
  uint8_t bytes[16];
  if (count > sizeof(bytes)) count = sizeof(bytes);
  esp_fill_random(bytes, count);
  const char digits[] = "0123456789abcdef";
  String out;
  out.reserve(count * 2);
  for (size_t i = 0; i < count; ++i) {
    out += digits[bytes[i] >> 4];
    out += digits[bytes[i] & 0x0f];
  }
  return out;
}

static String utcNow() {
  time_t now = time(nullptr);
  if (now < 1760000000) return "";
  struct tm t;
  gmtime_r(&now, &t);
  char value[25];
  strftime(value, sizeof(value), "%Y-%m-%dT%H:%M:%SZ", &t);
  return String(value);
}

static void queueAccessEvent(const char *userId, const char *decision,
                             const char *eventSource,
                             float confidence, const char *reason) {
  if (!accessEventQueue) return;
  QueuedAccessEvent item;
  if (userId && *userId && isValidUuid(userId)) {
    snprintf(item.userId, sizeof(item.userId), "%s", userId);
  }
  snprintf(item.decision, sizeof(item.decision), "%s",
           (decision && strcmp(decision, "allowed") == 0) ? "allowed" : "denied");
  snprintf(item.eventSource, sizeof(item.eventSource), "%s",
           (eventSource && strcmp(eventSource, "palm") == 0) ? "palm" : "face");
  if (reason && *reason) {
    snprintf(item.reason, sizeof(item.reason), "%s", reason);
  }
  String ts = utcNow();
  if (ts.length()) {
    snprintf(item.occurredAt, sizeof(item.occurredAt), "%s", ts.c_str());
  }
  item.confidence = constrain(confidence, 0.0f, 1.0f);
  item.queuedAtMs = millis();

  if (xQueueSend(accessEventQueue, &item, 0) != pdTRUE) {
    QueuedAccessEvent discarded;
    xQueueReceive(accessEventQueue, &discarded, 0);
    xQueueSend(accessEventQueue, &item, 0);
  }
}

// Ket noi TLS dung lai duy nhat (so huu boi networkTask) -> tiet kiem SRAM
static WiFiClientSecure *s_tlsClient = nullptr;

static void resetTlsClient() {
  if (s_tlsClient) s_tlsClient->stop();
  s_lastTlsOkMs = 0;
}

static WiFiClientSecure *ensureTlsClient(uint32_t ioTimeoutSec = 5) {
  if (!s_tlsClient) {
    s_tlsClient = new WiFiClientSecure();
    if (!s_tlsClient) return nullptr;
    s_tlsClient->setCACert(ROOT_CA_CERT);
    s_tlsClient->setHandshakeTimeout(12);
  }
  uint32_t boundedSec = ioTimeoutSec;
  if (boundedSec < 2) boundedSec = 2;
  if (boundedSec > 15) boundedSec = 15;
  // Luu y: trong arduino-esp32 2.0.14, WiFiClientSecure::setTimeout nhan don vi GIAY
  s_tlsClient->setTimeout(boundedSec);
  return s_tlsClient;
}

static Reply apiRequest(const char *method, const String &path,
                        const String &body = "", bool auth = false,
                        bool fresh = false, const char *extraName = nullptr,
                        const String &extraValue = "",
                        uint32_t timeoutMs = 6500,
                        bool forceFreshTls = false) {
  Reply reply;
  if (WiFi.status() != WL_CONNECTED || !clockReady) return reply;

  String url;
  url.reserve(strlen(API_BASE_URL) + path.length() + 1);
  url = API_BASE_URL;
  url += path;

  uint32_t ioSec = (timeoutMs + 999) / 1000;
  if (ioSec < 5) ioSec = 5;

  if (forceFreshTls ||
      (s_tlsClient && s_tlsClient->connected() &&
       ((uint32_t)(millis() - s_lastTlsOkMs) > 15000 || s_tlsClient->available() > 0))) {
    resetTlsClient();
  }

  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClientSecure *tls = ensureTlsClient(ioSec);
    if (!tls) return reply;
    const bool wasConnected = tls->connected();

    HTTPClient http;
    http.setReuse(!forceFreshTls);
    if (!http.begin(*tls, url)) {
      resetTlsClient();
      continue;
    }
    http.setConnectTimeout(10000);
    http.setTimeout((uint16_t)timeoutMs);
    http.addHeader("Accept", "application/json");

    if (auth) {
      if (!accessToken.length()) {
        http.end();
        return reply;
      }
      String authHdr;
      authHdr.reserve(8 + accessToken.length());
      authHdr = "Bearer ";
      authHdr += accessToken;
      http.addHeader("Authorization", authHdr);
      http.addHeader("X-Device-Id", DEVICE_ID);
    }
    if (fresh) {
      http.addHeader("X-Device-Timestamp", String((unsigned long)time(nullptr)));
      http.addHeader("X-Device-Nonce", randomHex(12));
    }
    if (extraName) http.addHeader(extraName, extraValue);
    if (!strcmp(method, "POST")) http.addHeader("Content-Type", "application/json");

    reply.status = !strcmp(method, "GET") ? http.GET() : http.POST(body);
    if (reply.status > 0) {
      reply.body = http.getString();
      http.end();
      s_lastTlsOkMs = millis();
      if (forceFreshTls) resetTlsClient();
      break;
    }

    char error[96] = {0};
    tls->lastError(error, sizeof(error));
    http.end();
    resetTlsClient();
    if (attempt == 0 && wasConnected) {
      Serial.printf("[HTTPS] Keep-alive stale (%d), retrying fresh TLS...\n", reply.status);
      continue;
    }
    Serial.printf("[HTTPS] %s (%d) InternalFree=%u\n",
                  error, reply.status,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    break;
  }

  if (auth && reply.status == 401) {
    accessToken = "";
    tokenUntil = 0;
  }
  return reply;
}

static Reply apiPostBinary(const String &path, const uint8_t *buf, size_t len, const char *contentType) {
  Reply reply;
  if (WiFi.status() != WL_CONNECTED || !clockReady || !accessToken.length() || !buf || len == 0) {
    return reply;
  }
  String url;
  url.reserve(strlen(API_BASE_URL) + path.length() + 1);
  url = API_BASE_URL;
  url += path;

  if (s_tlsClient && s_tlsClient->connected() &&
      ((uint32_t)(millis() - s_lastTlsOkMs) > 15000 || s_tlsClient->available() > 0)) {
    resetTlsClient();
  }

  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClientSecure *tls = ensureTlsClient(5);
    if (!tls) return reply;
    const bool wasConnected = tls->connected();

    HTTPClient http;
    http.setReuse(true);
    if (!http.begin(*tls, url)) {
      resetTlsClient();
      continue;
    }
    http.setConnectTimeout(10000);
    http.setTimeout(5000);
    String authHdr = "Bearer ";
    authHdr += accessToken;
    http.addHeader("Authorization", authHdr);
    http.addHeader("X-Device-Id", DEVICE_ID);
    http.addHeader("Content-Type", contentType);

    reply.status = http.POST((uint8_t *)buf, len);
    if (reply.status > 0) {
      reply.body = http.getString();
      http.end();
      s_lastTlsOkMs = millis();
      break;
    }
    char error[96] = {0};
    tls->lastError(error, sizeof(error));
    http.end();
    resetTlsClient();
    // Neu socket keep-alive cu vua het han, thu ket noi lai ngay 1 lan
    if (attempt == 0 && wasConnected) continue;
    if (*error) {
      Serial.printf("[STREAM-HTTPS] %s (%d) InternalFree=%u\n",
                    error, reply.status,
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    break;
  }
  if (reply.status == 401) {
    accessToken = "";
    tokenUntil = 0;
  }
  return reply;
}

static bool ensureToken(bool bypassCooldown = false) {
  if (accessToken.length() && (int32_t)(millis() - tokenUntil) < 0) return true;
  accessToken = "";
  const uint32_t retryCooldownMs = bypassCooldown ? 5000UL : AUTH_RETRY_MS;
  if (authAttempted && millis() - lastAuthAttempt < retryCooldownMs) return false;
  authAttempted = true;
  lastAuthAttempt = millis();

  StaticJsonDocument<384> body;
  body["device_id"] = DEVICE_ID;
  body["credential"] = DEVICE_CREDENTIAL;
  String json;
  serializeJson(body, json);

  Reply reply = apiRequest("POST", "/device/auth", json, false, true);
  if (reply.status != 200) {
    Serial.printf("[AUTH] HTTP %d\n", reply.status);
    return false;
  }

  DynamicJsonDocument response(2048);
  DeserializationError error = deserializeJson(response, reply.body);
  JsonVariant token = response["data"]["access_token"];
  if (error || !(response["success"] | false) || !token.is<const char *>() ||
      !token.as<const char *>()[0]) {
    Serial.printf("[AUTH] Phan hoi khong hop le; JSON=%s\n", error ? error.c_str() : "none");
    return false;
  }

  accessToken = token.as<const char *>();
  uint32_t seconds = response["data"]["expires_in"] | 300UL;
  tokenUntil = millis() + (seconds > 30 ? seconds - 30 : seconds) * 1000UL;
  Serial.println("[AUTH] Da lay token thiet bi thanh cong.");
  return true;
}

static bool sendHeartbeat() {
  StaticJsonDocument<160> body;
  body["firmware_version"] = FIRMWARE_VERSION;
  body["door_state"] = getDoorStateStr();
  String json;
  serializeJson(body, json);
  Reply reply = apiRequest("POST", "/device/heartbeat", json, true, true);
  if (reply.status == 200) return true;
  Serial.printf("[HEARTBEAT] HTTP %d\n", reply.status);
  return false;
}

static bool acknowledge(const String &id, bool ok, const char *errMsg = nullptr) {
  StaticJsonDocument<360> body;
  body["status"] = ok ? "acknowledged" : "failed";
  JsonObject result = body.createNestedObject("response");
  result["firmware_version"] = FIRMWARE_VERSION;
  result["door_state"] = getDoorStateStr();
  result["biometric_enabled"] = !bioLockedRemote;
  if (lastPermissionVersion >= 0) {
    result["permission_version"] = lastPermissionVersion;
  }
  if (!ok) {
    body["error_message"] = (errMsg && *errMsg) ? errMsg : "Lenh thuc thi that bai";
  }
  String json;
  serializeJson(body, json);
  Reply reply = apiRequest("POST", "/device/commands/" + id + "/ack", json, true, true);
  return reply.status == 200;
}

static bool uploadDirtyOfflineSlot(int slotIndex) {
  BioSlot *s = (BioSlot *)ps_malloc(sizeof(BioSlot));
  if (!s) s = (BioSlot *)malloc(sizeof(BioSlot));
  if (!s) return false;
  memset(s, 0, sizeof(BioSlot));

  if (!bioStore.getSlotCopy(slotIndex, *s) || !s->occupied || !s->dirty) {
    free(s);
    return true;
  }
  if (s->faceCount == 0 && s->palmCount == 0) {
    free(s);
    return true;
  }

  String fallbackName(s->name);
  String json;
  {
    DynamicJsonDocument doc(32768);
    if (s->userId[0] && isValidUuid(s->userId)) doc["user_id"] = s->userId;
    if (s->name[0]) doc["full_name"] = s->name;

    JsonArray faces = doc.createNestedArray("face_vectors_b64");
    for (uint8_t i = 0; i < s->faceCount; i++) {
      String b64 = bioEncodeFloat32Base64(s->faceSamples[i], s->faceDim);
      if (b64.length()) faces.add(b64);
    }
    JsonArray palms = doc.createNestedArray("palm_vectors_b64");
    for (uint8_t i = 0; i < s->palmCount; i++) {
      String b64 = bioEncodeFloat32Base64(s->palmSamples[i], s->palmDim);
      if (b64.length()) palms.add(b64);
    }
    serializeJson(doc, json);
  }
  free(s);
  s = nullptr;

  Reply reply = apiRequest("POST", "/device/biometrics/slots/" + String(slotIndex), json, true, true);
  if (reply.status != 200) {
    Serial.printf("[SYNC-BIO] Day slot %d len server that bai HTTP %d\n", slotIndex, reply.status);
    return false;
  }

  DynamicJsonDocument resDoc(2048);
  if (deserializeJson(resDoc, reply.body) || !(resDoc["success"] | false)) return false;
  const char *srvUserId = resDoc["data"]["user_id"] | "";
  const char *srvName = resDoc["data"]["full_name"] | fallbackName.c_str();
  uint64_t srvVer = (uint64_t)(resDoc["data"]["template_version"] | (unsigned long long)millis());
  bioStore.markSlotSyncedFromSerial(slotIndex, srvUserId, srvName, srvVer);
  Serial.printf("[SYNC-BIO] Da day slot %d (dang ky Serial) len server (user=%s).\n", slotIndex, srvUserId);
  return true;
}

static bool pullSlotFromServer(int slotIndex) {
  Reply reply = apiRequest("GET", "/device/biometrics/slots/" + String(slotIndex) + "?format=b64", "", true, false);
  if (reply.status != 200) {
    Serial.printf("[SYNC-BIO] Tai slot %d that bai HTTP %d\n", slotIndex, reply.status);
    return false;
  }

  size_t docSize = reply.body.length() * 2 + 2048;
  if (docSize > 48 * 1024) docSize = 48 * 1024;
  DynamicJsonDocument doc(docSize);
  DeserializationError err = deserializeJson(doc, reply.body);
  if (err || !(doc["success"] | false)) return false;

  JsonObject data = doc["data"].as<JsonObject>();
  bool occupied = data["occupied"] | false;
  if (!occupied) {
    bioStore.clearSlot(slotIndex, true);
    return true;
  }

  const char *userId = data["user_id"] | "";
  const char *name = data["full_name"] | "";
  const char *role = data["member_role"] | "member";
  uint64_t ver = (uint64_t)(data["template_version"] | 1ULL);

  float *faceFlat = (float *)ps_malloc(sizeof(float) * MAX_SAMPLES_PER_MODALITY * MAX_FACE_VEC_DIM);
  float *palmFlat = (float *)ps_malloc(sizeof(float) * MAX_SAMPLES_PER_MODALITY * PALM_VEC_DIM);
  float *tmpVec = (float *)ps_malloc(sizeof(float) * MAX_FACE_VEC_DIM);
  if (!tmpVec) tmpVec = (float *)malloc(sizeof(float) * MAX_FACE_VEC_DIM);
  if (!faceFlat || !palmFlat || !tmpVec) {
    if (faceFlat) free(faceFlat);
    if (palmFlat) free(palmFlat);
    if (tmpVec) free(tmpVec);
    return false;
  }

  uint16_t faceDim = 0;
  uint8_t faceCount = 0;
  if (data["face_vectors_b64"].is<JsonArray>()) {
    for (JsonVariant v : data["face_vectors_b64"].as<JsonArray>()) {
      if (faceCount >= MAX_SAMPLES_PER_MODALITY) break;
      const char *b64 = v | "";
      uint16_t d = 0;
      if (bioDecodeFloat32Base64(b64, tmpVec, MAX_FACE_VEC_DIM, d)) {
        if (faceDim == 0) faceDim = d;
        if (d == faceDim) {
          memcpy(faceFlat + (size_t)faceCount * faceDim, tmpVec, sizeof(float) * faceDim);
          faceCount++;
        }
      }
    }
  }

  uint16_t palmDim = 0;
  uint8_t palmCount = 0;
  if (data["palm_vectors_b64"].is<JsonArray>()) {
    for (JsonVariant v : data["palm_vectors_b64"].as<JsonArray>()) {
      if (palmCount >= MAX_SAMPLES_PER_MODALITY) break;
      const char *b64 = v | "";
      uint16_t d = 0;
      if (bioDecodeFloat32Base64(b64, tmpVec, PALM_VEC_DIM, d)) {
        if (palmDim == 0) palmDim = d;
        if (d == palmDim) {
          memcpy(palmFlat + (size_t)palmCount * palmDim, tmpVec, sizeof(float) * palmDim);
          palmCount++;
        }
      }
    }
  }

  bool ok = bioStore.replaceSlotFromServer(
      slotIndex, userId, name, strcmp(role, "owner") == 0, ver,
      faceDim, faceCount, faceFlat,
      palmDim, palmCount, palmFlat);

  free(tmpVec);
  free(faceFlat);
  free(palmFlat);
  if (ok) {
    Serial.printf("[SYNC-BIO] Da cap nhat Slot %d (%s): mat=%u tay=%u ver=%llu\n",
                  slotIndex, name, faceCount, palmCount, (unsigned long long)ver);
  }
  return ok;
}

static bool syncFromServer(bool forceFull) {
  // 1. Day cac slot dang ky offline (Serial) len server truoc
  for (int i = 0; i < MAX_BIO_SLOTS; i++) {
    if (bioStore.isSlotDirty(i)) {
      uploadDirtyOfflineSlot(i);
    }
  }

  if (!cacheSyncedOnce) forceFull = true;
  String path = "/device/sync";
  if (!forceFull && lastPermissionVersion >= 0) {
    path += "?since_version=" + String(lastPermissionVersion);
  }
  Reply reply = apiRequest("GET", path, "", true, false);
  if (reply.status != 200) {
    Serial.printf("[SYNC] HTTP %d\n", reply.status);
    return false;
  }

  size_t docSize = reply.body.length() * 2 + 2048;
  if (docSize > 32768) docSize = 32768;
  DynamicJsonDocument doc(docSize);
  DeserializationError err = deserializeJson(doc, reply.body);
  if (err || !(doc["success"] | false)) {
    Serial.printf("[SYNC] Loi parse JSON: %s\n", err ? err.c_str() : "success=false");
    return false;
  }

  lastPermissionVersion = doc["permission_version"] | lastPermissionVersion;
  bool notModified = doc["not_modified"] | false;
  if (doc["biometric_enabled"].is<bool>()) {
    setRemoteBioLockState(!(doc["biometric_enabled"].as<bool>()), true);
  }

  lockMutex();
  sharedPermissionVersion = lastPermissionVersion;

  if (!notModified && doc["permissions"].is<JsonArray>()) {
    for (int i = 0; i < MAX_CACHED_USERS; i++) {
      cachedAccessList[i].hasAllowPerm = false;
      cachedAccessList[i].hasDenyPerm = false;
      cachedAccessList[i].allowValidUntilEpoch = 0;
    }
    for (JsonObject perm : doc["permissions"].as<JsonArray>()) {
      const char *uId = perm["user_id"] | "";
      CachedUserAccess *slot = findOrAllocCacheSlotLocked(uId);
      if (!slot) continue;
      bool isAllowed = perm["is_allowed"] | false;
      if (!isAllowed) {
        slot->hasDenyPerm = true;
      } else {
        uint32_t validUntil = parseIsoUtcEpoch(perm["valid_until"] | "");
        if (!slot->hasAllowPerm) {
          slot->hasAllowPerm = true;
          slot->allowValidUntilEpoch = validUntil;
        } else if (slot->allowValidUntilEpoch != 0 &&
                   (validUntil == 0 || validUntil > slot->allowValidUntilEpoch)) {
          slot->allowValidUntilEpoch = validUntil;
        }
      }
    }
  }

  if (doc["enrollments"].is<JsonArray>()) {
    for (int i = 0; i < MAX_CACHED_USERS; i++) {
      cachedAccessList[i].hasCompletedEnrollment = false;
    }
    for (JsonObject en : doc["enrollments"].as<JsonArray>()) {
      const char *uId = en["user_id"] | "";
      const char *st = en["status"] | "";
      if (strcmp(st, "completed") == 0) {
        CachedUserAccess *slot = findOrAllocCacheSlotLocked(uId);
        if (slot) slot->hasCompletedEnrollment = true;
      }
    }
  }

  if (!notModified || cacheSyncedOnce || doc["permissions"].is<JsonArray>()) {
    cacheSyncedOnce = true;
    lastCacheSyncMs = millis();
  }
  unlockMutex();

  // 2. Doi chieu 5 slot sinh trac hoc (tai nhung slot co phien ban moi)
  if (doc["biometric_slots"].is<JsonArray>()) {
    bool serverHasSlot[MAX_BIO_SLOTS] = {false};
    for (JsonObject sm : doc["biometric_slots"].as<JsonArray>()) {
      int idx = sm["slot_index"] | -1;
      if (idx < 0 || idx >= MAX_BIO_SLOTS) continue;
      serverHasSlot[idx] = true;
      uint64_t srvVer = (uint64_t)(sm["template_version"] | 0ULL);
      if (!bioStore.isSlotDirty(idx) && bioStore.getSlotVersion(idx) != srvVer) {
        pullSlotFromServer(idx);
      }
    }
    for (int idx = 0; idx < MAX_BIO_SLOTS; idx++) {
      if (!serverHasSlot[idx] && bioStore.isSlotOccupied(idx) && !bioStore.isSlotDirty(idx)) {
        bioStore.clearSlot(idx, true);
        Serial.printf("[SYNC-BIO] Da xoa Slot %d theo cau hinh Web.\n", idx);
      }
    }
  }

  return true;
}

static void enqueueCaptureRequestFromJsonLocked(JsonObject cap) {
  const char *reqId = cap["request_id"] | "";
  const char *modStr = cap["modality"] | "";
  int capSlot = cap["slot_index"] | -1;
  if (*reqId && strcmp(reqId, lastHandledCaptureId) != 0 && !captureJob.pending) {
    captureJob.pending = true;
    snprintf(captureJob.requestId, sizeof(captureJob.requestId), "%s", reqId);
    captureJob.modality = (strcmp(modStr, "palm") == 0) ? BIO_PALM : BIO_FACE;
    captureJob.slotIndex = capSlot;
    snprintf(lastHandledCaptureId, sizeof(lastHandledCaptureId), "%s", reqId);
  }
}

static bool pollCommands(uint32_t waitMs = 0, uint32_t *outElapsedMs = nullptr) {
  String path = "/device/commands/pending";
  if (waitMs > 0) {
    path += "?wait_ms=";
    path += String(waitMs);
  }
  uint32_t reqStartMs = millis();
  Reply reply = apiRequest("GET", path, "", true, false, nullptr, "", waitMs + 4500);
  if (outElapsedMs) *outElapsedMs = millis() - reqStartMs;
  if (reply.status != 200) return false;

  size_t docSize = reply.body.length() * 2 + 2048;
  if (docSize > 16384) docSize = 16384;
  DynamicJsonDocument data(docSize);
  if (deserializeJson(data, reply.body) || !(data["success"] | false) ||
      !data["data"].is<JsonArray>()) return false;

  // Cap nhat trang thai streaming, chup anh va lockdown tu meta
  if (data["meta"].is<JsonObject>()) {
    JsonObject meta = data["meta"].as<JsonObject>();
    bool streamWanted = meta["stream_active"] | false;
    if (meta["biometric_enabled"].is<bool>()) {
      setRemoteBioLockState(!(meta["biometric_enabled"].as<bool>()), true);
    }
    if (meta["permission_version"].is<long>()) {
      long srvVer = meta["permission_version"].as<long>();
      if (lastPermissionVersion >= 0 && srvVer > lastPermissionVersion) {
        lockMutex();
        forceSyncNow = true;
        unlockMutex();
      }
    }

    lockMutex();
    if (remoteStreamActive != streamWanted) {
      remoteStreamActive = streamWanted;
      Serial.printf("[STREAM] Trang thai Web xem truc tiep: %s\n", streamWanted ? "BAT" : "TAT");
    }

    if (meta["capture_request"].is<JsonObject>()) {
      enqueueCaptureRequestFromJsonLocked(meta["capture_request"].as<JsonObject>());
    }
    unlockMutex();
  }

  bool executedAny = false;
  for (JsonObject item : data["data"].as<JsonArray>()) {
    const char *idValue = item["id"] | "";
    const char *nameValue = item["command"] | "";
    const char *status = item["status"] | "";
    if (!*idValue || (strcmp(status, "pending") && strcmp(status, "sent"))) continue;

    String command(nameValue);
    String id(idValue);

    if (command != "lock" && command != "unlock" &&
        command != "sync_permissions" && command != "restart") {
      continue;
    }

    if (prefsDoor.getString("command_id", "") == id) {
      acknowledge(id, prefsDoor.getBool("command_ok", false));
      executedAny = true;
      continue;
    }

    if (command == "unlock") {
      // Mo cua tu Web va kich hoat lai nhan dien khuon mat / long ban tay
      setRemoteBioLockState(false, true);
      setDoorUnlocked(true, "Web unlock");
      prefsDoor.putString("command_id", id);
      prefsDoor.putBool("command_ok", true);
      acknowledge(id, true);
      executedAny = true;
    } else if (command == "lock") {
      // Dong cua tu Web va vo hieu hoa sinh trac hoc
      setDoorLocked("Web lock (vo hieu hoa sinh trac)");
      setRemoteBioLockState(true, true);
      prefsDoor.putString("command_id", id);
      prefsDoor.putBool("command_ok", true);
      acknowledge(id, true);
      executedAny = true;
    } else if (command == "sync_permissions") {
      prefsDoor.putString("command_id", id);
      prefsDoor.putBool("command_ok", false);
      Serial.println("[CMD] Thuc thi sync_permissions tu Web...");
      bool ok = syncFromServer(true);
      prefsDoor.putBool("command_ok", ok);
      acknowledge(id, ok, ok ? nullptr : "Dong bo quyen & vector that bai");
      lastSyncMs = millis();
      executedAny = true;
    } else if (command == "restart") {
      prefsDoor.putString("command_id", id);
      prefsDoor.putBool("command_ok", true);
      Serial.println("[CMD] Nhan lenh restart tu Web -> ACK va khoi dong lai...");
      acknowledge(id, true);
      delay(300);
      digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);
      ESP.restart();
    }
  }
  return executedAny;
}

static bool sendAccessEventOnline(const char *userId, const char *decision,
                                  const char *eventSource,
                                  float confidence, const char *reason,
                                  bool &outAllowed, char *outReason, size_t outReasonLen,
                                  const char *customOccurredAt = nullptr) {
  outAllowed = false;
  if (outReason && outReasonLen) outReason[0] = '\0';

  String occurredAt = (customOccurredAt && *customOccurredAt) ? String(customOccurredAt) : utcNow();
  if (!occurredAt.length() || !ensureToken()) return false;

  float conf = constrain(confidence, 0.0f, 1.0f);
  StaticJsonDocument<448> body;
  if (userId && *userId && isValidUuid(userId)) {
    body["user_id"] = userId;
  } else {
    body["user_id"] = nullptr;
  }
  body["decision"] = decision;
  body["event_source"] = (eventSource && strcmp(eventSource, "palm") == 0) ? "palm" : "face";
  body["confidence"] = conf;
  if (reason && *reason) body["reason"] = reason;
  body["occurred_at"] = occurredAt;

  String json;
  serializeJson(body, json);

  Reply reply = apiRequest("POST", "/device/events", json, true, true,
                           "Idempotency-Key", randomHex(16));
  if (reply.status == 401 && ensureToken()) {
    reply = apiRequest("POST", "/device/events", json, true, true,
                       "Idempotency-Key", randomHex(16));
  }
  if (reply.status == 403) {
    if (outReason && outReasonLen) snprintf(outReason, outReasonLen, "device_disabled");
    return true;
  }
  if (reply.status != 200 && reply.status != 201) {
    Serial.printf("[EVENT] HTTP %d\n", reply.status);
    return false;
  }

  DynamicJsonDocument result(1024);
  if (deserializeJson(result, reply.body)) return false;
  const char *finalDecision = result["data"]["decision"] | "denied";
  const char *srvReason = result["data"]["reason"] | "";
  outAllowed = (strcmp(finalDecision, "allowed") == 0);
  if (outReason && outReasonLen) snprintf(outReason, outReasonLen, "%s", srvReason);
  return true;
}

static void sendCaptureResultOnline() {
  RemoteCaptureResult *res = (RemoteCaptureResult *)ps_malloc(sizeof(RemoteCaptureResult));
  if (!res) res = (RemoteCaptureResult *)malloc(sizeof(RemoteCaptureResult));
  if (!res) return;

  lockMutex();
  if (!captureResult.ready) {
    unlockMutex();
    free(res);
    return;
  }
  memcpy(res, &captureResult, sizeof(RemoteCaptureResult));
  captureResult.ready = false;
  unlockMutex();

  if (!ensureToken(true)) {
    free(res);
    return;
  }

  String reqId(res->requestId);
  bool resOk = res->ok;
  String json;
  {
    DynamicJsonDocument doc(4096);
    doc["ok"] = res->ok;
    doc["modality"] = (res->modality == BIO_PALM) ? "palm" : "face";
    if (res->ok) {
      doc["dim"] = res->dim;
      doc["quality"] = res->quality;
      doc["vector_b64"] = bioEncodeFloat32Base64(res->vector, res->dim);
    } else {
      doc["error_message"] = res->errorMsg[0] ? res->errorMsg : "Khong thu duoc mau hop le";
    }
    serializeJson(doc, json);
  }
  free(res);
  res = nullptr;

  String capPath = String("/device/capture/") + reqId + "/result";
  uint32_t sendT0 = millis();
  // Luon dung TLS sach cho ket qua chup mau de khong bi dinh socket keep-alive cua stream
  resetTlsClient();
  Reply reply = apiRequest("POST", capPath, json, true, true, nullptr, "", 5500, true);
  if (reply.status == 401 && ensureToken(true)) {
    reply = apiRequest("POST", capPath, json, true, true, nullptr, "", 5500, true);
  } else if (reply.status <= 0) {
    resetTlsClient();
    reply = apiRequest("POST", capPath, json, true, true, nullptr, "", 5500, true);
  }
  Serial.printf("[CAPTURE] Da gui ket qua %s (ok=%s) -> HTTP %d (%lums)\n",
                reqId.c_str(), resOk ? "true" : "false", reply.status,
                (unsigned long)(millis() - sendT0));
}

static void uploadStreamFrameIfDue() {
  if (!remoteStreamActive || !streamJpegBuf || !streamUploadBuf) return;
  uint32_t now = millis();
  if ((uint32_t)(now - lastStreamFrameUploadMs) < STREAM_FRAME_INTERVAL_MS) return;

  size_t copyLen = 0;

  if (streamMutex && xSemaphoreTake(streamMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (streamJpegLen > 0 && streamJpegLen <= MAX_STREAM_JPEG_BYTES) {
      memcpy(streamUploadBuf, streamJpegBuf, streamJpegLen);
      copyLen = streamJpegLen;
      streamJpegLen = 0;
    }
    xSemaphoreGive(streamMutex);
  }

  if (copyLen > 0) {
    lastStreamFrameUploadMs = millis();
    Reply reply = apiPostBinary("/device/stream/frame", streamUploadBuf, copyLen, "image/jpeg");
    if (reply.status != 200) {
      Serial.printf("[STREAM] Upload frame HTTP %d\n", reply.status);
    } else {
      StaticJsonDocument<512> streamRes;
      if (!deserializeJson(streamRes, reply.body)) {
        bool active = streamRes["stream_active"] | true;
        if (streamRes["cmd_seq"].is<unsigned long>()) {
          uint32_t srvSeq = (uint32_t)streamRes["cmd_seq"].as<unsigned long>();
          if (hasStreamCmdSeq && srvSeq != lastStreamCmdSeq) {
            streamNeedsCommandPoll = true;
          }
          lastStreamCmdSeq = srvSeq;
          hasStreamCmdSeq = true;
        }
        lockMutex();
        if (!active) remoteStreamActive = false;
        if (streamRes["capture_request"].is<JsonObject>()) {
          enqueueCaptureRequestFromJsonLocked(streamRes["capture_request"].as<JsonObject>());
        }
        unlockMutex();
      }
    }
  }
}

static bool parseApiUrlForWs(String &outHost, uint16_t &outPort, String &outWsPath) {
  String base(API_BASE_URL);
  base.trim();
  if (base.startsWith("https://")) {
    base.remove(0, 8);
    outPort = 443;
  } else if (base.startsWith("http://")) {
    base.remove(0, 7);
    outPort = 80;
  } else {
    return false;
  }
  int slashIdx = base.indexOf('/');
  String hostPort = (slashIdx >= 0) ? base.substring(0, slashIdx) : base;
  String basePath = (slashIdx >= 0) ? base.substring(slashIdx) : String("");
  while (basePath.endsWith("/")) basePath.remove(basePath.length() - 1);

  int colonIdx = hostPort.indexOf(':');
  if (colonIdx > 0) {
    outHost = hostPort.substring(0, colonIdx);
    long p = hostPort.substring(colonIdx + 1).toInt();
    if (p > 0 && p <= 65535) outPort = (uint16_t)p;
  } else {
    outHost = hostPort;
  }
  outWsPath = basePath + "/device/stream/ws";
  return outHost.length() > 0;
}

static void handleWsServerMessage(const String &msg) {
  StaticJsonDocument<512> doc;
  if (deserializeJson(doc, msg)) return;
  const char *type = doc["type"] | "";

  if (strcmp(type, "ack") == 0) {
    if (wsInFlight > 0) wsInFlight--;
    wsLastAckMs = millis();
  }

  if (strcmp(type, "ack") == 0 || strcmp(type, "ctrl") == 0) {
    bool active = doc["stream_active"] | true;
    if (doc["cmd_seq"].is<unsigned long>()) {
      uint32_t srvSeq = (uint32_t)doc["cmd_seq"].as<unsigned long>();
      if (hasStreamCmdSeq && srvSeq != lastStreamCmdSeq) {
        streamNeedsCommandPoll = true;
      }
      lastStreamCmdSeq = srvSeq;
      hasStreamCmdSeq = true;
    }
    lockMutex();
    if (!active) remoteStreamActive = false;
    if (doc["capture_request"].is<JsonObject>()) {
      enqueueCaptureRequestFromJsonLocked(doc["capture_request"].as<JsonObject>());
    }
    unlockMutex();
  }
}

static bool sendCaptureResultViaWs() {
  if (!wsStream.isConnected()) return false;
  RemoteCaptureResult *res = (RemoteCaptureResult *)ps_malloc(sizeof(RemoteCaptureResult));
  if (!res) res = (RemoteCaptureResult *)malloc(sizeof(RemoteCaptureResult));
  if (!res) return false;

  lockMutex();
  if (!captureResult.ready) {
    unlockMutex();
    free(res);
    return true;
  }
  memcpy(res, &captureResult, sizeof(RemoteCaptureResult));
  captureResult.ready = false;
  unlockMutex();

  String reqId(res->requestId);
  bool resOk = res->ok;
  String json;
  {
    DynamicJsonDocument doc(4096);
    doc["type"] = "capture_result";
    doc["request_id"] = reqId;
    doc["ok"] = res->ok;
    doc["modality"] = (res->modality == BIO_PALM) ? "palm" : "face";
    if (res->ok) {
      doc["dim"] = res->dim;
      doc["quality"] = res->quality;
      doc["vector_b64"] = bioEncodeFloat32Base64(res->vector, res->dim);
    } else {
      doc["error_message"] = res->errorMsg[0] ? res->errorMsg : "Khong thu duoc mau hop le";
    }
    serializeJson(doc, json);
  }

  uint32_t t0 = millis();
  bool sent = wsStream.sendText(json.c_str(), json.length());
  if (!sent) {
    // Khoi phuc lai captureResult de REST fallback gui tiep khong mat mau
    lockMutex();
    if (!captureResult.ready) {
      memcpy(&captureResult, res, sizeof(RemoteCaptureResult));
      captureResult.ready = true;
    }
    unlockMutex();
    free(res);
    return false;
  }

  free(res);
  Serial.printf("[CAPTURE] Da gui ket qua %s (ok=%s) qua WS (%lums)\n",
                reqId.c_str(), resOk ? "true" : "false", (unsigned long)(millis() - t0));
  return true;
}

// Task mang chay doc lap tren Core 0
static void networkTask(void *param) {
  (void)param;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttempt = millis();
  lastHeartbeat = millis() - HEARTBEAT_MS;
  lastCommandPoll = millis() - COMMAND_POLL_MS;
  lastSyncMs = millis() - SYNC_INTERVAL_MS;

  for (;;) {
    tickDoorAutoLock();
    tickWifiFailsafe();

    lockMutex();
    if (palmScanning && doorMode == DOOR_LOCKED) {
      digitalWrite(PIN_LED_XANH, ((millis() / 200) % 2) ? LED_ON_LEVEL : LED_OFF_LEVEL);
    }
    unlockMutex();

    if (WiFi.status() != WL_CONNECTED) {
      lockMutex();
      onlineReady = false;
      sharedClockReady = false;
      sharedTokenReady = false;
      remoteStreamActive = false;
      bool hasPending = pendingReport.pending;
      if (hasPending) {
        pendingReport.pending = false;
        pendingReport.onlineConfirmed = false;
        pendingReport.backendAllowed = false;
      }
      unlockMutex();

      wsStream.close();
      wsInFlight = 0;
      resetTlsClient();
      accessToken = "";
      clockReady = false;
      ntpStarted = false;

      if (hasPending && reportDoneSem) xSemaphoreGive(reportDoneSem);

      if (millis() - lastWifiAttempt >= WIFI_RETRY_MS) {
        lastWifiAttempt = millis();
        Serial.println("[WIFI] Dang thu ket noi lai Wi-Fi...");
        WiFi.disconnect(false);
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (!clockReady) {
      if (!ntpStarted) {
        configTime(0, 0, "pool.ntp.org", "time.google.com");
        ntpStarted = true;
        ntpStartMs = millis();
      }
      if (time(nullptr) >= 1760000000) {
        clockReady = true;
        lockMutex();
        sharedClockReady = true;
        unlockMutex();
        Serial.println("[NTP] Da dong bo thoi gian UTC.");
      } else {
        if (millis() - ntpStartMs >= 20000) ntpStarted = false;
        lockMutex();
        onlineReady = false;
        sharedClockReady = false;
        sharedTokenReady = false;
        bool hasPending = pendingReport.pending;
        if (hasPending) {
          pendingReport.pending = false;
          pendingReport.onlineConfirmed = false;
          pendingReport.backendAllowed = false;
        }
        unlockMutex();
        wsStream.close();
        wsInFlight = 0;
        resetTlsClient();
        if (hasPending && reportDoneSem) xSemaphoreGive(reportDoneSem);
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
    }

    if (!ensureToken()) {
      wsStream.close();
      wsInFlight = 0;
      lockMutex();
      onlineReady = false;
      sharedTokenReady = false;
      bool hasPending = pendingReport.pending;
      if (hasPending) {
        pendingReport.pending = false;
        pendingReport.onlineConfirmed = false;
        pendingReport.backendAllowed = false;
      }
      unlockMutex();
      if (hasPending && reportDoneSem) xSemaphoreGive(reportDoneSem);
      vTaskDelay(pdMS_TO_TICKS(150));
      continue;
    }

    lockMutex();
    onlineReady = true;
    sharedClockReady = true;
    sharedTokenReady = true;
    bool needInitialOrForcedSync = !cacheSyncedOnce || forceSyncNow;
    bool wasForceSync = forceSyncNow;
    forceSyncNow = false;
    bool hasPending = pendingReport.pending;
    bool hasCaptureRes = captureResult.ready;
    bool streamWantedNow = remoteStreamActive;
    bool dirtyDoorNow = doorStateDirty;
    char reqUserId[40] = {0};
    char reqSource[12] = {0};
    float reqConf = 0.0f;
    if (hasPending) {
      snprintf(reqUserId, sizeof(reqUserId), "%s", pendingReport.userId);
      snprintf(reqSource, sizeof(reqSource), "%s", pendingReport.eventSource);
      reqConf = pendingReport.confidence;
    }
    bool captureBusy = hasCaptureRes || captureJob.pending;
    unlockMutex();

    if (!streamWantedNow && wsStream.isConnected()) {
      wsStream.close();
      wsInFlight = 0;
      resetTlsClient();
    }

    if (streamWantedNow) {
      static uint32_t wsStatFrames = 0;
      static uint32_t wsStatStartMs = 0;
      bool needRestYield = hasPending || dirtyDoorNow || streamNeedsCommandPoll ||
                           wasForceSync || ((int32_t)(millis() - tokenUntil) >= 0);
      if (needRestYield && wsStream.isConnected()) {
        wsStream.close();
        wsInFlight = 0;
        resetTlsClient();
      } else if (!needRestYield) {
        if (!wsStream.isConnected() && !captureBusy && (int32_t)(millis() - wsRetryAfterMs) >= 0) {
          String wsHost, wsPath;
          uint16_t wsPort = 443;
          WiFiClientSecure *tls = ensureTlsClient(5);
          if (tls && parseApiUrlForWs(wsHost, wsPort, wsPath) &&
              wsStream.connect(*tls, wsHost.c_str(), wsPort, wsPath.c_str(), DEVICE_ID, accessToken.c_str())) {
            wsInFlight = 0;
            wsLastSendMs = 0;
            wsLastAckMs = millis();
            wsStatFrames = 0;
            wsStatStartMs = millis();
            Serial.println("[STREAM-WS] Da ket noi WebSocket nhi phan thanh cong!");
          } else {
            resetTlsClient();
            wsRetryAfterMs = millis() + 10000UL;
          }
        }

        if (wsStream.isConnected()) {
          String incoming;
          for (int i = 0; i < 6; i++) {
            WsPollResult pr = wsStream.pollIncoming(incoming);
            if (pr == WS_POLL_TEXT) {
              handleWsServerMessage(incoming);
            } else if (pr == WS_POLL_CLOSED || pr == WS_POLL_ERROR) {
              Serial.printf("[STREAM-WS] Mat ket noi (%d) -> ket noi lai\n", (int)pr);
              wsStream.close();
              wsInFlight = 0;
              resetTlsClient();
              break;
            } else {
              break;
            }
          }
        }

        if (wsStream.isConnected()) {
          lockMutex();
          bool resReady = captureResult.ready;
          bool jobPending = captureJob.pending;
          bool activeNow = remoteStreamActive;
          unlockMutex();

          if (!activeNow) {
            wsStream.close();
            wsInFlight = 0;
            resetTlsClient();
          } else {
            if (resReady) {
              if (!sendCaptureResultViaWs()) {
                wsStream.close();
                wsInFlight = 0;
                resetTlsClient();
              } else {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
              }
            }

            if (wsStream.isConnected() && !jobPending && !resReady &&
                wsInFlight < MAX_WS_IN_FLIGHT &&
                (uint32_t)(millis() - wsLastSendMs) >= WS_MIN_FRAME_INTERVAL_MS &&
                streamJpegBuf && streamUploadBuf) {
              size_t copyLen = 0;
              if (streamMutex && xSemaphoreTake(streamMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                if (streamJpegLen > 0 && streamJpegLen <= MAX_STREAM_JPEG_BYTES) {
                  memcpy(streamUploadBuf, streamJpegBuf, streamJpegLen);
                  copyLen = streamJpegLen;
                  streamJpegLen = 0;
                }
                xSemaphoreGive(streamMutex);
              }
              if (copyLen > 0) {
                wsLastSendMs = millis();
                if (wsStream.sendBinary(streamUploadBuf, copyLen)) {
                  wsInFlight++;
                  wsStatFrames++;
                  uint32_t statElapsed = millis() - wsStatStartMs;
                  if (statElapsed >= 5000) {
                    float fps = (float)wsStatFrames * 1000.0f / (float)statElapsed;
                    Serial.printf("[STREAM-WS] %.1f FPS | inFlight=%lu | InternalFree=%u\n",
                                  fps, (unsigned long)wsInFlight,
                                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
                    wsStatFrames = 0;
                    wsStatStartMs = millis();
                  }
                } else {
                  Serial.println("[STREAM-WS] Gui frame that bai -> dong WS");
                  wsStream.close();
                  wsInFlight = 0;
                  resetTlsClient();
                }
              }
            }

            if (wsStream.isConnected()) {
              if (wsInFlight > 0 && (uint32_t)(millis() - wsLastAckMs) > 6000) {
                Serial.println("[STREAM-WS] Mat phan hoi ACK -> ket noi lai");
                wsStream.close();
                wsInFlight = 0;
                resetTlsClient();
              } else {
                // Server tu cap nhat last_seen_at dinh ky khi nhan frame WS
                lastHeartbeat = millis();
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
              }
            }
          }
        }
      }
    }

    // Uu tien 0: Gui ket qua chup anh sinh trac cho Web ngay lap tuc
    if (hasCaptureRes) {
      sendCaptureResultOnline();
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }

    // Uu tien 1: Day stream frame neu Web dang xem truc tiep (tam nhuong socket neu dang chup mau)
    if (!captureBusy) {
      uploadStreamFrameIfDue();
    }

    // Neu vua nhan yeu cau chup tu Web hoac Core 1 da chup xong -> uu tien xu ly/gui ngay, bo qua tac vu phu
    lockMutex();
    bool captureStillBusy = captureJob.pending || captureResult.ready;
    unlockMutex();
    if (captureStillBusy) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    // Uu tien 2: Xac minh truy cap dong bo neu cache lan dau chua xong
    if (hasPending) {
      bool allowed = false;
      char srvReason[64] = {0};
      bool confirmed = sendAccessEventOnline(reqUserId, "allowed", reqSource, reqConf, nullptr,
                                             allowed, srvReason, sizeof(srvReason));
      lockMutex();
      pendingReport.pending = false;
      pendingReport.onlineConfirmed = confirmed;
      pendingReport.backendAllowed = allowed;
      snprintf(pendingReport.reason, sizeof(pendingReport.reason), "%s", srvReason);
      unlockMutex();
      if (reportDoneSem) xSemaphoreGive(reportDoneSem);
    }

    // Uu tien 3: Dong bo quyen, lockdown va vector 2 chieu
    static uint32_t lastForcedSyncTryMs = 0;
    static bool hasTriedInitialSync = false;
    if (needInitialOrForcedSync &&
        (wasForceSync || !hasTriedInitialSync || (millis() - lastForcedSyncTryMs >= 5000))) {
      hasTriedInitialSync = true;
      lastForcedSyncTryMs = millis();
      if (syncFromServer(!cacheSyncedOnce)) {
        lastSyncMs = millis();
      }
    }

    // Uu tien 4: Poll lenh dieu khien + trang thai stream/capture
    uint32_t now = millis();
    static uint32_t commandPollIntervalMs = 350;
    bool dueCommandPoll = remoteStreamActive
        ? (streamNeedsCommandPoll || (uint32_t)(now - lastCommandPoll) >= 12000)
        : ((uint32_t)(now - lastCommandPoll) >= commandPollIntervalMs);
    if (dueCommandPoll) {
      lockMutex();
      bool sharedBusy = pendingReport.pending || captureJob.pending || captureResult.ready ||
                        forceSyncNow || !cacheSyncedOnce || doorStateDirty || remoteStreamActive;
      unlockMutex();
      bool hasOtherWork =
          sharedBusy ||
          (accessEventQueue && uxQueueMessagesWaiting(accessEventQueue) > 0) ||
          ((uint32_t)(now - lastHeartbeat) >= HEARTBEAT_MS) ||
          ((uint32_t)(now - lastSyncMs) >= SYNC_INTERVAL_MS);

      uint32_t reqWaitMs = hasOtherWork ? 0 : 2500;
      uint32_t pollElapsedMs = 0;
      bool gotCommands = pollCommands(reqWaitMs, &pollElapsedMs);
      lastCommandPoll = millis();
      streamNeedsCommandPoll = false;

      if (gotCommands || (reqWaitMs > 0 && pollElapsedMs >= 800)) {
        commandPollIntervalMs = 20;
      } else {
        commandPollIntervalMs = (COMMAND_POLL_MS < 350) ? COMMAND_POLL_MS : 350;
      }
    }

    // Uu tien 5: Gui su kien nen
    bool moreQueuedEvents = false;
    if (accessEventQueue) {
      QueuedAccessEvent evItem;
      if (xQueueReceive(accessEventQueue, &evItem, 0) == pdTRUE) {
        if ((uint32_t)(millis() - evItem.queuedAtMs) <= 240000UL) {
          bool srvAllowed = false;
          char srvReason[64] = {0};
          const char *uArg = *evItem.userId ? evItem.userId : nullptr;
          const char *rArg = *evItem.reason ? evItem.reason : nullptr;
          bool confirmed = sendAccessEventOnline(uArg, evItem.decision, evItem.eventSource,
                                                 evItem.confidence, rArg,
                                                 srvAllowed, srvReason, sizeof(srvReason),
                                                 evItem.occurredAt);
          if (confirmed && strcmp(evItem.decision, "allowed") == 0 && !srvAllowed) {
            lockMutex();
            bool unlockedBio = (doorMode == DOOR_UNLOCKED_BIO);
            forceSyncNow = true;
            unlockMutex();
            if (unlockedBio) setDoorLocked("Thu hoi quyen / lockdown tu Backend");
          }
          tickDoorAutoLock();
        }
        moreQueuedEvents = (uxQueueMessagesWaiting(accessEventQueue) > 0);
      }
    }

    now = millis();
    lockMutex();
    bool dirty = doorStateDirty;
    doorStateDirty = false;
    unlockMutex();

    if (dirty || (now - lastHeartbeat >= HEARTBEAT_MS)) {
      if (!sendHeartbeat() && dirty) {
        lockMutex();
        doorStateDirty = true;
        unlockMutex();
      }
      lastHeartbeat = millis();
    }

    uint32_t syncIntervalEffective = remoteStreamActive ? (SYNC_INTERVAL_MS * 3UL) : SYNC_INTERVAL_MS;
    if (now - lastSyncMs >= syncIntervalEffective) {
      syncFromServer(false);
      lastSyncMs = millis();
    }

    vTaskDelay(pdMS_TO_TICKS(remoteStreamActive ? 5 : ((moreQueuedEvents || commandPollIntervalMs <= 25) ? 15 : 30)));
  }
}

// =====================================================================
//                       CAMERA & CHUAN BI KHUNG HINH
// =====================================================================
static void applyCameraQuality(int quality) {
  static int lastQuality = -1;
  if (quality == lastQuality) return;
  sensor_t *s = esp_camera_sensor_get();
  if (s && s->set_quality) {
    s->set_quality(s, quality);
    lastQuality = quality;
  }
}

static bool khoiTaoCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer   = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk  = XCLK_GPIO_NUM;
  c.pin_pclk  = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href  = HREF_GPIO_NUM;
  c.pin_sscb_sda = SIOD_GPIO_NUM;
  c.pin_sscb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn  = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size   = FRAMESIZE_QVGA; // 320x240
  c.jpeg_quality = 14;
  c.fb_count     = 2;
  c.fb_location  = CAMERA_FB_IN_PSRAM;
  c.grab_mode    = CAMERA_GRAB_LATEST;

  if (esp_camera_init(&c) != ESP_OK) return false;

  for (int i = 0; i < 5; i++) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);
    delay(40);
  }
  return true;
}

static void pushFrameToStreamBuffer(const camera_fb_t *fb) {
  if (!remoteStreamActive || !fb || !streamJpegBuf || fb->format != PIXFORMAT_JPEG) return;
  if (fb->len == 0 || fb->len > MAX_STREAM_JPEG_BYTES) return;
  if (streamMutex && xSemaphoreTake(streamMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
    memcpy(streamJpegBuf, fb->buf, fb->len);
    streamJpegLen = fb->len;
    xSemaphoreGive(streamMutex);
  }
}

static bool chupKhungStreamChiJpeg() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) return false;
  pushFrameToStreamBuffer(fb);
  esp_camera_fb_return(fb);
  return true;
}

static bool chupVaChuanBiKhung(int *outBgMad = nullptr, int *outFrameMad = nullptr,
                               int *outSkinPct = nullptr, int *outRoiMean = nullptr,
                               bool flushOld = false, bool *outFrameDiffValid = nullptr) {
  if (flushOld) {
    camera_fb_t *stale = esp_camera_fb_get();
    if (stale) esp_camera_fb_return(stale);
  }
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) return false;
  if (fb->width != CAM_W || fb->height != CAM_H) {
    esp_camera_fb_return(fb);
    return false;
  }
  pushFrameToStreamBuffer(fb);
  bool ok = fmt2rgb888(fb->buf, fb->len, fb->format, anhRgb);
  esp_camera_fb_return(fb);
  if (!ok) return false;

  int skinPixels = 0;
  uint32_t roiSum = 0;
  for (int gy = 0; gy < MOTION_H; gy++) {
    const uint8_t *row0 = anhRgb + ((size_t)(gy * 2) * CAM_W) * 3;
    const uint8_t *row1 = row0 + CAM_W * 3;
    const bool inRoiY = (gy >= MOTION_ROI_Y && gy < MOTION_ROI_Y + MOTION_ROI_SIDE);
    for (int gx = 0; gx < MOTION_W; gx++) {
      const uint8_t *p00 = row0 + gx * 6;
      const uint8_t *p01 = p00 + 3;
      const uint8_t *p10 = row1 + gx * 6;
      const uint8_t *p11 = p10 + 3;
      int b = (p00[0] + p01[0] + p10[0] + p11[0]) >> 2;
      int g = (p00[1] + p01[1] + p10[1] + p11[1]) >> 2;
      int r = (p00[2] + p01[2] + p10[2] + p11[2]) >> 2;
      int yVal = (77 * r + 150 * g + 29 * b + 128) >> 8;
      if (yVal < 0) yVal = 0; else if (yVal > 255) yVal = 255;
      gray160x120[gy * MOTION_W + gx] = (uint8_t)yVal;

      if (inRoiY && gx >= MOTION_ROI_X && gx < MOTION_ROI_X + MOTION_ROI_SIDE) {
        roiSum += (uint32_t)yVal;
        if (outSkinPct && yVal >= 35) {
          int cb = 128 + ((-43 * r - 85 * g + 128 * b + 128) >> 8);
          int cr = 128 + ((128 * r - 107 * g - 21 * b + 128) >> 8);
          if (cb >= 74 && cb <= 133 && cr >= 130 && cr <= 178) skinPixels++;
        }
      }
    }
  }
  if (outSkinPct) {
    *outSkinPct = (skinPixels * 100) / (MOTION_ROI_SIDE * MOTION_ROI_SIDE);
  }
  if (outRoiMean) {
    *outRoiMean = (int)(roiSum / (MOTION_ROI_SIDE * MOTION_ROI_SIDE));
  }

  int bgMad = 0;
  int frameMad = 0;
  const bool frameDiffValid = hasPrevGray;
  if (hasRefGray) {
    uint32_t diffSum = 0;
    for (int y = MOTION_ROI_Y; y < MOTION_ROI_Y + MOTION_ROI_SIDE; y++) {
      const int rowOff = y * MOTION_W;
      for (int x = MOTION_ROI_X; x < MOTION_ROI_X + MOTION_ROI_SIDE; x++) {
        int d = (int)gray160x120[rowOff + x] - (int)refGray160x120[rowOff + x];
        if (d < 0) d = -d;
        diffSum += (uint32_t)d;
      }
    }
    bgMad = (int)(diffSum / (MOTION_ROI_SIDE * MOTION_ROI_SIDE));
  } else {
    memcpy(refGray160x120, gray160x120, MOTION_W * MOTION_H);
    hasRefGray = true;
  }

  if (frameDiffValid) {
    uint32_t diffPrev = 0;
    for (int y = MOTION_ROI_Y; y < MOTION_ROI_Y + MOTION_ROI_SIDE; y++) {
      const int rowOff = y * MOTION_W;
      for (int x = MOTION_ROI_X; x < MOTION_ROI_X + MOTION_ROI_SIDE; x++) {
        int d = (int)gray160x120[rowOff + x] - (int)prevGray160x120[rowOff + x];
        if (d < 0) d = -d;
        diffPrev += (uint32_t)d;
      }
    }
    frameMad = (int)(diffPrev / (MOTION_ROI_SIDE * MOTION_ROI_SIDE));
  }
  memcpy(prevGray160x120, gray160x120, MOTION_W * MOTION_H);
  hasPrevGray = true;

  if (outBgMad) *outBgMad = bgMad;
  if (outFrameMad) *outFrameMad = frameMad;
  if (outFrameDiffValid) *outFrameDiffValid = frameDiffValid;
  return true;
}

static void capNhatNenTinh(bool epBuoc) {
  if (!hasRefGray || epBuoc) {
    memcpy(refGray160x120, gray160x120, MOTION_W * MOTION_H);
    hasRefGray = true;
    return;
  }
  for (int i = 0; i < MOTION_W * MOTION_H; i++) {
    refGray160x120[i] = (uint8_t)(((int)refGray160x120[i] * 3 + (int)gray160x120[i] + 2) >> 2);
  }
}

// =====================================================================
//                XAC MINH VOI BACKEND VA DIEU KHIEN CUA
// =====================================================================
static void guiSuKienTuChoi(const char *eventSource, const char *reason, float confidence, const char *userId = nullptr) {
  if (!REPORT_DENIED_EVENTS) return;
  queueAccessEvent(userId, "denied", eventSource, confidence, (reason && *reason) ? reason : "denied");
}

static void baoThatBai(const char *lyDo, float score) {
  lockMutex();
  if (doorMode != DOOR_LOCKED) {
    unlockMutex();
    return;
  }
  soLanSai++;
  int lanSaiHienTai = soLanSai;
  digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
  digitalWrite(PIN_LED_DO, LED_ON_LEVEL);
  trangThai = TT_THAT_BAI;
  mocThoiGian = millis();
  unlockMutex();

  ghiNhatKy(lyDo, score);
  Serial.printf("[DENY] That bai (%s) - sai %d/%d lan\n", lyDo, lanSaiHienTai, SO_LAN_SAI_TOI_DA);
}

static bool xacMinhVaMoKhoa(const char *kieuNhanDien, const char *eventSource,
                            const BioSlotInfo &matchedSlot, float confidence) {
  const char *userId = matchedSlot.userId;
  bool uuidHopLe = isValidUuid(userId);

  if (!isSystemOnline() || !uuidHopLe) {
    if (ALLOW_OFFLINE_LOCAL_UNLOCK) {
      Serial.printf("[OFFLINE] Cho phep mo cuc bo (%s - Slot: %s, score=%.2f)\n",
                    kieuNhanDien, matchedSlot.name, confidence);
      setDoorUnlocked(false, kieuNhanDien);
      soLanSai = 0;
      ghiNhatKy(kieuNhanDien, confidence);
      trangThai = TT_MO_KHOA;
      mocThoiGian = millis();
      if (uuidHopLe) queueAccessEvent(userId, "allowed", eventSource, confidence, nullptr);
      return true;
    }
    baoThatBai("offline_blocked", confidence);
    return false;
  }

  bool hasSyncedCache = false;
  bool cacheAllowed = false;
  const char *cacheDenyReason = nullptr;
  long cacheVer = -1;

  lockMutex();
  if (cacheSyncedOnce) {
    hasSyncedCache = true;
    bool expired = false;
    cacheAllowed = evaluateLocalCacheLocked(userId, time(nullptr), cacheDenyReason, expired);
    if (expired) forceSyncNow = true;
    cacheVer = sharedPermissionVersion;
  }
  unlockMutex();

  if (hasSyncedCache) {
    if (cacheAllowed) {
      Serial.printf("[CACHE] Mo cua tuc thi (%s - %s, conf=%.2f, ver=%ld)\n",
                    kieuNhanDien, matchedSlot.name, confidence, cacheVer);
      setDoorUnlocked(false, kieuNhanDien);
      soLanSai = 0;
      ghiNhatKy(kieuNhanDien, confidence);
      trangThai = TT_MO_KHOA;
      mocThoiGian = millis();
      queueAccessEvent(userId, "allowed", eventSource, confidence, nullptr);
      return true;
    } else {
      const char *lyDoTuChoi = (cacheDenyReason && *cacheDenyReason) ? cacheDenyReason : "denied";
      Serial.printf("[CACHE] TU CHOI (%s, ly do=%s, ver=%ld)\n", kieuNhanDien, lyDoTuChoi, cacheVer);
      queueAccessEvent(userId, "denied", eventSource, confidence, lyDoTuChoi);
      baoThatBai(lyDoTuChoi, confidence);
      return false;
    }
  }

  while (xSemaphoreTake(reportDoneSem, 0) == pdTRUE) {}
  lockMutex();
  pendingReport.pending = true;
  pendingReport.onlineConfirmed = false;
  pendingReport.backendAllowed = false;
  snprintf(pendingReport.userId, sizeof(pendingReport.userId), "%s", userId);
  snprintf(pendingReport.eventSource, sizeof(pendingReport.eventSource), "%s", eventSource);
  pendingReport.reason[0] = '\0';
  pendingReport.confidence = constrain(confidence, 0.0f, 1.0f);
  forceSyncNow = true;
  unlockMutex();

  esp_task_wdt_reset();
  bool signaled = (xSemaphoreTake(reportDoneSem, pdMS_TO_TICKS(25000)) == pdTRUE);
  esp_task_wdt_reset();

  if (isDoorUnlocked()) {
    trangThai = TT_MO_KHOA;
    return true;
  }

  bool onlineConfirmed = false;
  bool backendAllowed = false;
  char srvReason[64] = {0};
  if (signaled) {
    lockMutex();
    onlineConfirmed = pendingReport.onlineConfirmed;
    backendAllowed = pendingReport.backendAllowed;
    snprintf(srvReason, sizeof(srvReason), "%s", pendingReport.reason);
    unlockMutex();
  }

  if (onlineConfirmed) {
    if (backendAllowed) {
      setDoorUnlocked(false, kieuNhanDien);
      soLanSai = 0;
      ghiNhatKy(kieuNhanDien, confidence);
      trangThai = TT_MO_KHOA;
      mocThoiGian = millis();
      return true;
    }
    baoThatBai(*srvReason ? srvReason : "backend_denied", confidence);
    return false;
  }

  if (ALLOW_OFFLINE_LOCAL_UNLOCK) {
    setDoorUnlocked(false, kieuNhanDien);
    soLanSai = 0;
    ghiNhatKy(kieuNhanDien, confidence);
    trangThai = TT_MO_KHOA;
    mocThoiGian = millis();
    return true;
  }
  baoThatBai("backend_timeout", confidence);
  return false;
}

// =====================================================================
//                   XU LY YEU CAU CHUP MAU TU WEB
// =====================================================================
static void xuLyRemoteCaptureJob() {
  if (!loopCapTmp) return;
  RemoteCaptureJob job{};
  lockMutex();
  if (!captureJob.pending) {
    unlockMutex();
    return;
  }
  memcpy(&job, &captureJob, sizeof(RemoteCaptureJob));
  captureJob.pending = false;
  unlockMutex();

  memset(loopCapTmp, 0, sizeof(RemoteCaptureResult));
  loopCapTmp->ready = true;
  loopCapTmp->modality = job.modality;
  snprintf(loopCapTmp->requestId, sizeof(loopCapTmp->requestId), "%s", job.requestId);

  uint32_t capT0 = millis();
  datFlash(FLASH_DUTY);
  applyCameraQuality(12);
  delay(60);
  // Xa 2 frame cu trong DMA fb_count=2 de dam bao anh chup dung chat luong 12 moi nhat
  for (int i = 0; i < 2; i++) {
    camera_fb_t *stale = esp_camera_fb_get();
    if (stale) esp_camera_fb_return(stale);
  }
  bool capOk = chupVaChuanBiKhung(nullptr, nullptr, nullptr, nullptr, false);
  datFlash(0);

  if (!capOk) {
    loopCapTmp->ok = false;
    snprintf(loopCapTmp->errorMsg, sizeof(loopCapTmp->errorMsg), "Khong doc duoc khung hinh camera");
  } else if (job.modality == BIO_FACE) {
    loopCapTmp->ok = bioEngine.extractFaceVector(anhRgb, CAM_W, CAM_H,
                                                 loopCapTmp->vector, loopCapTmp->dim, loopCapTmp->quality,
                                                 loopCapTmp->errorMsg, sizeof(loopCapTmp->errorMsg));
  } else {
    loopCapTmp->ok = bioEngine.extractPalmVector(anhRgb, CAM_W, CAM_H, true,
                                                 loopCapTmp->vector, loopCapTmp->dim, loopCapTmp->quality,
                                                 loopCapTmp->errorMsg, sizeof(loopCapTmp->errorMsg));
  }

  lockMutex();
  memcpy(&captureResult, loopCapTmp, sizeof(RemoteCaptureResult));
  unlockMutex();

  Serial.printf("[CAPTURE] Hoan tat %s (%lums): ok=%s dim=%u qual=%.2f %s\n",
                job.modality == BIO_PALM ? "PALM" : "FACE",
                (unsigned long)(millis() - capT0),
                loopCapTmp->ok ? "YES" : "NO", loopCapTmp->dim, loopCapTmp->quality,
                loopCapTmp->ok ? "" : loopCapTmp->errorMsg);
}

// =====================================================================
//                         LENH SERIAL MONITOR
// =====================================================================
static void inTroGiupSerial() {
  Serial.println("------ LENH SERIAL MONITOR ------");
  Serial.println("enroll <slot 0..4> <face|palm> [ten] : Dang ky offline (0=Chu nha, 1..4=Nguoi nha)");
  Serial.println("del <slot 0..4>                     : Xoa 1 slot khoi bo nho");
  Serial.println("v / list                            : Xem 5 slot sinh trac hoc");
  Serial.println("u / unlock                          : Mo cua 5s & tam bat sinh trac khi mat Wi-Fi");
  Serial.println("s                                   : Dong bo ngay voi Web/Backend");
  Serial.println("f / p                               : Test nhan dien khuon mat / long ban tay");
  Serial.println("a                                   : Bat/tat che do tu dong quet");
  Serial.println("r                                   : Dat lai nen tinh");
  Serial.println("t                                   : Bat/tat che do thu lien tuc");
  Serial.println("i                                   : Xem trang thai he thong & failsafe");
  Serial.println("l / x                               : Xem / xoa nhat ky NVS");
  Serial.println("---------------------------------");
}

static void inTrangThaiHeThong() {
  lockMutex();
  bool ntpOk = sharedClockReady;
  bool tokOk = sharedTokenReady;
  bool onlOk = onlineReady;
  long syncVer = sharedPermissionVersion;
  bool cacheOk = cacheSyncedOnce;
  bool lockedRem = bioLockedRemote;
  bool fsActive = offlineFailsafeActive;
  bool serOver = localSerialOverride;
  uint32_t lostSince = wifiLostSinceMs;
  bool streaming = remoteStreamActive;
  const char *doorStr = (doorMode == DOOR_LOCKED) ? "locked" : "unlocked";
  unlockMutex();

  uint32_t offlineElapsedS = (lostSince > 0) ? ((millis() - lostSince) / 1000UL) : 0;
  uint32_t failsafeTotalS = OFFLINE_LOCKDOWN_FAILSAFE_MS / 1000UL;

  Serial.println("------ TRANG THAI HE THONG ------");
  Serial.printf("WiFi=%s | IP=%s | NTP=%s | Token=%s | Online=%s | Stream=%s\n",
                WiFi.status() == WL_CONNECTED ? "OK" : "OFF",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "-",
                ntpOk ? "OK" : "NO",
                tokOk ? "OK" : "NO",
                onlOk ? "YES" : "NO",
                streaming ? "LIVE" : "IDLE");
  Serial.printf("Door=%s | BioLockWeb=%s | Failsafe=%s (%lus/%lus) | SerialOverride=%s\n",
                doorStr,
                lockedRem ? "LOCKED" : "ENABLED",
                fsActive ? "ACTIVE" : "OFF",
                (unsigned long)offlineElapsedS,
                (unsigned long)failsafeTotalS,
                serOver ? "ON" : "OFF");
  Serial.printf("Cache=%s | SyncVer=%ld | FreeHeap=%u | InternalFree=%u | FreePSRAM=%u | StackMinFree=%u | LastAI=%lums\n",
                cacheOk ? "OK" : "WAIT",
                syncVer,
                (unsigned)ESP.getFreeHeap(),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)uxTaskGetStackHighWaterMark(NULL),
                (unsigned long)lastBioLatencyMs);
  Serial.printf("Nguong: Mat=%.2f | Tay=%.2f | esp-dl detector=%d | S8=%d\n",
                NGUONG_KHUON_MAT, NGUONG_BAN_TAY,
                bioEngine.isEspDlDetectorAvailable() ? 1 : 0,
                bioEngine.isEspDlFaceS8Available() ? 1 : 0);
  bioStore.printSlotsSummary();
}

static void thucHienDangKySerial(int slotIdx, BioModality mod, const char *name) {
  if (!loopVecBuf) {
    Serial.println("[SERIAL-ENROLL] Buffer vector chua san sang.");
    return;
  }
  if (slotIdx < 0 || slotIdx >= MAX_BIO_SLOTS) {
    Serial.println("[SERIAL-ENROLL] Slot phai tu 0 den 4 (0=Chu nha, 1..4=Nguoi nha).");
    return;
  }
  Serial.printf("[SERIAL-ENROLL] Chuan bi chup %s vao Slot %d (%s)...\n",
                mod == BIO_PALM ? "LONG BAN TAY" : "KHUON MAT",
                slotIdx, (name && *name) ? name : "Mac dinh");
  datFlash(FLASH_DUTY);
  applyCameraQuality(12);
  delay(200);
  esp_task_wdt_reset();

  bool gotFrame = chupVaChuanBiKhung(nullptr, nullptr, nullptr, nullptr, true);
  datFlash(0);
  if (!gotFrame) {
    Serial.println("[SERIAL-ENROLL] Loi chup anh tu camera.");
    return;
  }

  uint16_t dim = 0;
  float quality = 0.0f;
  char errMsg[96] = {0};

  bool ok = (mod == BIO_FACE)
    ? bioEngine.extractFaceVector(anhRgb, CAM_W, CAM_H, loopVecBuf, dim, quality, errMsg, sizeof(errMsg))
    : bioEngine.extractPalmVector(anhRgb, CAM_W, CAM_H, true, loopVecBuf, dim, quality, errMsg, sizeof(errMsg));

  if (!ok) {
    Serial.printf("[SERIAL-ENROLL] That bai: %s\n", errMsg);
    return;
  }

  int count = 0;
  if (bioStore.addSample(slotIdx, mod, loopVecBuf, dim, name, true, &count)) {
    Serial.printf("[SERIAL-ENROLL] Thanh cong! Slot %d hien co %d/%d mau %s (chat luong=%.0f%%, danh dau cho dong bo Web).\n",
                  slotIdx, count, MAX_SAMPLES_PER_MODALITY,
                  mod == BIO_PALM ? "tay" : "mat", quality * 100.0f);
  } else {
    Serial.println("[SERIAL-ENROLL] Loi luu vao LittleFS!");
  }
}

static void xuLyDongLenhSerial(const String &rawLine) {
  String line = rawLine;
  line.trim();
  if (!line.length()) return;

  if (line.length() == 1) {
    char ch = (char)tolower((unsigned char)line[0]);
    if (ch == 't') {
      cheDoThu = !cheDoThu;
      datFlash(cheDoThu ? FLASH_DUTY : 0);
      Serial.printf("[TEST] Che do THU: %s\n", cheDoThu ? "BAT" : "TAT");
    } else if (ch == 'a') {
      autoScanEnabled = !autoScanEnabled;
      staticBgTicks = 0;
      hasPrevGray = false;
      Serial.printf("[SCAN] Tu dong quet: %s\n", autoScanEnabled ? "BAT" : "TAM TAT");
    } else if (ch == 'r') {
      hasRefGray = false;
      hasPrevGray = false;
      staticBgTicks = 0;
      Serial.println("[SCAN] Da dat lai nen tinh.");
    } else if (ch == 'p') {
      forcePalmTest = true;
    } else if (ch == 'f') {
      forceFaceTest = true;
    } else if (ch == 's') {
      lockMutex();
      forceSyncNow = true;
      unlockMutex();
      Serial.println("[SYNC] Da yeu cau dong bo ngay voi Backend.");
    } else if (ch == 'v') {
      bioStore.printSlotsSummary();
    } else if (ch == 'u') {
      lockMutex();
      if (bioLockedRemote) localSerialOverride = true;
      unlockMutex();
      setDoorUnlocked(false, "Serial local unlock");
      Serial.println("[SERIAL] Da mo cua 5s (tam bat sinh trac cho den khi co Wi-Fi).");
    } else if (ch == 'l') {
      inNhatKy();
    } else if (ch == 'x') {
      xoaNhatKy();
    } else if (ch == 'i') {
      inTrangThaiHeThong();
    } else if (ch == 'h' || ch == '?') {
      inTroGiupSerial();
    } else if (ch == 'e') {
      Serial.println("Cu phap: enroll <slot 0..4> <face|palm> [Ten nguoi]");
    }
    return;
  }

  String lower = line;
  lower.toLowerCase();
  if (lower == "help") {
    inTroGiupSerial();
  } else if (lower == "list") {
    bioStore.printSlotsSummary();
  } else if (lower == "unlock") {
    lockMutex();
    if (bioLockedRemote) localSerialOverride = true;
    unlockMutex();
    setDoorUnlocked(false, "Serial unlock");
  } else if (lower == "lock") {
    setDoorLocked("Serial lock");
  } else if (lower.startsWith("del ")) {
    int slotIdx = line.substring(4).toInt();
    if (bioStore.clearSlot(slotIdx, true)) {
      Serial.printf("[SERIAL] Da xoa Slot %d.\n", slotIdx);
    } else {
      Serial.println("[SERIAL] Slot khong hop le (0..4).");
    }
  } else if (lower.startsWith("enroll ")) {
    String rest = line.substring(7);
    rest.trim();
    int sp1 = rest.indexOf(' ');
    if (sp1 < 0) {
      Serial.println("Cu phap: enroll <slot 0..4> <face|palm> [Ten nguoi]");
      return;
    }
    int slotIdx = rest.substring(0, sp1).toInt();
    String afterSlot = rest.substring(sp1 + 1);
    afterSlot.trim();
    int sp2 = afterSlot.indexOf(' ');
    String modToken = (sp2 < 0) ? afterSlot : afterSlot.substring(0, sp2);
    modToken.toLowerCase();
    String nameToken = (sp2 < 0) ? "" : afterSlot.substring(sp2 + 1);
    nameToken.trim();

    if (modToken != "face" && modToken != "palm") {
      Serial.println("Loai sinh trac phai la 'face' hoac 'palm'.");
      return;
    }
    thucHienDangKySerial(slotIdx, modToken == "palm" ? BIO_PALM : BIO_FACE, nameToken.c_str());
  } else {
    Serial.printf("[SERIAL] Khong hieu lenh \"%s\". Go 'h' de xem huong dan.\n", line.c_str());
  }
}

static void docLenhSerial() {
  static String serialBuf;
  static uint32_t lastCharMs = 0;

  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch == '\r' || ch == '\n') {
      if (serialBuf.length()) {
        String cmd = serialBuf;
        serialBuf = "";
        xuLyDongLenhSerial(cmd);
      }
    } else {
      serialBuf += ch;
      lastCharMs = millis();
      if (serialBuf.length() > 160) serialBuf = "";
    }
  }

  // Ho tro che do "No line ending" trong Serial Monitor neu khong go them ky tu sau 250ms
  if (serialBuf.length() == 1 && (uint32_t)(millis() - lastCharMs) >= 250) {
    String cmd = serialBuf;
    serialBuf = "";
    xuLyDongLenhSerial(cmd);
  }
}

// =====================================================================
//                              SETUP / LOOP
// =====================================================================
void setup() {
  digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);
  pinMode(PIN_KHOA, OUTPUT);
  digitalWrite(PIN_KHOA, DOOR_LOCK_LEVEL);

  pinMode(PIN_LED_XANH, OUTPUT);
  digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
  pinMode(PIN_LED_DO, OUTPUT);
  digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
  datFlash(0);

  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== KHOA CUA ESP32-CAM v3.0: VECTOR FACE/PALM + LIVE STREAM + WEB ===");

  Preferences pref;
  pref.begin("khoacua", false);
  soLanKhoiDong = pref.getUInt("boot", 0) + 1;
  pref.putUInt("boot", soLanKhoiDong);
  pref.end();

  prefsDoor.begin("door", false);
  bioLockedRemote = prefsDoor.getBool("bio_lock", false);

  stateMutex = xSemaphoreCreateMutex();
  streamMutex = xSemaphoreCreateMutex();
  reportDoneSem = xSemaphoreCreateBinary();
  accessEventQueue = xQueueCreate(8, sizeof(QueuedAccessEvent));

  if (!psramFound()) dungLai("[LOI] Khong thay PSRAM: hay bat Tools > PSRAM > Enabled", false);

  if (!bioStore.init()) {
    Serial.println("[CANH BAO] Khoi tao LittleFS gap loi, se thu tiep trong PSRAM.");
  }
  if (!bioEngine.init()) {
    dungLai("[LOI] Khong du PSRAM cho biometric engine.", true);
  }

  anhRgb = (uint8_t *)ps_malloc(CAM_W * CAM_H * 3);
  gray160x120 = (uint8_t *)ps_malloc(MOTION_W * MOTION_H);
  refGray160x120 = (uint8_t *)ps_malloc(MOTION_W * MOTION_H);
  prevGray160x120 = (uint8_t *)ps_malloc(MOTION_W * MOTION_H);
  streamJpegBuf = (uint8_t *)ps_malloc(MAX_STREAM_JPEG_BYTES);
  streamUploadBuf = (uint8_t *)ps_malloc(MAX_STREAM_JPEG_BYTES);
  loopVecBuf = (float *)ps_malloc(sizeof(float) * MAX_FACE_VEC_DIM);
  loopCapTmp = (RemoteCaptureResult *)ps_malloc(sizeof(RemoteCaptureResult));
  if (!anhRgb || !gray160x120 || !refGray160x120 || !prevGray160x120 || !streamJpegBuf ||
      !streamUploadBuf || !loopVecBuf || !loopCapTmp) {
    dungLai("[LOI] Khong cap phat duoc bo dem anh trong PSRAM", true);
  }

  if (!khoiTaoCamera()) {
    dungLai("[LOI] Khoi tao camera that bai (kiem tra cap camera va nguon 5V)", true);
  }
  chupVaChuanBiKhung(nullptr, nullptr);
  capNhatNenTinh(true);

  configurationReady = configured();
  if (!configurationReady) {
    Serial.println("[CONFIG] Cau hinh Wi-Fi/API/DEVICE chua hop le -> chi chay che do cuc bo.");
  } else {
    xTaskCreatePinnedToCore(networkTask, "net_task", 12 * 1024, nullptr, 2, &networkTaskHandle, 0);
  }

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cauHinhWdt = {
    .timeout_ms = (uint32_t)WDT_TIMEOUT_S * 1000,
    .idle_core_mask = 0,
    .trigger_panic = true
  };
  esp_task_wdt_reconfigure(&cauHinhWdt);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(NULL);

  Serial.printf("[READY] Boot #%u | Slots=%d | Nguong mat=%.2f | Nguong tay=%.2f\n",
                (unsigned)soLanKhoiDong, bioStore.getOccupiedCount(), NGUONG_KHUON_MAT, NGUONG_BAN_TAY);
  inTrangThaiHeThong();
  inTroGiupSerial();
  ghiNhatKy("khoi_dong", 1.0f);
}

void loop() {
  esp_task_wdt_reset();
  tickDoorAutoLock();
  tickWifiFailsafe();
  docLenhSerial();

  // Uu tien cao nhat: Xu ly yeu cau chup mau tu Web neu co
  xuLyRemoteCaptureJob();

  // Dong bo chat luong JPEG dong: 28 (~4KB) khi stream de FPS muot, 12 khi quet/chup
  applyCameraQuality(remoteStreamActive ? 28 : 12);

  // Dong bo trang thai cua tu Web
  if (isDoorUnlocked()) {
    if (trangThai != TT_MO_KHOA) {
      trangThai = TT_MO_KHOA;
      mocThoiGian = millis();
    }
  } else if (trangThai == TT_MO_KHOA) {
    trangThai = TT_CHO;
    mocThoiGian = millis();
    postUnlockUntilMs = millis() + POST_UNLOCK_SETTLE_MS;
    staticBgTicks = 0;
    hasPrevGray = false;
    digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
  }

  // Test thu cong qua Serial ('f' = face, 'p' = palm)
  if ((forcePalmTest || forceFaceTest) && loopVecBuf) {
    if (chupVaChuanBiKhung(nullptr, nullptr, nullptr, nullptr, true)) {
      uint16_t dim = 0;
      float qual = 0.0f;
      char err[96] = {0};

      if (forceFaceTest) {
        if (bioEngine.extractFaceVector(anhRgb, CAM_W, CAM_H, loopVecBuf, dim, qual, err, sizeof(err))) {
          BioMatchResult m{};
          bioStore.match(BIO_FACE, loopVecBuf, dim, NGUONG_KHUON_MAT, m);
          BioSlotInfo s{};
          if (m.slotIndex >= 0) bioStore.getSlotInfo(m.slotIndex, s);
          Serial.printf("[TEST-FACE] matched=%s slot=%d (%s) score=%.4f (nguong=%.2f) qual=%.2f\n",
                        m.matched ? "YES" : "NO", m.slotIndex,
                        m.slotIndex >= 0 ? s.name : "-", m.score, NGUONG_KHUON_MAT, qual);
        } else {
          Serial.printf("[TEST-FACE] %s\n", err);
        }
      }
      if (forcePalmTest) {
        if (bioEngine.extractPalmVector(anhRgb, CAM_W, CAM_H, false, loopVecBuf, dim, qual, err, sizeof(err))) {
          BioMatchResult m{};
          bioStore.match(BIO_PALM, loopVecBuf, dim, NGUONG_BAN_TAY, m);
          BioSlotInfo s{};
          if (m.slotIndex >= 0) bioStore.getSlotInfo(m.slotIndex, s);
          Serial.printf("[TEST-PALM] matched=%s slot=%d (%s) score=%.4f (nguong=%.2f) qual=%.2f\n",
                        m.matched ? "YES" : "NO", m.slotIndex,
                        m.slotIndex >= 0 ? s.name : "-", m.score, NGUONG_BAN_TAY, qual);
        } else {
          Serial.printf("[TEST-PALM] %s\n", err);
        }
      }
    }
    forcePalmTest = false;
    forceFaceTest = false;
  }

  uint32_t daQua = millis() - mocThoiGian;

  switch (trangThai) {
    case TT_MO_KHOA:
      digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
      digitalWrite(PIN_LED_XANH, LED_ON_LEVEL);
      if (remoteStreamActive) chupKhungStreamChiJpeg();
      delay(remoteStreamActive ? 15 : 40);
      break;

    case TT_THAT_BAI:
      digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
      digitalWrite(PIN_LED_DO, LED_ON_LEVEL);
      if (remoteStreamActive) chupKhungStreamChiJpeg();
      if (daQua >= THOI_GIAN_BAO_LOI_MS) {
        digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
        hasPrevGray = false;
        staticBgTicks = 0;
        if (soLanSai >= SO_LAN_SAI_TOI_DA) {
          Serial.println("[LOCKOUT] Sai qua nhieu lan: TAM KHOA 60 giay.");
          ghiNhatKy("tam_khoa", 0.0f);
          trangThai = TT_TAM_KHOA;
          mocThoiGian = millis();
        } else {
          trangThai = TT_CHO;
          mocThoiGian = millis();
        }
      }
      delay(remoteStreamActive ? 15 : 40);
      break;

    case TT_TAM_KHOA:
      digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
      digitalWrite(PIN_LED_DO, ((millis() / 500) % 2) ? LED_ON_LEVEL : LED_OFF_LEVEL);
      if (remoteStreamActive) chupKhungStreamChiJpeg();
      if (daQua >= THOI_GIAN_TAM_KHOA_MS) {
        soLanSai = 0;
        hasPrevGray = false;
        staticBgTicks = 0;
        digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);
        Serial.println("[LOCKOUT] Het thoi gian tam khoa.");
        trangThai = TT_CHO;
        mocThoiGian = millis();
      }
      delay(remoteStreamActive ? 15 : 60);
      break;

    case TT_CHO: {
      digitalWrite(PIN_LED_DO, LED_OFF_LEVEL);

      if (!isBiometricAllowedNow()) {
        // Dang bi vo hieu hoa tu Web -> giu stream neu Web xem, KHONG quet sinh trac
        if (remoteStreamActive) chupKhungStreamChiJpeg();
        delay(remoteStreamActive ? 15 : 180);
        break;
      }

      if (cheDoThu && loopVecBuf) {
        if (chupVaChuanBiKhung(nullptr, nullptr, nullptr, nullptr, true)) {
          uint16_t dim = 0;
          float qual = 0.0f;
          char err[96] = {0};
          if (bioEngine.extractFaceVector(anhRgb, CAM_W, CAM_H, loopVecBuf, dim, qual, err, sizeof(err))) {
            BioMatchResult m{};
            bioStore.match(BIO_FACE, loopVecBuf, dim, NGUONG_KHUON_MAT, m);
            Serial.printf("[THU-FACE] slot=%d score=%.3f\n", m.slotIndex, m.score);
          }
          if (bioEngine.extractPalmVector(anhRgb, CAM_W, CAM_H, false, loopVecBuf, dim, qual, err, sizeof(err))) {
            BioMatchResult m{};
            bioStore.match(BIO_PALM, loopVecBuf, dim, NGUONG_BAN_TAY, m);
            Serial.printf("[THU-PALM] slot=%d score=%.3f\n", m.slotIndex, m.score);
          }
        }
        delay(200);
        break;
      }

      if (!autoScanEnabled) {
        if (remoteStreamActive) chupKhungStreamChiJpeg();
        delay(remoteStreamActive ? 15 : 80);
        break;
      }

      if ((int32_t)(millis() - postUnlockUntilMs) < 0) {
        if (remoteStreamActive) chupKhungStreamChiJpeg();
        delay(remoteStreamActive ? 15 : 50);
        break;
      }

      // Khi dang xem Live Stream: tam dung quet sinh trac tu dong de giu FPS toi da va tranh spam unknown_palm/face
      if (remoteStreamActive) {
        chupKhungStreamChiJpeg();
        delay(5);
        break;
      }

      int bgMad = 0, frameMad = 0, skinPct = 0, roiMean = 0;
      bool frameDiffValid = false;
      const bool hasFaceDb = bioStore.hasSamples(BIO_FACE);
      const bool hasPalmDb = bioStore.hasSamples(BIO_PALM);

      if (!chupVaChuanBiKhung(&bgMad, &frameMad, &skinPct, &roiMean, false, &frameDiffValid)) {
        delay(100);
        break;
      }

      if (bgMad < NGUONG_CHUYEN_DONG_ROI) {
        staticBgTicks = 0;
        digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
        if (frameDiffValid && frameMad <= 3 && bgMad < 10) {
          capNhatNenTinh(false);
        }
        delay(remoteStreamActive ? 30 : SCAN_IDLE_DELAY_MS);
        break;
      }

      if (frameMad >= NGUONG_CHUYEN_DONG_KHUNG) {
        // Doi tuong dang dua vao khung -> cho nhe cho het mo chuyen dong
        delay(180);
        esp_task_wdt_reset();
        if (!chupVaChuanBiKhung(&bgMad, &frameMad, &skinPct, &roiMean, true)) {
          delay(80);
          break;
        }
        if (bgMad < NGUONG_CHUYEN_DONG_ROI) break;
      }

      if (roiMean < 18 || roiMean > 245) {
        delay(SCAN_IDLE_DELAY_MS);
        break;
      }

      if ((!hasFaceDb && !hasPalmDb) || !loopVecBuf) {
        delay(SCAN_IDLE_DELAY_MS);
        break;
      }

      uint32_t t0 = millis();
      uint16_t dim = 0;
      float qual = 0.0f;
      char err[96] = {0};

      // 1. Thu phat hien & nhan dien khuon mat truoc
      bool detectedFace = false;
      if (hasFaceDb && bioEngine.extractFaceVector(anhRgb, CAM_W, CAM_H, loopVecBuf, dim, qual, err, sizeof(err))) {
        detectedFace = true;
        lastBioLatencyMs = millis() - t0;
        BioMatchResult m{};
        bioStore.match(BIO_FACE, loopVecBuf, dim, NGUONG_KHUON_MAT, m);
        if (m.matched && m.slotIndex >= 0) {
          BioSlotInfo slotInfo{};
          bioStore.getSlotInfo(m.slotIndex, slotInfo);
          Serial.printf("[FACE] Khop Slot %d (%s) score=%.3f (%lums)\n",
                        m.slotIndex, slotInfo.name, m.score, (unsigned long)lastBioLatencyMs);
          xacMinhVaMoKhoa("face_match", "face", slotInfo, m.score);
          break;
        } else {
          Serial.printf("[FACE] Nguoi la (bestScore=%.3f < %.2f)\n", m.score, NGUONG_KHUON_MAT);
          guiSuKienTuChoi("face", "unknown_face", m.score);
          baoThatBai("unknown_face", m.score);
          break;
        }
      }

      // 2. Neu khong thay mat va co dau hieu mau da ban tay -> kiem tra long ban tay
      if (!detectedFace && hasPalmDb && skinPct >= NGUONG_MAU_DA_ROI) {
        lockMutex();
        palmScanning = true;
        unlockMutex();
        datFlash(FLASH_DUTY);

        bool palmExtracted = bioEngine.extractPalmVector(anhRgb, CAM_W, CAM_H, false,
                                                         loopVecBuf, dim, qual, err, sizeof(err));
        datFlash(0);
        lockMutex();
        palmScanning = false;
        if (doorMode == DOOR_LOCKED) digitalWrite(PIN_LED_XANH, LED_OFF_LEVEL);
        unlockMutex();

        if (palmExtracted) {
          lastBioLatencyMs = millis() - t0;
          BioMatchResult m{};
          bioStore.match(BIO_PALM, loopVecBuf, dim, NGUONG_BAN_TAY, m);
          if (m.matched && m.slotIndex >= 0) {
            BioSlotInfo slotInfo{};
            bioStore.getSlotInfo(m.slotIndex, slotInfo);
            Serial.printf("[PALM] Khop Slot %d (%s) score=%.3f (%lums)\n",
                          m.slotIndex, slotInfo.name, m.score, (unsigned long)lastBioLatencyMs);
            xacMinhVaMoKhoa("palm_match", "palm", slotInfo, m.score);
            break;
          } else {
            Serial.printf("[PALM] Khong khop (bestScore=%.3f < %.2f)\n", m.score, NGUONG_BAN_TAY);
            guiSuKienTuChoi("palm", "unknown_palm", m.score);
            baoThatBai("unknown_palm", m.score);
            break;
          }
        }
      }

      // Neu canh dung yen nhieu lan khong co mat hay tay -> cap nhat nen tinh
      if (!detectedFace && skinPct < NGUONG_MAU_DA_ROI && frameMad < NGUONG_CHUYEN_DONG_KHUNG) {
        staticBgTicks++;
        if (staticBgTicks >= 4) {
          capNhatNenTinh(true);
          staticBgTicks = 0;
        }
      } else {
        staticBgTicks = 0;
      }

      delay(remoteStreamActive ? 90 : SCAN_IDLE_DELAY_MS);
      break;
    }
  }
}
