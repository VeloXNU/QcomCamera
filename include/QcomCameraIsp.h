/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_ISP_H
#define QCOM_CAMERA_ISP_H

#include <stdbool.h>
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
    uint32_t aeFrames;
    bool initialized;
} QcomIspState;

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

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_ISP_H */
