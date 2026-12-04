#pragma once
#include <Arduino.h>
#include "app_types.h"

class BiometricStore {
public:
  BiometricStore();
  ~BiometricStore();

  bool init();
  bool load();
  bool save();

  void clearAll(bool saveNow = true);
  bool clearSlot(int slotIndex, bool saveNow = true);

  bool addSample(int slotIndex, BioModality mod, const float *vec, uint16_t dim,
                 const char *name, bool markDirty, int *outCount = nullptr);

  bool replaceSlotFromServer(int slotIndex,
                             const char *userId,
                             const char *name,
                             bool isOwner,
                             uint64_t version,
                             uint16_t faceDim,
                             uint8_t faceCount,
                             const float *faceVecsFlat,
                             uint16_t palmDim,
                             uint8_t palmCount,
                             const float *palmVecsFlat);

  bool markSlotSyncedFromSerial(int slotIndex, const char *userId,
                                const char *name, uint64_t version);

  bool match(BioModality mod, const float *queryVec, uint16_t dim,
             float threshold, BioMatchResult &outResult) const;

  bool hasSamples(BioModality mod) const;
  bool getSlotCopy(int slotIndex, BioSlot &outSlot) const;
  bool getSlotInfo(int slotIndex, BioSlotInfo &outInfo) const;
  uint64_t getSlotVersion(int slotIndex) const;
  bool isSlotDirty(int slotIndex) const;
  bool isSlotOccupied(int slotIndex) const;
  int getOccupiedCount() const;
  void printSlotsSummary() const;

private:
  mutable SemaphoreHandle_t mutex_ = nullptr;
  BioSlot *slots_ = nullptr;
  bool fsReady_ = false;
  bool initialized_ = false;

  bool saveLocked();
  void resetSlotsLocked();
};

String bioEncodeFloat32Base64(const float *vec, uint16_t dim);
bool bioDecodeFloat32Base64(const char *b64, float *outVec, uint16_t maxDim, uint16_t &outDim);
