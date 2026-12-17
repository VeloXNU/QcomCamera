/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_AE_AWB_H
#define QCOM_CAMERA_AE_AWB_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void qcom_cam_clamp_exposure(
    uint32_t minVts,
    uint32_t targetVts,
    uint32_t gainUnity,
    uint32_t gainMax,
    uint32_t *expLines,
    uint32_t *gain,
    uint32_t *vtsOut) {
    const uint32_t kMargin = 40u;
    uint32_t g = *gain;
    uint32_t e = *expLines;
    uint32_t v = targetVts ? targetVts : minVts;
    if (v < minVts) v = minVts;
    if (v > 0xffe0u) v = 0xffe0u;

    if (g < gainUnity) g = gainUnity;
    if (g > gainMax) g = gainMax;
    if (e < 8u) e = 8u;
    uint32_t maxExp = (v > kMargin) ? (v - kMargin) : 16u;
    if (e > maxExp) e = maxExp;

    *expLines = e;
    *gain = g;
    *vtsOut = v;
}

static inline bool qcom_cam_ae_step(
    uint32_t avgGreen10,
    uint32_t curExp,
    uint32_t curGain,
    uint32_t minVts,
    uint32_t targetVts,
    uint32_t gainUnity,
    uint32_t gainMax,
    uint32_t *outExp,
    uint32_t *outGain,
    uint32_t *outVts) {
    const uint32_t baseVts = (targetVts >= minVts && targetVts <= 0xffe0u) ? targetVts : minVts;
    const uint32_t targetG = 160u;
    if (avgGreen10 < 8u) avgGreen10 = 8u;
    if (avgGreen10 >= 120u && avgGreen10 <= 215u) {
        if (curExp <= (baseVts > 40u ? baseVts - 40u : 1000u)) return false;
    }

    uint32_t ratioQ10 = (targetG << 10) / avgGreen10;
    if (ratioQ10 > 1536u) ratioQ10 = 1536u;
    if (ratioQ10 < 666u) ratioQ10 = 666u;
    uint32_t dampedQ10 = 1024u + ((int32_t)ratioQ10 - 1024) / 2;

    uint64_t product = (((uint64_t)curExp * (uint64_t)curGain) * (uint64_t)dampedQ10) >> 10;
    uint32_t maxExp = baseVts > 40u ? (baseVts - 40u) : 1000u;
    uint32_t newExp = curExp;
    uint32_t newGain = curGain;

    if (product <= (uint64_t)maxExp * gainUnity) {
        newGain = gainUnity;
        newExp = (uint32_t)(product / gainUnity);
        if (newExp < 16u) newExp = 16u;
    } else {
        newExp = maxExp;
        newGain = (uint32_t)(product / maxExp);
        if (newGain < gainUnity) newGain = gainUnity;
        if (newGain > gainMax) newGain = gainMax;
    }
    if (newExp == curExp && newGain == curGain && baseVts == minVts) return false;
    *outExp = newExp;
    *outGain = newGain;
    *outVts = baseVts;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_AE_AWB_H */
