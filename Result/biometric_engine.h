#pragma once
#include <Arduino.h>
#include "app_types.h"

class BiometricEngine {
public:
  BiometricEngine();
  ~BiometricEngine();

  bool init();

  // Danh gia vung ROI tay (144x144 tai tam khung QVGA 320x240) & do sang / chuyen dong
  bool extractPalmVector(const uint8_t *bgr24, int w, int h,
                         bool strictCheck,
                         float *outVec, uint16_t &outDim,
                         float &outQuality, char *outErr, size_t errLen);

  // Phat hien khuon mat (esp-dl MSR01+MNP01) & trich xuat vector dac trung chuan hoa L2
  bool extractFaceVector(const uint8_t *bgr24, int w, int h,
                         float *outVec, uint16_t &outDim,
                         float &outQuality, char *outErr, size_t errLen);

  bool isEspDlDetectorAvailable() const;
  bool isEspDlFaceS8Available() const;

private:
  bool initialized_ = false;
  uint8_t *patch64_ = nullptr;
  float *norm64_ = nullptr;
  int32_t *intSum_ = nullptr;
  uint32_t *intSumSq_ = nullptr;
  float *gaborReal_ = nullptr; // 6 * 9 * 9
  float *gaborImag_ = nullptr; // 6 * 9 * 9
  uint16_t *rgb565_ = nullptr; // 320 * 240 cho detector esp-dl

  void buildGaborBank();
  void normalizeIllumination64();
  float computeSharpness64() const;
  void extractGaborCompCode160(float *outVec);
};
