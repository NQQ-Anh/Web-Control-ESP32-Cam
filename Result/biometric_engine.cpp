#include "biometric_engine.h"
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>

#if defined(__has_include)
  #if __has_include("human_face_detect_msr01.hpp") && __has_include("human_face_detect_mnp01.hpp")
    #define HAS_ESP_DL_DETECTOR 1
    #include "human_face_detect_msr01.hpp"
    #include "human_face_detect_mnp01.hpp"
  #else
    #define HAS_ESP_DL_DETECTOR 0
  #endif

  #if USE_ESP_DL_FACE_S8 && __has_include("face_recognition_112_v1_s8.hpp")
    #define HAS_ESP_DL_FACE_S8 1
    #include "face_recognition_112_v1_s8.hpp"
  #else
    #define HAS_ESP_DL_FACE_S8 0
  #endif
#else
  #define HAS_ESP_DL_DETECTOR 0
  #define HAS_ESP_DL_FACE_S8 0
#endif

static constexpr int GABOR_ORIENTATIONS = 6;
static constexpr int GABOR_KERNEL_SIZE  = 9;
static constexpr int GABOR_HALF         = 4;
static constexpr int PALM_ROI_X1        = 88;  // 320x240 centered 144x144 (45% width)
static constexpr int PALM_ROI_Y1        = 48;  // (60% height)
static constexpr int PALM_ROI_BOX       = 144;

#if HAS_ESP_DL_DETECTOR
static HumanFaceDetectMSR01 g_faceDetectorS1(0.15F, 0.50F, 10, 0.25F);
static HumanFaceDetectMNP01 g_faceDetectorS2(0.50F, 0.30F, 5);
#endif

#if HAS_ESP_DL_FACE_S8
// SFINAE adapter cho phep doc embedding neu SDK 2.0.14 cung cap cal_embedding/get_enrolled_ids ma khong loi bien dich
template <typename T>
class HasCalEmbedding {
  template <typename U>
  static auto test(int) -> decltype(std::declval<U&>().cal_embedding(std::declval<dl::Tensor<uint8_t>&>(), std::declval<std::vector<int>&>()), std::true_type{});
  template <typename>
  static std::false_type test(...);
public:
  static constexpr bool value = decltype(test<T>(0))::value;
};

template <typename Rec>
static typename std::enable_if<HasCalEmbedding<Rec>::value, bool>::type
tryEspDlEmbedding(Rec &rec, uint8_t *rgb888, int h, int w, std::vector<int> &landmarks, float *outVec, uint16_t &outDim) {
  dl::Tensor<uint8_t> input;
  input.set_element(rgb888).set_shape({h, w, 3}).set_auto_free(false);
  auto emb = rec.cal_embedding(input, landmarks);
  const int sz = emb.get_size();
  if (sz < 64 || sz > MAX_FACE_VEC_DIM) return false;
  float normSq = 0.0f;
  for (int i = 0; i < sz; i++) {
    float v = (float)emb.element[i];
    outVec[i] = v;
    normSq += v * v;
  }
  if (normSq <= 1e-12f) return false;
  const float inv = 1.0f / sqrtf(normSq);
  for (int i = 0; i < sz; i++) outVec[i] *= inv;
  outDim = (uint16_t)sz;
  return true;
}

template <typename Rec>
static typename std::enable_if<!HasCalEmbedding<Rec>::value, bool>::type
tryEspDlEmbedding(Rec &, uint8_t *, int, int, std::vector<int> &, float *, uint16_t &) {
  return false;
}
#endif

BiometricEngine::BiometricEngine() {}

BiometricEngine::~BiometricEngine() {
  if (patch64_) heap_caps_free(patch64_);
  if (norm64_) heap_caps_free(norm64_);
  if (intSum_) heap_caps_free(intSum_);
  if (intSumSq_) heap_caps_free(intSumSq_);
  if (gaborReal_) heap_caps_free(gaborReal_);
  if (gaborImag_) heap_caps_free(gaborImag_);
  if (rgb565_) heap_caps_free(rgb565_);
}

bool BiometricEngine::isEspDlDetectorAvailable() const {
  return HAS_ESP_DL_DETECTOR == 1;
}

bool BiometricEngine::isEspDlFaceS8Available() const {
#if HAS_ESP_DL_FACE_S8
  return HasCalEmbedding<FaceRecognition112V1S8>::value;
#else
  return false;
#endif
}

static void *allocDramOrPsram(size_t bytes) {
  void *ptr = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return ptr ? ptr : ps_malloc(bytes);
}

bool BiometricEngine::init() {
  if (initialized_) return true;

  // Dat cac mang tinh toan nong (patch64/norm64/Gabor kernel ~24 KB) trong Internal DRAM de tang toc Gabor ~4x
  patch64_   = (uint8_t *)allocDramOrPsram(BIO_PATCH_SIDE * BIO_PATCH_SIDE);
  norm64_    = (float *)allocDramOrPsram(sizeof(float) * BIO_PATCH_SIDE * BIO_PATCH_SIDE);
  intSum_    = (int32_t *)ps_malloc(sizeof(int32_t) * (BIO_PATCH_SIDE + 1) * (BIO_PATCH_SIDE + 1));
  intSumSq_  = (uint32_t *)ps_malloc(sizeof(uint32_t) * (BIO_PATCH_SIDE + 1) * (BIO_PATCH_SIDE + 1));
  gaborReal_ = (float *)allocDramOrPsram(sizeof(float) * GABOR_ORIENTATIONS * GABOR_KERNEL_SIZE * GABOR_KERNEL_SIZE);
  gaborImag_ = (float *)allocDramOrPsram(sizeof(float) * GABOR_ORIENTATIONS * GABOR_KERNEL_SIZE * GABOR_KERNEL_SIZE);
  rgb565_    = (uint16_t *)ps_malloc(sizeof(uint16_t) * 320 * 240);

  if (!patch64_ || !norm64_ || !intSum_ || !intSumSq_ || !gaborReal_ || !gaborImag_ || !rgb565_) {
    Serial.println("[ENGINE] Khong du PSRAM cho bo trich xuat sinh trac hoc!");
    return false;
  }

  buildGaborBank();
  initialized_ = true;
  Serial.printf("[ENGINE] Init OK | esp-dl-detector=%d | esp-dl-S8=%d | palm=GaborCompCode160\n",
                HAS_ESP_DL_DETECTOR, isEspDlFaceS8Available() ? 1 : 0);
  return true;
}

void BiometricEngine::buildGaborBank() {
  const float sigma = 2.1f;
  const float lambda = 5.0f;
  const float gamma = 0.65f;
  const float twoPiOverLambda = (2.0f * (float)M_PI) / lambda;
  const float invTwoSigmaSq = 1.0f / (2.0f * sigma * sigma);
  const int kArea = GABOR_KERNEL_SIZE * GABOR_KERNEL_SIZE;

  for (int o = 0; o < GABOR_ORIENTATIONS; o++) {
    const float theta = ((float)o * (float)M_PI) / (float)GABOR_ORIENTATIONS;
    const float cosT = cosf(theta);
    const float sinT = sinf(theta);
    float *kr = gaborReal_ + o * kArea;
    float *ki = gaborImag_ + o * kArea;

    float meanR = 0.0f;
    float meanI = 0.0f;
    for (int dy = -GABOR_HALF; dy <= GABOR_HALF; dy++) {
      for (int dx = -GABOR_HALF; dx <= GABOR_HALF; dx++) {
        const float xr = (float)dx * cosT + (float)dy * sinT;
        const float yr = -(float)dx * sinT + (float)dy * cosT;
        const float env = expf(-(xr * xr + (gamma * yr) * (gamma * yr)) * invTwoSigmaSq);
        const float rVal = env * cosf(twoPiOverLambda * xr);
        const float iVal = env * sinf(twoPiOverLambda * xr);
        const int idx = (dy + GABOR_HALF) * GABOR_KERNEL_SIZE + (dx + GABOR_HALF);
        kr[idx] = rVal;
        ki[idx] = iVal;
        meanR += rVal;
        meanI += iVal;
      }
    }
    meanR /= (float)kArea;
    meanI /= (float)kArea;

    float normR = 0.0f;
    float normI = 0.0f;
    for (int i = 0; i < kArea; i++) {
      kr[i] -= meanR;
      ki[i] -= meanI;
      normR += kr[i] * kr[i];
      normI += ki[i] * ki[i];
    }
    const float invR = (normR > 1e-8f) ? (1.0f / sqrtf(normR)) : 1.0f;
    const float invI = (normI > 1e-8f) ? (1.0f / sqrtf(normI)) : 1.0f;
    for (int i = 0; i < kArea; i++) {
      kr[i] *= invR;
      ki[i] *= invI;
    }
  }
}

void BiometricEngine::normalizeIllumination64() {
  const int W = BIO_PATCH_SIDE;
  const int stride = W + 1;
  memset(intSum_, 0, sizeof(int32_t) * stride);
  memset(intSumSq_, 0, sizeof(uint32_t) * stride);

  for (int y = 0; y < W; y++) {
    int32_t rowSum = 0;
    uint32_t rowSumSq = 0;
    const int rowOff = y * W;
    const int curOff = (y + 1) * stride;
    const int prevOff = y * stride;
    intSum_[curOff] = 0;
    intSumSq_[curOff] = 0;
    for (int x = 0; x < W; x++) {
      const int32_t v = patch64_[rowOff + x];
      rowSum += v;
      rowSumSq += (uint32_t)(v * v);
      intSum_[curOff + x + 1] = intSum_[prevOff + x + 1] + rowSum;
      intSumSq_[curOff + x + 1] = intSumSq_[prevOff + x + 1] + rowSumSq;
    }
  }

  const int r = 5; // cua so 11x11
  for (int y = 0; y < W; y++) {
    const int y0 = (y - r < 0) ? 0 : (y - r);
    const int y1 = (y + r >= W) ? (W - 1) : (y + r);
    for (int x = 0; x < W; x++) {
      const int x0 = (x - r < 0) ? 0 : (x - r);
      const int x1 = (x + r >= W) ? (W - 1) : (x + r);
      const int area = (y1 - y0 + 1) * (x1 - x0 + 1);
      const int32_t s = intSum_[(y1 + 1) * stride + (x1 + 1)]
                      - intSum_[y0 * stride + (x1 + 1)]
                      - intSum_[(y1 + 1) * stride + x0]
                      + intSum_[y0 * stride + x0];
      const uint32_t sq = intSumSq_[(y1 + 1) * stride + (x1 + 1)]
                        - intSumSq_[y0 * stride + (x1 + 1)]
                        - intSumSq_[(y1 + 1) * stride + x0]
                        + intSumSq_[y0 * stride + x0];
      const float mean = (float)s / (float)area;
      float var = ((float)sq / (float)area) - (mean * mean);
      if (var < 0.0f) var = 0.0f;
      float stdDev = sqrtf(var);
      if (stdDev < 12.0f) stdDev = 12.0f;
      float val = ((float)patch64_[y * W + x] - mean) / stdDev;
      if (val > 3.0f) val = 3.0f;
      if (val < -3.0f) val = -3.0f;
      norm64_[y * W + x] = val;
    }
  }
}

float BiometricEngine::computeSharpness64() const {
  const int W = BIO_PATCH_SIDE;
  double energy = 0.0;
  int cnt = 0;
  for (int y = 4; y < W - 4; y++) {
    for (int x = 4; x < W - 4; x++) {
      const int c = (int)patch64_[y * W + x];
      const int lap = -4 * c
                      + (int)patch64_[(y - 1) * W + x]
                      + (int)patch64_[(y + 1) * W + x]
                      + (int)patch64_[y * W + (x - 1)]
                      + (int)patch64_[y * W + (x + 1)];
      energy += (double)(lap * lap);
      cnt++;
    }
  }
  const float meanLapSq = (cnt > 0) ? (float)(energy / (double)cnt) : 0.0f;
  float sharpness = sqrtf(meanLapSq) / 28.0f;
  if (sharpness > 1.0f) sharpness = 1.0f;
  return sharpness;
}

void BiometricEngine::extractGaborCompCode160(float *outVec) {
  memset(outVec, 0, sizeof(float) * PALM_VEC_DIM);
  const int W = BIO_PATCH_SIDE;
  const int kArea = GABOR_KERNEL_SIZE * GABOR_KERNEL_SIZE;

  static constexpr int GABOR_STEP = 2;

  // 16 o (4x4), buoc nhay 2px (28x28 = 784 diem, an toan Nyquist cho lambda=5), moi o 10 dac trung = 160 chieu
  for (int y = GABOR_HALF; y < W - GABOR_HALF; y += GABOR_STEP) {
    const int by = (y * 4) / W;
    for (int x = GABOR_HALF; x < W - GABOR_HALF; x += GABOR_STEP) {
      const int bx = (x * 4) / W;
      const int blockIdx = by * 4 + bx;
      float *gaborBins = outVec + blockIdx * 10;
      float *gradBins = gaborBins + 6;

      float energies[GABOR_ORIENTATIONS];
      int bestO = 0;
      float bestE = -1.0f;

      for (int o = 0; o < GABOR_ORIENTATIONS; o++) {
        const float *kr = gaborReal_ + o * kArea;
        const float *ki = gaborImag_ + o * kArea;
        float sumR = 0.0f;
        float sumI = 0.0f;
        for (int dy = -GABOR_HALF; dy <= GABOR_HALF; dy++) {
          const float *rowPtr = norm64_ + (y + dy) * W + x;
          const int kRow = (dy + GABOR_HALF) * GABOR_KERNEL_SIZE + GABOR_HALF;
          for (int dx = -GABOR_HALF; dx <= GABOR_HALF; dx++) {
            const float px = rowPtr[dx];
            sumR += px * kr[kRow + dx];
            sumI += px * ki[kRow + dx];
          }
        }
        const float mag = sqrtf(sumR * sumR + sumI * sumI);
        energies[o] = mag;
        if (mag > bestE) {
          bestE = mag;
          bestO = o;
        }
      }

      // Ket hop competitive coding (tang manh huong troi) + phan bo nang luong 6 huong
      for (int o = 0; o < GABOR_ORIENTATIONS; o++) {
        gaborBins[o] += energies[o];
      }
      gaborBins[bestO] += bestE * 0.85f;

      const float gx = norm64_[y * W + (x + 1)] - norm64_[y * W + (x - 1)];
      const float gy = norm64_[(y + 1) * W + x] - norm64_[(y - 1) * W + x];
      if (gx >= 0.0f) gradBins[0] += gx; else gradBins[1] += -gx;
      if (gy >= 0.0f) gradBins[2] += gy; else gradBins[3] += -gy;
    }
  }

  // Tru trung binh trong tung nhom dac trung de tranh vector toan so duong gay duong tinh gia
  for (int b = 0; b < 16; b++) {
    float *gb = outVec + b * 10;
    float m6 = 0.0f;
    for (int i = 0; i < 6; i++) m6 += gb[i];
    m6 /= 6.0f;
    for (int i = 0; i < 6; i++) gb[i] -= m6;

    float m4 = 0.0f;
    for (int i = 6; i < 10; i++) m4 += gb[i];
    m4 /= 4.0f;
    for (int i = 6; i < 10; i++) gb[i] -= m4;
  }

  float normSq = 0.0f;
  for (int i = 0; i < PALM_VEC_DIM; i++) {
    normSq += outVec[i] * outVec[i];
  }
  if (normSq > 1e-12f) {
    const float inv = 1.0f / sqrtf(normSq);
    for (int i = 0; i < PALM_VEC_DIM; i++) outVec[i] *= inv;
  }
}

bool BiometricEngine::extractPalmVector(const uint8_t *bgr24, int w, int h,
                                        bool strictCheck,
                                        float *outVec, uint16_t &outDim,
                                        float &outQuality, char *outErr, size_t errLen) {
  outDim = 0;
  outQuality = 0.0f;
  if (!initialized_ || !bgr24 || !outVec || w < PALM_ROI_X1 + PALM_ROI_BOX || h < PALM_ROI_Y1 + PALM_ROI_BOX) {
    if (outErr && errLen) snprintf(outErr, errLen, "He thong chua san sang trich xuat ban tay");
    return false;
  }

  // 1. Kiem tra mau da & do sang trong dung ROI vuong 144x144 (khop khung UI Web)
  int skinCount = 0;
  uint32_t lumaSum = 0;
  const int totalRoiPx = PALM_ROI_BOX * PALM_ROI_BOX;

  for (int y = PALM_ROI_Y1; y < PALM_ROI_Y1 + PALM_ROI_BOX; y++) {
    const uint8_t *row = bgr24 + ((size_t)y * w + PALM_ROI_X1) * 3;
    for (int x = 0; x < PALM_ROI_BOX; x++) {
      const int b = row[x * 3 + 0];
      const int g = row[x * 3 + 1];
      const int r = row[x * 3 + 2];
      const int yVal = (77 * r + 150 * g + 29 * b + 128) >> 8;
      lumaSum += (uint32_t)yVal;
      if (yVal >= 35) {
        const int cb = 128 + ((-43 * r - 85 * g + 128 * b + 128) >> 8);
        const int cr = 128 + ((128 * r - 107 * g - 21 * b + 128) >> 8);
        if (cb >= 74 && cb <= 133 && cr >= 130 && cr <= 178) skinCount++;
      }
    }
  }

  const int meanLuma = (int)(lumaSum / totalRoiPx);
  const int skinPct = (skinCount * 100) / totalRoiPx;
  const int minSkin = strictCheck ? 20 : NGUONG_MAU_DA_ROI;
  if (meanLuma < 22 || meanLuma > 242) {
    if (outErr && errLen) snprintf(outErr, errLen, "Anh sang trong khung ban tay qua toi hoac qua choi");
    return false;
  }
  if (skinPct < minSkin) {
    if (outErr && errLen) snprintf(outErr, errLen, "Khong thay long ban tay ro trong khung (%d%%)", skinPct);
    return false;
  }

  // 2. Giam mau dien tich 144x144 -> 64x64 muc xam
  for (int py = 0; py < BIO_PATCH_SIDE; py++) {
    const int sy0 = PALM_ROI_Y1 + (py * PALM_ROI_BOX) / BIO_PATCH_SIDE;
    const int sy1 = PALM_ROI_Y1 + ((py + 1) * PALM_ROI_BOX) / BIO_PATCH_SIDE;
    for (int px = 0; px < BIO_PATCH_SIDE; px++) {
      const int sx0 = PALM_ROI_X1 + (px * PALM_ROI_BOX) / BIO_PATCH_SIDE;
      const int sx1 = PALM_ROI_X1 + ((px + 1) * PALM_ROI_BOX) / BIO_PATCH_SIDE;
      uint32_t acc = 0;
      int cnt = 0;
      for (int sy = sy0; sy < sy1; sy++) {
        const uint8_t *row = bgr24 + ((size_t)sy * w) * 3;
        for (int sx = sx0; sx < sx1; sx++) {
          const uint8_t *p = row + sx * 3;
          acc += (uint32_t)((77 * p[2] + 150 * p[1] + 29 * p[0] + 128) >> 8);
          cnt++;
        }
      }
      patch64_[py * BIO_PATCH_SIDE + px] = (uint8_t)(cnt > 0 ? (acc / cnt) : 0);
    }
  }

  const float sharpness = computeSharpness64();
  if (strictCheck && sharpness < 0.14f) {
    if (outErr && errLen) snprintf(outErr, errLen, "Anh long ban tay bi mo, vui long giu tay on dinh");
    return false;
  }

  // 3. Chuan hoa anh sang cuc bo & trich xuat vector 160-d Gabor Competitive Code
  normalizeIllumination64();
  extractGaborCompCode160(outVec);
  outDim = PALM_VEC_DIM;

  const float skinScore = fminf(1.0f, (float)skinPct / 55.0f);
  outQuality = 0.55f * sharpness + 0.45f * skinScore;
  if (outQuality > 1.0f) outQuality = 1.0f;
  return true;
}

bool BiometricEngine::extractFaceVector(const uint8_t *bgr24, int w, int h,
                                        float *outVec, uint16_t &outDim,
                                        float &outQuality, char *outErr, size_t errLen) {
  outDim = 0;
  outQuality = 0.0f;
  if (!initialized_ || !bgr24 || !outVec || w <= 0 || h <= 0) {
    if (outErr && errLen) snprintf(outErr, errLen, "Bo trich xuat khuon mat chua san sang");
    return false;
  }

#if HAS_ESP_DL_DETECTOR
  // Chuyen BGR888 -> RGB565 cho HumanFaceDetectMSR01/MNP01 (giong dinh dang esp32-camera)
  const size_t totalPx = (size_t)w * h;
  for (size_t i = 0; i < totalPx; i++) {
    const uint16_t b = bgr24[i * 3 + 0];
    const uint16_t g = bgr24[i * 3 + 1];
    const uint16_t r = bgr24[i * 3 + 2];
    const uint16_t px565 = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    rgb565_[i] = __builtin_bswap16(px565);
  }

  std::list<dl::detect::result_t> &candidates = g_faceDetectorS1.infer(rgb565_, {h, w, 3});
  std::list<dl::detect::result_t> &results = g_faceDetectorS2.infer(rgb565_, {h, w, 3}, candidates);

  if (results.empty()) {
    if (outErr && errLen) snprintf(outErr, errLen, "Khong phat hien khuon mat trong khung hinh");
    return false;
  }

  // Chon khuon mat lon nhat trong khung
  dl::detect::result_t bestFace = results.front();
  int bestArea = 0;
  for (std::list<dl::detect::result_t>::const_iterator it = results.begin(); it != results.end(); ++it) {
    const int bw = it->box[2] - it->box[0];
    const int bh = it->box[3] - it->box[1];
    const int area = bw * bh;
    if (area > bestArea) {
      bestArea = area;
      bestFace = *it;
    }
  }

  int fx0 = bestFace.box[0];
  int fy0 = bestFace.box[1];
  int fx1 = bestFace.box[2];
  int fy1 = bestFace.box[3];
  const int boxW = fx1 - fx0;
  const int boxH = fy1 - fy0;
  if (boxW < 42 || boxH < 42) {
    if (outErr && errLen) snprintf(outErr, errLen, "Khuon mat qua nho hoac qua xa camera");
    return false;
  }

#if HAS_ESP_DL_FACE_S8
  if (HasCalEmbedding<FaceRecognition112V1S8>::value && bestFace.keypoint.size() >= 10) {
    static FaceRecognition112V1S8 s_faceS8;
    // Swap BGR -> RGB tam thoi tren vung copy nho hoac chuyen tren buffer
    uint8_t *rgbTmp = (uint8_t *)ps_malloc(totalPx * 3);
    if (rgbTmp) {
      for (size_t i = 0; i < totalPx; i++) {
        rgbTmp[i * 3 + 0] = bgr24[i * 3 + 2];
        rgbTmp[i * 3 + 1] = bgr24[i * 3 + 1];
        rgbTmp[i * 3 + 2] = bgr24[i * 3 + 0];
      }
      std::vector<int> kp = bestFace.keypoint;
      bool s8Ok = tryEspDlEmbedding(s_faceS8, rgbTmp, h, w, kp, outVec, outDim);
      free(rgbTmp);
      if (s8Ok) {
        outQuality = fminf(1.0f, 0.5f + (float)bestArea / (float)(w * h * 0.35f));
        return true;
      }
    }
  }
#endif

  // Can chinh khuon mat theo 2 mat (neu co landmark) -> patch 64x64 muc xam
  float cx = 0.5f * (fx0 + fx1);
  float cy = 0.5f * (fy0 + fy1);
  float cosA = 1.0f;
  float sinA = 0.0f;
  float scale = (float)((boxW > boxH) ? boxW : boxH) / (float)BIO_PATCH_SIDE;

  if (bestFace.keypoint.size() >= 10) {
    const float lex = (float)bestFace.keypoint[0];
    const float ley = (float)bestFace.keypoint[1];
    const float rex = (float)bestFace.keypoint[2];
    const float rey = (float)bestFace.keypoint[3];
    const float dx = rex - lex;
    const float dy = rey - ley;
    const float eyeDist = sqrtf(dx * dx + dy * dy);
    if (eyeDist >= 12.0f) {
      cosA = dx / eyeDist;
      sinA = dy / eyeDist;
      // Dat khoang cach 2 mat bang 26px tren anh 64x64, tam o giua 2 mat
      scale = eyeDist / 26.0f;
      cx = 0.5f * (lex + rex) - sinA * (8.0f * scale);
      cy = 0.5f * (ley + rey) + cosA * (8.0f * scale);
    }
  }

  uint32_t lumaSum = 0;
  for (int py = 0; py < BIO_PATCH_SIDE; py++) {
    const float dy = (float)py - 31.5f;
    for (int px = 0; px < BIO_PATCH_SIDE; px++) {
      const float dx = (float)px - 31.5f;
      int sx = (int)lroundf(cx + scale * (dx * cosA - dy * sinA));
      int sy = (int)lroundf(cy + scale * (dx * sinA + dy * cosA));
      if (sx < 0) sx = 0; else if (sx >= w) sx = w - 1;
      if (sy < 0) sy = 0; else if (sy >= h) sy = h - 1;
      const uint8_t *p = bgr24 + ((size_t)sy * w + sx) * 3;
      const uint8_t luma = (uint8_t)((77 * p[2] + 150 * p[1] + 29 * p[0] + 128) >> 8);
      patch64_[py * BIO_PATCH_SIDE + px] = luma;
      lumaSum += luma;
    }
  }

  const int meanLuma = (int)(lumaSum / (BIO_PATCH_SIDE * BIO_PATCH_SIDE));
  if (meanLuma < 22 || meanLuma > 242) {
    if (outErr && errLen) snprintf(outErr, errLen, "Anh khuon mat qua toi hoac qua choi");
    return false;
  }

  const float sharpness = computeSharpness64();
  normalizeIllumination64();
  extractGaborCompCode160(outVec);
  outDim = PALM_VEC_DIM;

  const float sizeScore = fminf(1.0f, (float)bestArea / (float)(w * h * 0.25f));
  outQuality = 0.55f * sharpness + 0.45f * sizeScore;
  if (outQuality > 1.0f) outQuality = 1.0f;
  return true;
#else
  (void)bgr24;
  (void)w;
  (void)h;
  (void)outVec;
  if (outErr && errLen) snprintf(outErr, errLen, "Khong tim thay esp-dl detector trong Arduino ESP32 core");
  return false;
#endif
}
