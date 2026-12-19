/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_ZOOM_CONTROLLER_H
#define QCOM_CAMERA_ZOOM_CONTROLLER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomZoomState {
    float targetZoom;
    float currentZoom;
    float minZoom;
    float maxZoom;
    float smoothAlpha;
} QcomZoomState;

static inline float qcom_zoom_clamp_f(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline void qcom_zoom_init(QcomZoomState *z, float minZ, float maxZ) {
    if (!z) return;
    if (minZ < 1.0f) minZ = 1.0f;
    if (maxZ < minZ) maxZ = minZ;
    z->minZoom = minZ;
    z->maxZoom = maxZ;
    z->targetZoom = minZ;
    z->currentZoom = minZ;
    z->smoothAlpha = 0.35f;
}

static inline void qcom_zoom_set_target(QcomZoomState *z, float target) {
    if (!z) return;
    z->targetZoom = qcom_zoom_clamp_f(target, z->minZoom, z->maxZoom);
}

static inline float qcom_zoom_step(QcomZoomState *z) {
    if (!z) return 1.0f;
    float diff = z->targetZoom - z->currentZoom;
    if (diff < 0.0f ? -diff < 0.005f : diff < 0.005f) {
        z->currentZoom = z->targetZoom;
    } else {
        z->currentZoom += diff * z->smoothAlpha;
    }
    return z->currentZoom;
}

/* Computes aspect-matched + digital-zoom crop rectangle with strictly even alignment for Bayer preservation. */
static inline void qcom_zoom_compute_crop(
    uint32_t srcW,
    uint32_t srcH,
    uint32_t dstW,
    uint32_t dstH,
    float zoom,
    uint32_t *outX0,
    uint32_t *outY0,
    uint32_t *outW,
    uint32_t *outH) {
    uint32_t cw = srcW;
    uint32_t ch = srcH;
    uint32_t cx = 0u;
    uint32_t cy = 0u;

    if (srcW > 16u && srcH > 16u && dstW > 0u && dstH > 0u) {
        const uint64_t lhs = (uint64_t)srcW * (uint64_t)dstH;
        const uint64_t rhs = (uint64_t)dstW * (uint64_t)srcH;
        if (lhs > rhs) {
            cw = (uint32_t)(rhs / (uint64_t)dstH);
            cw &= ~1u;
            if (cw < 16u) cw = srcW & ~1u;
            cx = (srcW - cw) / 2u;
        } else if (lhs < rhs) {
            ch = (uint32_t)(lhs / (uint64_t)dstW);
            ch &= ~1u;
            if (ch < 16u) ch = srcH & ~1u;
            cy = (srcH - ch) / 2u;
        }

        if (zoom > 1.005f) {
            uint32_t zw = (uint32_t)((float)cw / zoom);
            uint32_t zh = (uint32_t)((float)ch / zoom);
            zw &= ~1u;
            zh &= ~1u;
            if (zw >= 16u && zh >= 16u && zw <= cw && zh <= ch) {
                cx += (cw - zw) / 2u;
                cy += (ch - zh) / 2u;
                cw = zw;
                ch = zh;
            }
        }
    }

    cx &= ~1u;
    cy &= ~1u;
    cw &= ~1u;
    ch &= ~1u;
    if (cw < 2u) cw = 2u;
    if (ch < 2u) ch = 2u;
    if (cx + cw > srcW && srcW >= 2u) cx = (srcW - cw) & ~1u;
    if (cy + ch > srcH && srcH >= 2u) cy = (srcH - ch) & ~1u;

    if (outX0) *outX0 = cx;
    if (outY0) *outY0 = cy;
    if (outW) *outW = cw;
    if (outH) *outH = ch;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_ZOOM_CONTROLLER_H */
