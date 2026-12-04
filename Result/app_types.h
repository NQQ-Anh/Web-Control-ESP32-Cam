#pragma once
#include <Arduino.h>
#include "config.h"

static constexpr int MAX_FACE_VEC_DIM = 512;
static constexpr int PALM_VEC_DIM     = 160;
static constexpr int BIO_PATCH_SIDE   = 64;

enum DoorMode {
  DOOR_LOCKED = 0,
  DOOR_UNLOCKED_BIO,
  DOOR_UNLOCKED_REMOTE
};

enum TrangThai {
  TT_CHO = 0,
  TT_MO_KHOA,
  TT_THAT_BAI,
  TT_TAM_KHOA
};

enum BioModality {
  BIO_FACE = 0,
  BIO_PALM = 1
};

struct BioSlot {
  bool occupied;
  bool isOwner;
  bool dirty;
  uint64_t version;
  char userId[40];
  char name[48];
  uint16_t faceDim;
  uint8_t faceCount;
  float faceSamples[MAX_SAMPLES_PER_MODALITY][MAX_FACE_VEC_DIM];
  uint16_t palmDim;
  uint8_t palmCount;
  float palmSamples[MAX_SAMPLES_PER_MODALITY][PALM_VEC_DIM];
};

// Ban sao nhe (~104 byte) de dung an toan tren stack ma khong keo theo mang vector
struct BioSlotInfo {
  bool occupied;
  bool isOwner;
  bool dirty;
  uint64_t version;
  char userId[40];
  char name[48];
  uint16_t faceDim;
  uint8_t faceCount;
  uint16_t palmDim;
  uint8_t palmCount;
};

struct BioMatchResult {
  bool matched;
  int slotIndex;
  BioModality modality;
  float score;
  float secondScore;
  float margin;
};

struct RemoteCaptureJob {
  bool pending;
  char requestId[48];
  BioModality modality;
  int slotIndex;
};

struct RemoteCaptureResult {
  bool ready;
  bool ok;
  char requestId[48];
  BioModality modality;
  uint16_t dim;
  float quality;
  char errorMsg[96];
  float vector[MAX_FACE_VEC_DIM];
};

struct Reply {
  int status = -1;
  String body;
};

struct PendingAccessReport {
  bool pending = false;
  bool onlineConfirmed = false;
  bool backendAllowed = false;
  char userId[40] = {0};
  char eventSource[12] = {0};
  char reason[64] = {0};
  float confidence = 0.0f;
};

struct QueuedAccessEvent {
  char userId[40] = {0};
  char decision[12] = {0};
  char eventSource[12] = {0};
  char reason[64] = {0};
  char occurredAt[28] = {0};
  float confidence = 0.0f;
  uint32_t queuedAtMs = 0;
};

struct CachedUserAccess {
  char userId[40] = {0};
  bool used = false;
  bool hasAllowPerm = false;
  bool hasDenyPerm = false;
  uint32_t allowValidUntilEpoch = 0; // 0 = khong gioi han thoi gian
  bool hasCompletedEnrollment = false;
};
