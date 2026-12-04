#include "biometric_store.h"
#include <FS.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <mbedtls/base64.h>
#include <math.h>
#include <string.h>

static constexpr uint32_t BIO_FILE_MAGIC   = 0x334F4942UL; // "BIO3"
static constexpr uint16_t BIO_FILE_VERSION = 1;
static const char *BIO_STORE_PATH = "/bio_slots.bin";
static const char *BIO_STORE_TMP  = "/bio_slots.tmp";

struct BioFileHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t slotCount;
  uint32_t slotStructSize;
  uint32_t crc32;
};

static uint32_t calcCrc32(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc & 1) ? ((crc >> 1) ^ 0xEDB88320UL) : (crc >> 1);
    }
  }
  return ~crc;
}

static float calibratedCosineScore(const float *a, const float *b, uint16_t dim) {
  if (!a || !b || dim == 0) return 0.0f;
  float dot = 0.0f;
  float na = 0.0f;
  float nb = 0.0f;
  for (uint16_t i = 0; i < dim; i++) {
    const float va = a[i];
    const float vb = b[i];
    dot += va * vb;
    na += va * va;
    nb += vb * vb;
  }
  if (na <= 1e-12f || nb <= 1e-12f) return 0.0f;
  float cosSim = dot / sqrtf(na * nb);
  if (cosSim < -1.0f) cosSim = -1.0f;
  if (cosSim > 1.0f) cosSim = 1.0f;
  float score = 0.5f * (cosSim + 1.0f);
  if (score < 0.0f) score = 0.0f;
  if (score > 1.0f) score = 1.0f;
  return score;
}

String bioEncodeFloat32Base64(const float *vec, uint16_t dim) {
  if (!vec || dim == 0 || dim > MAX_FACE_VEC_DIM) return "";
  const size_t rawLen = (size_t)dim * sizeof(float);
  size_t maxOut = ((rawLen + 2) / 3) * 4 + 4;
  uint8_t *outBuf = (uint8_t *)ps_malloc(maxOut);
  if (!outBuf) outBuf = (uint8_t *)malloc(maxOut);
  if (!outBuf) return "";
  size_t written = 0;
  int rc = mbedtls_base64_encode(outBuf, maxOut, &written, (const uint8_t *)vec, rawLen);
  if (rc != 0) {
    free(outBuf);
    return "";
  }
  outBuf[written] = '\0';
  String result((const char *)outBuf);
  free(outBuf);
  return result;
}

bool bioDecodeFloat32Base64(const char *b64, float *outVec, uint16_t maxDim, uint16_t &outDim) {
  outDim = 0;
  if (!b64 || !*b64 || !outVec || maxDim == 0) return false;
  const size_t inLen = strlen(b64);
  const size_t maxBytes = (size_t)maxDim * sizeof(float) + 8;
  uint8_t *rawBuf = (uint8_t *)ps_malloc(maxBytes);
  if (!rawBuf) rawBuf = (uint8_t *)malloc(maxBytes);
  if (!rawBuf) return false;
  size_t decodedLen = 0;
  int rc = mbedtls_base64_decode(rawBuf, maxBytes, &decodedLen, (const uint8_t *)b64, inLen);
  if (rc != 0 || decodedLen == 0 || (decodedLen % sizeof(float)) != 0) {
    free(rawBuf);
    return false;
  }
  uint16_t dim = (uint16_t)(decodedLen / sizeof(float));
  if (dim == 0 || dim > maxDim) {
    free(rawBuf);
    return false;
  }
  memcpy(outVec, rawBuf, decodedLen);
  free(rawBuf);

  float normSq = 0.0f;
  for (uint16_t i = 0; i < dim; i++) {
    if (!isfinite(outVec[i])) return false;
    normSq += outVec[i] * outVec[i];
  }
  if (normSq <= 1e-12f) return false;
  const float invNorm = 1.0f / sqrtf(normSq);
  for (uint16_t i = 0; i < dim; i++) outVec[i] *= invNorm;
  outDim = dim;
  return true;
}

BiometricStore::BiometricStore() {}

BiometricStore::~BiometricStore() {
  if (slots_) {
    heap_caps_free(slots_);
    slots_ = nullptr;
  }
  if (mutex_) {
    vSemaphoreDelete(mutex_);
    mutex_ = nullptr;
  }
}

void BiometricStore::resetSlotsLocked() {
  if (!slots_) return;
  memset(slots_, 0, sizeof(BioSlot) * MAX_BIO_SLOTS);
  slots_[0].isOwner = true;
}

bool BiometricStore::init() {
  if (!mutex_) mutex_ = xSemaphoreCreateMutex();
  if (!slots_) {
    slots_ = (BioSlot *)ps_calloc(MAX_BIO_SLOTS, sizeof(BioSlot));
    if (!slots_) slots_ = (BioSlot *)calloc(MAX_BIO_SLOTS, sizeof(BioSlot));
  }
  if (!mutex_ || !slots_) return false;

  resetSlotsLocked();
  fsReady_ = LittleFS.begin(true);
  initialized_ = true;
  if (fsReady_) {
    load();
  } else {
    Serial.println("[STORE] LittleFS mount that bai!");
  }
  return fsReady_;
}

bool BiometricStore::load() {
  if (!initialized_ || !fsReady_ || !slots_) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);

  if (!LittleFS.exists(BIO_STORE_PATH)) {
    resetSlotsLocked();
    xSemaphoreGive(mutex_);
    Serial.println("[STORE] Chua co file /bio_slots.bin -> khoi tao 5 slot trong.");
    return true;
  }

  File f = LittleFS.open(BIO_STORE_PATH, "r");
  if (!f) {
    xSemaphoreGive(mutex_);
    return false;
  }

  BioFileHeader hdr{};
  if (f.read((uint8_t *)&hdr, sizeof(hdr)) != sizeof(hdr) ||
      hdr.magic != BIO_FILE_MAGIC ||
      hdr.version != BIO_FILE_VERSION ||
      hdr.slotCount != MAX_BIO_SLOTS ||
      hdr.slotStructSize != sizeof(BioSlot)) {
    f.close();
    resetSlotsLocked();
    xSemaphoreGive(mutex_);
    Serial.println("[STORE] Dinh dang file sinh trac cu/hong -> tao lai 5 slot trong.");
    return false;
  }

  const size_t dataSize = sizeof(BioSlot) * MAX_BIO_SLOTS;
  BioSlot *tmpSlots = (BioSlot *)ps_malloc(dataSize);
  if (!tmpSlots) tmpSlots = (BioSlot *)malloc(dataSize);
  if (!tmpSlots) {
    f.close();
    xSemaphoreGive(mutex_);
    return false;
  }

  size_t readBytes = f.read((uint8_t *)tmpSlots, dataSize);
  f.close();

  if (readBytes != dataSize || calcCrc32((const uint8_t *)tmpSlots, dataSize) != hdr.crc32) {
    free(tmpSlots);
    resetSlotsLocked();
    xSemaphoreGive(mutex_);
    Serial.println("[STORE] Checksum /bio_slots.bin khong khop -> reset 5 slot trong.");
    return false;
  }

  memcpy(slots_, tmpSlots, dataSize);
  free(tmpSlots);
  slots_[0].isOwner = true;
  xSemaphoreGive(mutex_);
  Serial.printf("[STORE] Da tai %d/%d nguoi tu LittleFS.\n", getOccupiedCount(), MAX_BIO_SLOTS);
  return true;
}

bool BiometricStore::saveLocked() {
  if (!fsReady_ || !slots_) return false;
  const size_t dataSize = sizeof(BioSlot) * MAX_BIO_SLOTS;
  BioFileHeader hdr{};
  hdr.magic = BIO_FILE_MAGIC;
  hdr.version = BIO_FILE_VERSION;
  hdr.slotCount = MAX_BIO_SLOTS;
  hdr.slotStructSize = sizeof(BioSlot);
  hdr.crc32 = calcCrc32((const uint8_t *)slots_, dataSize);

  File f = LittleFS.open(BIO_STORE_TMP, "w");
  if (!f) return false;
  size_t w1 = f.write((const uint8_t *)&hdr, sizeof(hdr));
  size_t w2 = f.write((const uint8_t *)slots_, dataSize);
  f.close();

  if (w1 != sizeof(hdr) || w2 != dataSize) {
    LittleFS.remove(BIO_STORE_TMP);
    return false;
  }
  if (LittleFS.exists(BIO_STORE_PATH)) {
    LittleFS.remove(BIO_STORE_PATH);
  }
  return LittleFS.rename(BIO_STORE_TMP, BIO_STORE_PATH);
}

bool BiometricStore::save() {
  if (!initialized_ || !fsReady_) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool ok = saveLocked();
  xSemaphoreGive(mutex_);
  return ok;
}

void BiometricStore::clearAll(bool saveNow) {
  if (!initialized_) return;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  resetSlotsLocked();
  if (saveNow) saveLocked();
  xSemaphoreGive(mutex_);
}

bool BiometricStore::clearSlot(int slotIndex, bool saveNow) {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  memset(&slots_[slotIndex], 0, sizeof(BioSlot));
  slots_[slotIndex].isOwner = (slotIndex == 0);
  bool ok = saveNow ? saveLocked() : true;
  xSemaphoreGive(mutex_);
  return ok;
}

bool BiometricStore::addSample(int slotIndex, BioModality mod, const float *vec, uint16_t dim,
                               const char *name, bool markDirty, int *outCount) {
  if (!initialized_ || !vec || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  const uint16_t maxAllowed = (mod == BIO_FACE) ? MAX_FACE_VEC_DIM : PALM_VEC_DIM;
  if (dim == 0 || dim > maxAllowed) return false;

  xSemaphoreTake(mutex_, portMAX_DELAY);
  BioSlot &s = slots_[slotIndex];
  s.occupied = true;
  s.isOwner = (slotIndex == 0);
  if (markDirty) s.dirty = true;

  if (name && *name) {
    snprintf(s.name, sizeof(s.name), "%s", name);
  } else if (!s.name[0]) {
    if (slotIndex == 0) snprintf(s.name, sizeof(s.name), "Chu nha");
    else snprintf(s.name, sizeof(s.name), "Nguoi nha #%d", slotIndex);
  }

  if (mod == BIO_FACE) {
    if (s.faceDim != 0 && s.faceDim != dim) s.faceCount = 0;
    s.faceDim = dim;
    uint8_t writeIdx = (s.faceCount < MAX_SAMPLES_PER_MODALITY) ? s.faceCount : (MAX_SAMPLES_PER_MODALITY - 1);
    if (s.faceCount >= MAX_SAMPLES_PER_MODALITY) {
      for (int i = 0; i < MAX_SAMPLES_PER_MODALITY - 1; i++) {
        memcpy(s.faceSamples[i], s.faceSamples[i + 1], sizeof(float) * dim);
      }
    } else {
      s.faceCount++;
    }
    memcpy(s.faceSamples[writeIdx], vec, sizeof(float) * dim);
    if (outCount) *outCount = s.faceCount;
  } else {
    if (s.palmDim != 0 && s.palmDim != dim) s.palmCount = 0;
    s.palmDim = dim;
    uint8_t writeIdx = (s.palmCount < MAX_SAMPLES_PER_MODALITY) ? s.palmCount : (MAX_SAMPLES_PER_MODALITY - 1);
    if (s.palmCount >= MAX_SAMPLES_PER_MODALITY) {
      for (int i = 0; i < MAX_SAMPLES_PER_MODALITY - 1; i++) {
        memcpy(s.palmSamples[i], s.palmSamples[i + 1], sizeof(float) * dim);
      }
    } else {
      s.palmCount++;
    }
    memcpy(s.palmSamples[writeIdx], vec, sizeof(float) * dim);
    if (outCount) *outCount = s.palmCount;
  }

  bool ok = saveLocked();
  xSemaphoreGive(mutex_);
  return ok;
}

bool BiometricStore::replaceSlotFromServer(int slotIndex,
                                           const char *userId,
                                           const char *name,
                                           bool isOwner,
                                           uint64_t version,
                                           uint16_t faceDim,
                                           uint8_t faceCount,
                                           const float *faceVecsFlat,
                                           uint16_t palmDim,
                                           uint8_t palmCount,
                                           const float *palmVecsFlat) {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  if (faceCount > MAX_SAMPLES_PER_MODALITY || palmCount > MAX_SAMPLES_PER_MODALITY) return false;
  if (faceCount > 0 && (faceDim == 0 || faceDim > MAX_FACE_VEC_DIM || !faceVecsFlat)) return false;
  if (palmCount > 0 && (palmDim == 0 || palmDim > PALM_VEC_DIM || !palmVecsFlat)) return false;

  xSemaphoreTake(mutex_, portMAX_DELAY);
  BioSlot &s = slots_[slotIndex];
  memset(&s, 0, sizeof(BioSlot));
  s.occupied = true;
  s.isOwner = isOwner || (slotIndex == 0);
  s.dirty = false;
  s.version = version;
  if (userId && *userId) snprintf(s.userId, sizeof(s.userId), "%s", userId);
  if (name && *name) snprintf(s.name, sizeof(s.name), "%s", name);

  s.faceDim = faceDim;
  s.faceCount = faceCount;
  for (uint8_t i = 0; i < faceCount; i++) {
    memcpy(s.faceSamples[i], faceVecsFlat + (size_t)i * faceDim, sizeof(float) * faceDim);
  }

  s.palmDim = palmDim;
  s.palmCount = palmCount;
  for (uint8_t i = 0; i < palmCount; i++) {
    memcpy(s.palmSamples[i], palmVecsFlat + (size_t)i * palmDim, sizeof(float) * palmDim);
  }

  bool ok = saveLocked();
  xSemaphoreGive(mutex_);
  return ok;
}

bool BiometricStore::markSlotSyncedFromSerial(int slotIndex, const char *userId,
                                              const char *name, uint64_t version) {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  BioSlot &s = slots_[slotIndex];
  if (s.occupied) {
    s.dirty = false;
    s.version = version;
    if (userId && *userId) snprintf(s.userId, sizeof(s.userId), "%s", userId);
    if (name && *name) snprintf(s.name, sizeof(s.name), "%s", name);
  }
  bool ok = saveLocked();
  xSemaphoreGive(mutex_);
  return ok;
}

bool BiometricStore::match(BioModality mod, const float *queryVec, uint16_t dim,
                           float threshold, BioMatchResult &outResult) const {
  outResult = BioMatchResult{false, -1, mod, 0.0f, 0.0f, 0.0f};
  if (!initialized_ || !queryVec || dim == 0) return false;

  xSemaphoreTake(mutex_, portMAX_DELAY);
  float bestScore = 0.0f;
  float secondScore = 0.0f;
  int bestIdx = -1;

  for (int i = 0; i < MAX_BIO_SLOTS; i++) {
    const BioSlot &s = slots_[i];
    if (!s.occupied) continue;

    float slotMax = 0.0f;
    if (mod == BIO_FACE && s.faceCount > 0 && s.faceDim == dim) {
      for (uint8_t k = 0; k < s.faceCount; k++) {
        float sc = calibratedCosineScore(queryVec, s.faceSamples[k], dim);
        if (sc > slotMax) slotMax = sc;
      }
    } else if (mod == BIO_PALM && s.palmCount > 0 && s.palmDim == dim) {
      for (uint8_t k = 0; k < s.palmCount; k++) {
        float sc = calibratedCosineScore(queryVec, s.palmSamples[k], dim);
        if (sc > slotMax) slotMax = sc;
      }
    } else {
      continue;
    }

    if (slotMax > bestScore) {
      secondScore = bestScore;
      bestScore = slotMax;
      bestIdx = i;
    } else if (slotMax > secondScore) {
      secondScore = slotMax;
    }
  }
  xSemaphoreGive(mutex_);

  outResult.slotIndex = bestIdx;
  outResult.score = bestScore;
  outResult.secondScore = secondScore;
  outResult.margin = bestScore - secondScore;
  outResult.matched = (bestIdx >= 0 && bestScore >= threshold);
  return (bestIdx >= 0);
}

bool BiometricStore::hasSamples(BioModality mod) const {
  if (!initialized_) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool found = false;
  for (int i = 0; i < MAX_BIO_SLOTS; i++) {
    if (!slots_[i].occupied) continue;
    if ((mod == BIO_FACE && slots_[i].faceCount > 0) ||
        (mod == BIO_PALM && slots_[i].palmCount > 0)) {
      found = true;
      break;
    }
  }
  xSemaphoreGive(mutex_);
  return found;
}

bool BiometricStore::getSlotCopy(int slotIndex, BioSlot &outSlot) const {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  memcpy(&outSlot, &slots_[slotIndex], sizeof(BioSlot));
  xSemaphoreGive(mutex_);
  return true;
}

bool BiometricStore::getSlotInfo(int slotIndex, BioSlotInfo &outInfo) const {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  const BioSlot &s = slots_[slotIndex];
  outInfo.occupied = s.occupied;
  outInfo.isOwner = s.isOwner;
  outInfo.dirty = s.dirty;
  outInfo.version = s.version;
  snprintf(outInfo.userId, sizeof(outInfo.userId), "%s", s.userId);
  snprintf(outInfo.name, sizeof(outInfo.name), "%s", s.name);
  outInfo.faceDim = s.faceDim;
  outInfo.faceCount = s.faceCount;
  outInfo.palmDim = s.palmDim;
  outInfo.palmCount = s.palmCount;
  xSemaphoreGive(mutex_);
  return true;
}

uint64_t BiometricStore::getSlotVersion(int slotIndex) const {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return 0;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  uint64_t v = slots_[slotIndex].occupied ? slots_[slotIndex].version : 0;
  xSemaphoreGive(mutex_);
  return v;
}

bool BiometricStore::isSlotDirty(int slotIndex) const {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool d = slots_[slotIndex].occupied && slots_[slotIndex].dirty;
  xSemaphoreGive(mutex_);
  return d;
}

bool BiometricStore::isSlotOccupied(int slotIndex) const {
  if (!initialized_ || slotIndex < 0 || slotIndex >= MAX_BIO_SLOTS) return false;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool occ = slots_[slotIndex].occupied;
  xSemaphoreGive(mutex_);
  return occ;
}

int BiometricStore::getOccupiedCount() const {
  if (!initialized_) return 0;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  int c = 0;
  for (int i = 0; i < MAX_BIO_SLOTS; i++) {
    if (slots_[i].occupied) c++;
  }
  xSemaphoreGive(mutex_);
  return c;
}

void BiometricStore::printSlotsSummary() const {
  if (!initialized_) return;
  Serial.println("------ BO NHO SINH TRAC HOC (LittleFS, toi da 5 nguoi) ------");
  xSemaphoreTake(mutex_, portMAX_DELAY);
  for (int i = 0; i < MAX_BIO_SLOTS; i++) {
    const BioSlot &s = slots_[i];
    if (!s.occupied) {
      Serial.printf("Slot %d [%s]: TRONG\n", i, (i == 0) ? "Chu nha" : "Nguoi nha");
    } else {
      Serial.printf("Slot %d [%s]: Ten=\"%s\" | UUID=%s | Mat=%u/%d(dim=%u) | Tay=%u/%d(dim=%u) | Ver=%llu | Dirty=%s\n",
                    i,
                    s.isOwner ? "Chu nha" : "Nguoi nha",
                    s.name,
                    s.userId[0] ? s.userId : "chua-dong-bo",
                    s.faceCount, MAX_SAMPLES_PER_MODALITY, s.faceDim,
                    s.palmCount, MAX_SAMPLES_PER_MODALITY, s.palmDim,
                    (unsigned long long)s.version,
                    s.dirty ? "YES" : "NO");
    }
  }
  xSemaphoreGive(mutex_);
  Serial.println("--------------------------------------------------------------");
}
