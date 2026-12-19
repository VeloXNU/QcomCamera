/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_ISP_PARAMS_H
#define QCOM_ISP_PARAMS_H

#ifdef __METAL_VERSION__
#include <metal_stdlib>
using namespace metal;
typedef uint qcam_u32;
#else
#include <stdint.h>
typedef uint32_t qcam_u32;
#endif

#define QCOM_ISP_FLAG_VIDEO_RANGE (1u << 0)
#define QCOM_ISP_FLAG_HQ_DEMOSAIC (1u << 1)
#define QCOM_ISP_FLAG_GDC         (1u << 2)
#define QCOM_ISP_FLAG_STATS       (1u << 3)
#define QCOM_ISP_FLAG_ROT90_CW    (1u << 4)

struct QcomIspParamsV2 {
    qcam_u32 srcW;
    qcam_u32 srcH;
    qcam_u32 srcStride;
    qcam_u32 dstW;
    qcam_u32 dstH;
    qcam_u32 cropX0;
    qcam_u32 cropY0;
    qcam_u32 cropW;
    qcam_u32 cropH;
    qcam_u32 tileY0;
    qcam_u32 tileH;
    qcam_u32 bayer;
    qcam_u32 blackLevel;
    qcam_u32 flags;
    float rGain;
    float gGain;
    float bGain;
    float pad0;
    float ccm[12];
    float gdcK1;
    float gdcK2;
    float pad1;
    float pad2;
};

struct QcomIspConvertParams {
    qcam_u32 srcW;
    qcam_u32 srcH;
    qcam_u32 dstW;
    qcam_u32 dstH;
    qcam_u32 flags;
    qcam_u32 pad0;
    qcam_u32 pad1;
    qcam_u32 pad2;
};

#define QCOM_ISP_STATS_WORDS 8u

#endif /* QCOM_ISP_PARAMS_H */
