/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_ISP_H
#define QCOM_CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomIspState {
    float rGain;
    float gGain;
    float bGain;
    uint32_t avgY;
    uint32_t avgGreen10;
    uint32_t focusMetric;
    uint32_t aeFrames;
    bool initialized;
} QcomIspState;

typedef struct QcomIspGpuStats {
    bool valid;
    uint32_t rAvg;
    uint32_t gAvg;
    uint32_t bAvg;
    uint32_t yAvg;
    uint32_t sharp;
    uint32_t g10Avg;
} QcomIspGpuStats;

typedef struct QcomIspRenderOpts {
    uint32_t sensorIdx;
    int32_t ringSlot;
    size_t slotBytes;
    const float *ccm;
    float gdcK1;
    float gdcK2;
    float zoomFactor;
    bool gdcEnable;
    bool highQuality;
    bool enableStats;
    uint32_t stripCount;
} QcomIspRenderOpts;

void qcom_isp_init(QcomIspState *st);

void qcom_isp_compute_aspect_crop(
    uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
    uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch);

void qcom_isp_update_stats_raw10(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel, QcomIspState *st);

void qcom_isp_process_nv12(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *yPlane, uint32_t yStride,
    uint8_t *uvPlane, uint32_t uvStride,
    uint32_t dstW, uint32_t dstH,
    QcomIspState *st, bool highQuality);

void qcom_isp_process_bgra(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *bgra, uint32_t bgraStride,
    uint32_t dstW, uint32_t dstH,
    QcomIspState *st);

bool qcom_isp_ae_update(
    const QcomIspState *st,
    uint32_t curExp, uint32_t curGain, uint32_t minVts, uint32_t targetVts,
    uint32_t gainUnity, uint32_t gainMax,
    uint32_t *outExp, uint32_t *outGain, uint32_t *outVts);

static inline void qcom_isp_apply_gpu_stats(const QcomIspGpuStats *stats, QcomIspState *st) {
    if (!stats || !stats->valid || !st) return;
    st->avgY = stats->yAvg;
    st->avgGreen10 = stats->g10Avg;
    st->focusMetric = stats->sharp;
    if (stats->rAvg > 4u && stats->gAvg > 4u && stats->bAvg > 4u) {
        float targetR = st->rGain * ((float)stats->gAvg / (float)stats->rAvg);
        float targetB = st->bGain * ((float)stats->gAvg / (float)stats->bAvg);
        if (targetR < 0.8f) targetR = 0.8f;
        if (targetR > 3.2f) targetR = 3.2f;
        if (targetB < 0.8f) targetB = 0.8f;
        if (targetB > 3.2f) targetB = 3.2f;
        st->rGain = st->rGain * 0.85f + targetR * 0.15f;
        st->bGain = st->bGain * 0.85f + targetB * 0.15f;
    }
    ++st->aeFrames;
}

#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>

bool qcom_metal_isp_render_ex(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    QcomIspState *st,
    const QcomIspRenderOpts *opts);

bool qcom_metal_isp_render_async(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    const QcomIspState *st,
    const QcomIspRenderOpts *opts,
    void (*completionCb)(void *ctx, bool ok, double gpuMs, const QcomIspGpuStats *stats),
    void *completionCtx);

bool qcom_metal_isp_process_pixelbuffer(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    QcomIspState *st);

bool qcom_metal_nv12_to_bgra(CVPixelBufferRef srcPb, CVPixelBufferRef dstBgraPb);
bool qcom_metal_scale_rotate_nv12(CVPixelBufferRef srcPb, CVPixelBufferRef dstPb, bool rot90);
double qcom_metal_isp_last_ms(bool isStill);
#endif

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_ISP_H */
