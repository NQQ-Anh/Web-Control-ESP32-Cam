#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include <new>
#include "model_runtime.h"
#include "deflate_inflate.h"
#if __has_include("generated_model.h")
#include "generated_model.h"
#else
#include "generated_model.stub.h"
#endif

static constexpr size_t INTERNAL_HEAP_RESERVE = 80 * 1024;
static constexpr size_t MAX_INTERNAL_TENSOR_BYTES = 128 * 1024;

static int8_t* unpackWeights(const uint8_t *zData, size_t zLen, size_t rawLen,
                             int8_t *reusableScratch = nullptr, size_t scratchBytes = 0,
                             bool *outOwnsBuffer = nullptr) {
  if (outOwnsBuffer) *outOwnsBuffer = false;
  if (!zData || zLen == 0 || rawLen == 0) return nullptr;
  void *buf = nullptr;
  bool owns = false;
  if (reusableScratch && rawLen <= scratchBytes) {
    buf = reusableScratch;
  } else {
    buf = heap_caps_malloc(rawLen, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf && rawLen <= 16384) {
      buf = heap_caps_malloc(rawLen, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    owns = (buf != nullptr);
  }
  if (!buf) return nullptr;
  if (!inflateRaw(zData, zLen, (uint8_t*)buf, rawLen)) {
    if (owns) heap_caps_free(buf);
    return nullptr;
  }
  if (outOwnsBuffer) *outOwnsBuffer = owns;
  return (int8_t*)buf;
}

static void* allocInternalRespectingReserve(size_t bytes, size_t reserveBytes = INTERNAL_HEAP_RESERVE) {
  const uint32_t internalCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  size_t freeInternal = heap_caps_get_free_size(internalCaps);
  if (freeInternal > bytes + reserveBytes) {
    return heap_caps_malloc(bytes, internalCaps);
  }
  return nullptr;
}

static float* allocFloats(size_t count) {
  if (count == 0 || count > (SIZE_MAX / sizeof(float))) return nullptr;
  size_t bytes = count * sizeof(float);
  // Reserve extra internal SRAM for Wi-Fi/mbedTLS handshakes and camera DMA
  // while spilling larger feature maps cleanly to PSRAM.
  const uint32_t internalCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  void *p = nullptr;
  if (bytes <= MAX_INTERNAL_TENSOR_BYTES) {
    p = allocInternalRespectingReserve(bytes);
  }
  if (!p) p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_malloc(bytes, internalCaps);
  return (float*)p;
}
static void releaseFloats(float *p) { if (p) heap_caps_free(p); }

bool palmHasTrainedModel() {
#if PALM_MODEL_AVAILABLE
  return true;
#else
  return false;
#endif
}

#if PALM_MODEL_AVAILABLE
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")
#endif

static constexpr int CONV_STRIP_H = 8;
static constexpr int CONV_MAX_W = 64;
static constexpr int CONV_STRIP_PIXELS = CONV_STRIP_H * CONV_MAX_W; // 512
static constexpr size_t CONV_SCRATCH_FLOATS =
    (size_t)4 * CONV_STRIP_PIXELS + (size_t)(CONV_STRIP_H + 2) * (CONV_MAX_W + 2); // 2708 floats (~10.6 KB)

// Dual-core dynamic work-stealing helper for purely internal-DRAM stages
// (classic ESP32 PSRAM caches on Core 0 and Core 1 do not snoop each other,
// so only internal-DRAM-backed parallel jobs like streamedGabor run on Core 0).
struct ParallelGaborJob {
  volatile int nextFilter = 0;
  const float *inPad = nullptr;
  float *out0 = nullptr;
  float *out1 = nullptr;
};

static portMUX_TYPE s_gaborMux = portMUX_INITIALIZER_UNLOCKED;
static ParallelGaborJob s_gaborJob;
static SemaphoreHandle_t s_workerStartSem = nullptr;
static SemaphoreHandle_t s_workerDoneSem = nullptr;
static TaskHandle_t s_workerTask = nullptr;

static void runGaborFilter(int g, const float *inPad, float *dst) {
  float kbuf[225];
  memcpy(kbuf, g_gabor_bank + (size_t)g * 225, sizeof(kbuf));
  constexpr int TILE_X = 16;
  constexpr int PAD_W = 78;
  for (int y = 0; y < 64; y++) {
    float *dstRow = dst + (size_t)y * 64;
    for (int tileX = 0; tileX < 64; tileX += TILE_X) {
      float acc[TILE_X] = {0};
      for (int ky = 0; ky < 15; ky++) {
        const float *row = inPad + (size_t)(y + ky) * PAD_W + tileX;
        const float *krow = kbuf + ky * 15;
        for (int kx = 0; kx < 15; kx++) {
          const float weight = krow[kx];
          const float *src = row + kx;
          for (int x = 0; x < TILE_X; x++) {
            acc[x] += src[x] * weight;
          }
        }
      }
      for (int x = 0; x < TILE_X; x++) {
        const int idx = tileX + x;
        if (acc[x] > dstRow[idx]) dstRow[idx] = acc[x];
      }
    }
  }
}

static void runGaborWorkLoop(bool isCore0) {
  float *dst = isCore0 ? s_gaborJob.out1 : s_gaborJob.out0;
  uint32_t lastBeat = millis();
  for (;;) {
    int g = -1;
    taskENTER_CRITICAL(&s_gaborMux);
    if (s_gaborJob.nextFilter < 32) {
      g = s_gaborJob.nextFilter++;
    }
    taskEXIT_CRITICAL(&s_gaborMux);
    if (g < 0) break;

    runGaborFilter(g, s_gaborJob.inPad, dst);

    if (isCore0) {
      // Yield briefly so networkTask (priority 2) & IDLE0 WDT stay healthy
      if (millis() - lastBeat >= 30) {
        vTaskDelay(1);
        lastBeat = millis();
      }
    } else {
      yield();
    }
  }
}

static void palmWorkerTask(void *param) {
  (void)param;
  for (;;) {
    if (xSemaphoreTake(s_workerStartSem, portMAX_DELAY) == pdTRUE) {
      runGaborWorkLoop(true);
      xSemaphoreGive(s_workerDoneSem);
    }
  }
}

static bool ensurePalmWorker() {
  if (s_workerTask) return true;
  if (!s_workerStartSem) s_workerStartSem = xSemaphoreCreateBinary();
  if (!s_workerDoneSem) s_workerDoneSem = xSemaphoreCreateBinary();
  if (!s_workerStartSem || !s_workerDoneSem) return false;
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <= 4096 + INTERNAL_HEAP_RESERVE) {
    return false;
  }
  BaseType_t ok = xTaskCreatePinnedToCore(palmWorkerTask, "palm_c0", 4096, nullptr, 1, &s_workerTask, 0);
  if (ok != pdPASS) {
    s_workerTask = nullptr;
    return false;
  }
  return true;
}

static void normalize512(float *v) {
  double sum=0;
  for (int i=0;i<PALM_EMBED;i++) sum += (double)v[i]*v[i];
  float denom = sqrtf((float)sum);
  if (denom<1e-12f) return;
  for (int i=0;i<PALM_EMBED;i++) v[i]/=denom;
}

// Exact NormSingleROI positive-mask rule from source project's preprocessing.py,
// applied after a source-specific 64x64 grayscale ROI has been produced.
static bool normalizeInput(const uint8_t *pixels, float *out) {
  double sum=0;
  int n=0;
  for(int i=0;i<4096;i++) {
    if(pixels[i]) { sum += pixels[i]/255.0; n++; }
  }
  if(n < 4) return false;
  double mean=sum/n, var=0;
  for(int i=0;i<4096;i++) if(pixels[i]) {
    double x=pixels[i]/255.0-mean;
    var+=x*x;
  }
  float stdValue=sqrtf((float)(var/(n-1))); // torch.std correction=1
  for(int i=0;i<4096;i++)
    out[i]=pixels[i] ? (float)((pixels[i]/255.0-mean)/(stdValue+1e-6f)):0.0f;
  return true;
}

struct Tensor {
  float *p=nullptr;
  int c=0,h=0,w=0;
};
static Tensor createTensor(int c,int h,int w) {
  Tensor t;
  t.p=allocFloats((size_t)c*h*w);
  if(t.p){t.c=c;t.h=h;t.w=w;}
  return t;
}
static void releaseTensor(Tensor &t) {
  releaseFloats(t.p); t=Tensor{};
}

// Streamed Gabor: 32 precomputed 15x15 trainable kernels, ReLU -> max across
// kernels. Produces ONE 64x64 response instead of a 32x64x64 tensor.
static Tensor streamedGabor(const Tensor &in) {
  if(!in.p||in.c!=1||in.w!=64||in.h!=64) return {};
  Tensor out=createTensor(1,64,64);
  if(!out.p) return {};
  memset(out.p,0,64*64*sizeof(float));

  // Fast internal-DRAM padded path (+ optional dual-core parallel filter sweep)
  constexpr int PAD_W = 78;
  float *inPad = (float*)allocInternalRespectingReserve((size_t)PAD_W * PAD_W * sizeof(float));
  if (inPad) {
    memset(inPad, 0, (size_t)PAD_W * PAD_W * sizeof(float));
    for (int y = 0; y < 64; y++) {
      memcpy(inPad + (size_t)(y + 7) * PAD_W + 7, in.p + (size_t)y * 64, 64 * sizeof(float));
    }

    float *out1 = nullptr;
    if (ensurePalmWorker()) {
      out1 = (float*)allocInternalRespectingReserve(64 * 64 * sizeof(float));
    }

    s_gaborJob.inPad = inPad;
    s_gaborJob.out0 = out.p;
    s_gaborJob.out1 = out1;
    taskENTER_CRITICAL(&s_gaborMux);
    s_gaborJob.nextFilter = 0;
    taskEXIT_CRITICAL(&s_gaborMux);

    if (out1) {
      memset(out1, 0, 64 * 64 * sizeof(float));
      xSemaphoreTake(s_workerDoneSem, 0);
      xSemaphoreGive(s_workerStartSem);
      runGaborWorkLoop(false);
      xSemaphoreTake(s_workerDoneSem, portMAX_DELAY);
      for (int i = 0; i < 4096; i++) {
        if (out1[i] > out.p[i]) out.p[i] = out1[i];
      }
      heap_caps_free(out1);
    } else {
      runGaborWorkLoop(false);
    }

    heap_caps_free(inPad);
    for(int i=0;i<4096;i++) {
      out.p[i]=out.p[i]*g_gbn_slope+g_gbn_bias;
    }
    return out;
  }

  // Fallback path if internal SRAM is heavily committed
  constexpr int TILE_X=8;
  for(int g=0;g<32;g++) {
    float kernel[225];
    memcpy(kernel, g_gabor_bank+g*225, sizeof(kernel));
    for(int y=0;y<64;y++) {
      const int kyBegin = y < 7 ? 7-y : 0;
      const int kyEnd = y+7 >= 64 ? 64+7-y : 15;
      for(int tileX=0;tileX<64;tileX+=TILE_X) {
        float acc[TILE_X]={0};
        const int tileCount=(tileX+TILE_X<=64)?TILE_X:64-tileX;
        for(int ky=kyBegin;ky<kyEnd;ky++) {
          const float *row=in.p+(y+ky-7)*64;
          for(int kx=0;kx<15;kx++) {
            const int dx=kx-7;
            int xBegin=tileX;
            if(dx<0 && xBegin < -dx) xBegin=-dx;
            int xEnd=tileX+tileCount;
            if(dx>0 && xEnd > 64-dx) xEnd=64-dx;
            if(xBegin>=xEnd)continue;
            const float weight=kernel[ky*15+kx];
            const float *pixel=row+xBegin+dx;
            for(int x=xBegin;x<xEnd;x++) {
              acc[x-tileX]+=(*pixel++)*weight;
            }
          }
        }
        for(int x=0;x<tileCount;x++) {
          int index=y*64+tileX+x;
          if(acc[x]>out.p[index])out.p[index]=acc[x];
        }
      }
      if(!(y&15))yield();
    }
  }
  // Original model: Gabor -> ReLU -> CompetitivePool -> BN(1 channel).
  for(int i=0;i<4096;i++) {
    out.p[i]=out.p[i]*g_gbn_slope+g_gbn_bias;
  }
  return out;
}

// Conv + BatchNorm fused at EXPORT time, ReLU at runtime.
// Weight-only per-output-channel INT8: wfloat ~= q_weight * scales[oc].
// Zero-padded internal SRAM strip + 4-channel accumulator keeps inner loop 100% in DRAM/FPU
// and eliminates repeated PSRAM feature-map thrashing while preserving exact (ic, ky, kx) order.
static void conv3x3Strip4(const Tensor &in, Tensor &out, const QuantLayerDef &layer,
                          int oc, int yBegin, int curH, float *scratch) {
  const int W = in.w, H = in.h, hw = H * W;
  const int stripPixels = curH * W;
  const int PW = W + 2;

  float *acc0 = scratch;
  float *acc1 = acc0 + stripPixels;
  float *acc2 = acc1 + stripPixels;
  float *acc3 = acc2 + stripPixels;
  memset(acc0, 0, (size_t)stripPixels * 4 * sizeof(float));

  float *inStrip = scratch + (size_t)4 * CONV_STRIP_PIXELS;
  if (yBegin == 0) {
    memset(inStrip, 0, (size_t)PW * sizeof(float));
  }
  if (yBegin + curH == H) {
    memset(inStrip + (size_t)(curH + 1) * PW, 0, (size_t)PW * sizeof(float));
  }
  for (int ry = 0; ry < curH + 2; ry++) {
    float *r = inStrip + (size_t)ry * PW;
    r[0] = 0.0f;
    r[W + 1] = 0.0f;
  }

  const int srcYStart = (yBegin == 0) ? 0 : (yBegin - 1);
  const int srcYEnd = (yBegin + curH == H) ? (H - 1) : (yBegin + curH);
  const int dstRowOffset = (yBegin == 0) ? 1 : 0;
  const int numCopyRows = srcYEnd - srcYStart + 1;

  const int weightsPerOutput = layer.inputChannels * 9;
  const int8_t *weights0 = layer.weights + (size_t)(oc + 0) * weightsPerOutput;
  const int8_t *weights1 = layer.weights + (size_t)(oc + 1) * weightsPerOutput;
  const int8_t *weights2 = layer.weights + (size_t)(oc + 2) * weightsPerOutput;
  const int8_t *weights3 = layer.weights + (size_t)(oc + 3) * weightsPerOutput;

  for (int ic = 0; ic < in.c; ic++) {
    const float *img = in.p + (size_t)ic * hw + (size_t)srcYStart * W;
    float *dst = inStrip + (size_t)dstRowOffset * PW + 1;
    for (int sr = 0; sr < numCopyRows; sr++) {
      memcpy(dst, img, (size_t)W * sizeof(float));
      img += W;
      dst += PW;
    }

    const int8_t *f0 = weights0 + (size_t)ic * 9;
    const int8_t *f1 = weights1 + (size_t)ic * 9;
    const int8_t *f2 = weights2 + (size_t)ic * 9;
    const int8_t *f3 = weights3 + (size_t)ic * 9;
    float w0[9], w1[9], w2[9], w3[9];
    for (int t = 0; t < 9; t++) {
      w0[t] = (float)f0[t];
      w1[t] = (float)f1[t];
      w2[t] = (float)f2[t];
      w3[t] = (float)f3[t];
    }

    for (int ry = 0; ry < curH; ry++) {
      const float *p0 = inStrip + (size_t)ry * PW;
      const float *p1 = p0 + PW;
      const float *p2 = p1 + PW;
      float *a0 = acc0 + (size_t)ry * W;
      float *a1 = acc1 + (size_t)ry * W;
      float *a2 = acc2 + (size_t)ry * W;
      float *a3 = acc3 + (size_t)ry * W;
      for (int x = 0; x < W; x++) {
        float s0 = a0[x], s1 = a1[x], s2 = a2[x], s3 = a3[x];
        #define CONV_TAP(idx, val) do { \
          const float v = (val); \
          s0 += v * w0[idx]; s1 += v * w1[idx]; \
          s2 += v * w2[idx]; s3 += v * w3[idx]; \
        } while (0)
        CONV_TAP(0, p0[x]);     CONV_TAP(1, p0[x + 1]); CONV_TAP(2, p0[x + 2]);
        CONV_TAP(3, p1[x]);     CONV_TAP(4, p1[x + 1]); CONV_TAP(5, p1[x + 2]);
        CONV_TAP(6, p2[x]);     CONV_TAP(7, p2[x + 1]); CONV_TAP(8, p2[x + 2]);
        #undef CONV_TAP
        a0[x] = s0; a1[x] = s1; a2[x] = s2; a3[x] = s3;
      }
    }
  }

  const float scale0 = layer.scales[oc + 0], bias0 = layer.biases[oc + 0];
  const float scale1 = layer.scales[oc + 1], bias1 = layer.biases[oc + 1];
  const float scale2 = layer.scales[oc + 2], bias2 = layer.biases[oc + 2];
  const float scale3 = layer.scales[oc + 3], bias3 = layer.biases[oc + 3];
  const size_t yOff = (size_t)yBegin * W;
  float *out0 = out.p + (size_t)(oc + 0) * hw + yOff;
  float *out1 = out.p + (size_t)(oc + 1) * hw + yOff;
  float *out2 = out.p + (size_t)(oc + 2) * hw + yOff;
  float *out3 = out.p + (size_t)(oc + 3) * hw + yOff;
  for (int p = 0; p < stripPixels; p++) {
    float v0 = acc0[p] * scale0 + bias0;
    float v1 = acc1[p] * scale1 + bias1;
    float v2 = acc2[p] * scale2 + bias2;
    float v3 = acc3[p] * scale3 + bias3;
    out0[p] = v0 > 0.0f ? v0 : 0.0f;
    out1[p] = v1 > 0.0f ? v1 : 0.0f;
    out2[p] = v2 > 0.0f ? v2 : 0.0f;
    out3[p] = v3 > 0.0f ? v3 : 0.0f;
  }
}

static Tensor convolution(const Tensor &in, const QuantLayerDef &layer, float *convScratch) {
  if(!in.p || in.c!=layer.inputChannels) return {};
  const int k=layer.kernel, radius=k/2, hw=in.h*in.w;
  Tensor out=createTensor(layer.outputChannels,in.h,in.w);
  if(!out.p)return {};

  if (k == 3 && (layer.outputChannels & 3) == 0 && in.w <= CONV_MAX_W && convScratch) {
    for (int oc = 0; oc < layer.outputChannels; oc += 4) {
      for (int yBegin = 0; yBegin < in.h; yBegin += CONV_STRIP_H) {
        const int curH = (yBegin + CONV_STRIP_H <= in.h) ? CONV_STRIP_H : (in.h - yBegin);
        conv3x3Strip4(in, out, layer, oc, yBegin, curH, convScratch);
        yield();
      }
    }
    return out;
  }

  // Fallback tiled 3x3 path if scratch was unavailable
  if(k==3 && (layer.outputChannels&3)==0) {
    constexpr int OUTPUT_TILE=4;
    constexpr int TILE_X=8;
    const int weightsPerOutput=layer.inputChannels*9;
    for(int oc=0;oc<layer.outputChannels;oc+=OUTPUT_TILE) {
      const int8_t *weights0=layer.weights+(size_t)(oc+0)*weightsPerOutput;
      const int8_t *weights1=layer.weights+(size_t)(oc+1)*weightsPerOutput;
      const int8_t *weights2=layer.weights+(size_t)(oc+2)*weightsPerOutput;
      const int8_t *weights3=layer.weights+(size_t)(oc+3)*weightsPerOutput;
      const float scale0=layer.scales[oc+0], scale1=layer.scales[oc+1];
      const float scale2=layer.scales[oc+2], scale3=layer.scales[oc+3];
      const float bias0=layer.biases[oc+0], bias1=layer.biases[oc+1];
      const float bias2=layer.biases[oc+2], bias3=layer.biases[oc+3];
      float *out0=out.p+(size_t)(oc+0)*hw;
      float *out1=out.p+(size_t)(oc+1)*hw;
      float *out2=out.p+(size_t)(oc+2)*hw;
      float *out3=out.p+(size_t)(oc+3)*hw;

      for(int y=0;y<in.h;y++) {
        const int kyBegin=(y==0)?1:0;
        const int kyEnd=(y==in.h-1)?2:3;
        for(int tileX=0;tileX<in.w;tileX+=TILE_X) {
          const int tileCount=(tileX+TILE_X<=in.w)?TILE_X:in.w-tileX;
          float acc0[TILE_X]={0},acc1[TILE_X]={0};
          float acc2[TILE_X]={0},acc3[TILE_X]={0};

          for(int ic=0;ic<in.c;ic++) {
            const float *image=in.p+(size_t)ic*hw;
            const int8_t *filter0=weights0+(size_t)ic*9;
            const int8_t *filter1=weights1+(size_t)ic*9;
            const int8_t *filter2=weights2+(size_t)ic*9;
            const int8_t *filter3=weights3+(size_t)ic*9;
            for(int ky=kyBegin;ky<kyEnd;ky++) {
              const int inputY=y+ky-1;
              const float *row=image+inputY*in.w;
              const int tapRow=ky*3;
              for(int kx=0;kx<3;kx++) {
                const int dx=kx-1;
                int xBegin=tileX;
                if(dx<0 && xBegin==0)xBegin=1;
                int xEnd=tileX+tileCount;
                if(dx>0 && xEnd>=in.w)xEnd=in.w-1;
                if(xBegin>=xEnd)continue;

                const float w0=(float)filter0[tapRow+kx];
                const float w1=(float)filter1[tapRow+kx];
                const float w2=(float)filter2[tapRow+kx];
                const float w3=(float)filter3[tapRow+kx];
                const float *pixel=row+xBegin+dx;
                for(int x=xBegin;x<xEnd;x++) {
                  const int t=x-tileX;
                  const float value=*pixel++;
                  acc0[t]+=value*w0; acc1[t]+=value*w1;
                  acc2[t]+=value*w2; acc3[t]+=value*w3;
                }
              }
            }
          }

          const int outputOffset=y*in.w+tileX;
          for(int x=0;x<tileCount;x++) {
            const int index=outputOffset+x;
            float v0=acc0[x]*scale0+bias0;
            float v1=acc1[x]*scale1+bias1;
            float v2=acc2[x]*scale2+bias2;
            float v3=acc3[x]*scale3+bias3;
            out0[index]=v0>0?v0:0;
            out1[index]=v1>0?v1:0;
            out2[index]=v2>0?v2:0;
            out3[index]=v3>0?v3:0;
          }
        }
        if(!(y&15))yield();
      }
    }
    return out;
  }

  // Reference path for any future layer shape not covered by the optimized
  // 3x3/four-channel kernel.
  for(int oc=0;oc<layer.outputChannels;oc++) {
    const int8_t *weights=layer.weights+(size_t)oc*layer.inputChannels*k*k;
    float sc=layer.scales[oc],bias=layer.biases[oc];
    for(int y=0;y<in.h;y++) {
      for(int x=0;x<in.w;x++) {
        float acc=0;
        for(int ic=0;ic<in.c;ic++) {
          const float *img=in.p+(size_t)ic*hw;
          const int8_t *filter=weights+(size_t)ic*k*k;
          for(int ky=0;ky<k;ky++) {
            int iy=y+ky-radius;
            if(iy<0||iy>=in.h)continue;
            for(int kx=0;kx<k;kx++) {
              int ix=x+kx-radius;
              if(ix<0||ix>=in.w)continue;
              acc+=img[iy*in.w+ix]*(float)filter[ky*k+kx];
            }
          }
        }
        float v=acc*sc+bias;
        out.p[(size_t)oc*hw+y*in.w+x]=v>0?v:0;
      }
      if((y&15)==0)yield();
    }
    if((oc&3)==0)yield();
  }
  return out;
}

static Tensor maxPool2(const Tensor &in) {
  if(!in.p||in.h%2||in.w%2)return {};
  const int ow = in.w / 2, oh = in.h / 2;
  Tensor out=createTensor(in.c, oh, ow);
  if(!out.p)return {};
  const int a = in.h * in.w, b = oh * ow;
  for (int c = 0; c < in.c; c++) {
    const float *srcBase = in.p + (size_t)c * a;
    float *dst = out.p + (size_t)c * b;
    for (int y = 0; y < oh; y++) {
      const float *r0 = srcBase + (size_t)(y * 2) * in.w;
      const float *r1 = r0 + in.w;
      for (int x = 0; x < ow; x++) {
        const int sx = x * 2;
        const float m0 = fmaxf(r0[sx], r0[sx + 1]);
        const float m1 = fmaxf(r1[sx], r1[sx + 1]);
        *dst++ = fmaxf(m0, m1);
      }
    }
  }
  return out;
}

static bool block(Tensor &cur, int firstLayer, int pool,
                  int8_t *weightScratch, size_t weightScratchBytes,
                  float *convScratch) {
  for(int j=0;j<2;j++) {
    const int idx = firstLayer + j;
    QuantLayerDef layer = g_layers[idx];
    bool ownsWeights = false;
    if (!layer.weights) {
      const CompressedBlob &blob = g_layer_blobs[idx];
      int8_t *unpacked = unpackWeights(blob.data, blob.zLen, blob.rawLen,
                                       weightScratch, weightScratchBytes, &ownsWeights);
      if (!unpacked) return false;
      layer.weights = unpacked;
    }
    Tensor next = convolution(cur, layer, convScratch);
    if (ownsWeights && layer.weights) heap_caps_free((void*)layer.weights);
    if(!next.p)return false;
    releaseTensor(cur);
    cur=next;
  }
  if(pool) {
    Tensor next=maxPool2(cur);
    if(!next.p)return false;
    releaseTensor(cur);
    cur=next;
  }
  return true;
}

// AdaptiveAvgPool2d((2,2)) on block4 output 256x8x8.
static bool poolToFcInput(const Tensor &t,float pooled[1024]) {
  if(t.c!=256||t.h!=8||t.w!=8||!t.p)return false;
  for(int c=0;c<256;c++)for(int ry=0;ry<2;ry++)for(int rx=0;rx<2;rx++) {
    float sum=0;
    for(int y=ry*4;y<ry*4+4;y++)for(int x=rx*4;x<rx*4+4;x++)
      sum+=t.p[c*64+y*8+x];
    pooled[c*4+ry*2+rx]=sum/16.0f;
  }
  return true;
}

static bool fullyConnected(const float pooled[1024], float z[512],
                           int8_t *weightScratch, size_t weightScratchBytes) {
  bool ownsWeights = false;
  int8_t *fcW = unpackWeights(g_fc_weights_z, g_fc_weights_z_len, g_fc_weights_raw_len,
                              weightScratch, weightScratchBytes, &ownsWeights);
  if (!fcW) return false;
  for(int oc=0;oc<512;oc++) {
    const int8_t* weights=fcW+(size_t)oc*1024;
    float acc=0;
    for(int i=0;i<1024;i+=4) {
      acc+=pooled[i+0]*(float)weights[i+0];
      acc+=pooled[i+1]*(float)weights[i+1];
      acc+=pooled[i+2]*(float)weights[i+2];
      acc+=pooled[i+3]*(float)weights[i+3];
    }
    z[oc]=acc*g_fc_scales[oc]+g_fc_biases[oc];
    if((oc&63)==0)yield();
  }
  if (ownsWeights) heap_caps_free(fcW);
  normalize512(z);
  return true;
}

static bool palmbridgeBlend(float z[512],
                            int8_t *weightScratch, size_t weightScratchBytes) {
  bool ownsWeights = false;
  int8_t *pW = unpackWeights(g_p_weights_z, g_p_weights_z_len, g_p_weights_raw_len,
                             weightScratch, weightScratchBytes, &ownsWeights);
  if (!pW) return false;
  int chosen=-1;
  float best=INFINITY;
  for(int row=0;row<512;row++) {
    const int8_t* weights=pW+(size_t)row*512;
    const float factor=g_p_scales[row];
    float dist=0;
    for(int i=0;i<512;i+=4) {
      const float d0=z[i+0]-(float)weights[i+0]*factor; dist+=d0*d0;
      const float d1=z[i+1]-(float)weights[i+1]*factor; dist+=d1*d1;
      const float d2=z[i+2]-(float)weights[i+2]*factor; dist+=d2*d2;
      const float d3=z[i+3]-(float)weights[i+3]*factor; dist+=d3*d3;
    }
    if(dist<best){best=dist;chosen=row;}
    if((row&63)==0)yield();
  }
  if(chosen>=0) {
    const int8_t* weights=pW+(size_t)chosen*512;
    const float factor=g_p_scales[chosen];
    for(int i=0;i<512;i++)z[i]=0.7f*z[i]+0.3f*(float)weights[i]*factor;
    normalize512(z);
  }
  if (ownsWeights) heap_caps_free(pW);
  return true;
}
#endif

bool palmPredict(const uint8_t* roi64,PalmPrediction &result) {
  result=PalmPrediction{};
#if !PALM_MODEL_AVAILABLE
  Serial.println("[MODEL] FAILED CLOSED: trained Compact ROI64 weights not exported");
  return false;
#else
  if(!roi64)return false;
  const unsigned long start=millis();
  Tensor cur=createTensor(1,64,64);
  if(!cur.p){Serial.println("[OOM] Cannot allocate normalized input");return false;}
  if(!normalizeInput(roi64,cur.p)){releaseTensor(cur);return false;}
  Tensor g=streamedGabor(cur);
  releaseTensor(cur);
  if(!g.p){Serial.println("[OOM] Gabor");return false;}
  cur=g;

  // Allocate ONE reusable PSRAM buffer for all inflated weight blobs (eliminates 9 malloc/free cycles)
  size_t maxWeightBytes = g_fc_weights_raw_len;
  if (g_p_weights_raw_len > maxWeightBytes) maxWeightBytes = g_p_weights_raw_len;
  for (int i = 0; i < 8; i++) {
    if (g_layer_blobs[i].rawLen > maxWeightBytes) maxWeightBytes = g_layer_blobs[i].rawLen;
  }
  int8_t *weightScratch = (int8_t*)heap_caps_malloc(maxWeightBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!weightScratch) maxWeightBytes = 0;

  float *convScratch = allocFloats(CONV_SCRATCH_FLOATS);

  for(int stage=0;stage<4;stage++) {
    if(!block(cur,stage*2,stage<3,weightScratch,maxWeightBytes,convScratch)) {
      Serial.printf("[OOM/RUNTIME] convolution stage %d\n",stage+1);
      releaseFloats(convScratch);
      if(weightScratch) heap_caps_free(weightScratch);
      releaseTensor(cur);
      return false;
    }
    Serial.printf("[MODEL] block%d: %d x %d x %d | free PSRAM=%u\n",
      stage+1,cur.c,cur.h,cur.w,(unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  }
  releaseFloats(convScratch);

  float *pooled=allocFloats(1024),*z=allocFloats(512);
  if(!pooled||!z){
    releaseFloats(pooled);releaseFloats(z);
    if(weightScratch) heap_caps_free(weightScratch);
    releaseTensor(cur);
    return false;
  }
  bool good=poolToFcInput(cur,pooled);
  releaseTensor(cur);
  if(!good){
    releaseFloats(pooled);releaseFloats(z);
    if(weightScratch) heap_caps_free(weightScratch);
    return false;
  }
  if(!fullyConnected(pooled,z,weightScratch,maxWeightBytes)){
    releaseFloats(pooled);releaseFloats(z);
    if(weightScratch) heap_caps_free(weightScratch);
    return false;
  }
  releaseFloats(pooled);
  if(!palmbridgeBlend(z,weightScratch,maxWeightBytes)){
    releaseFloats(z);
    if(weightScratch) heap_caps_free(weightScratch);
    return false;
  }
  if(weightScratch) heap_caps_free(weightScratch);

  int bestIndex=-1;
  for(int k=0;k<4;k++) {
    float s=0;
    for(int i=0;i<512;i++) s+=z[i]*g_centroids[k*512+i];
    result.cosine[k]=s;
    if(bestIndex<0||s>result.cosine[bestIndex]) bestIndex=k;
  }
  releaseFloats(z);
  if(bestIndex<0)return false;
  float second=-2;
  for(int k=0;k<4;k++)if(k!=bestIndex&&result.cosine[k]>second)
    second=result.cosine[k];
  result.person=bestIndex+1;
  result.best=result.cosine[bestIndex];
  result.margin=result.best-second;
  result.latencyMs=millis()-start;
  result.valid=true;
  return true;
#endif
}
