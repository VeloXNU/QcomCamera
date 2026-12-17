/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomCameraIsp.h"
#include "AeAwbControl.h"

#include <math.h>
#include <string.h>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static uint8_t gGammaLut[1024];
static uint8_t gGammaInit = 0;

static void ensure_gamma_lut(void) {
    if (__atomic_load_n(&gGammaInit, __ATOMIC_ACQUIRE)) return;
    for (uint32_t i = 0; i < 1024u; ++i) {
        float x = (float)i / 1023.0f;
        float s = (x <= 0.0031308f) ? (x * 12.92f) : (1.055f * powf(x, 1.0f / 2.4f) - 0.055f);
        int v = (int)(s * 255.0f + 0.5f);
        gGammaLut[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
    __atomic_store_n(&gGammaInit, 1, __ATOMIC_RELEASE);
}

void qcom_isp_init(QcomIspState *st) {
    if (!st) return;
    ensure_gamma_lut();
    st->rGain = 1.45f;
    st->gGain = 1.00f;
    st->bGain = 1.55f;
    st->avgY = 110u;
    st->avgGreen10 = 180u;
    st->aeFrames = 0u;
    st->initialized = true;
}

static inline uint32_t unpack_raw10(const uint8_t *row, uint32_t x) {
    const uint8_t *g = row + (x >> 2) * 5u;
    const uint32_t r = x & 3u;
    return ((uint32_t)g[r] << 2) | (((uint32_t)g[4] >> (r * 2u)) & 3u);
}

static inline void sample_bayer2x2(
    const uint8_t *r0, const uint8_t *r1, uint32_t sx0, uint8_t bayer,
    uint32_t bl, uint32_t scaleBl,
    uint32_t rGainQ8, uint32_t gGainQ8, uint32_t bGainQ8,
    uint8_t *outR, uint8_t *outG, uint8_t *outB) {
    uint32_t p00 = unpack_raw10(r0, sx0);
    uint32_t p01 = unpack_raw10(r0, sx0 + 1u);
    uint32_t p10 = unpack_raw10(r1, sx0);
    uint32_t p11 = unpack_raw10(r1, sx0 + 1u);
    p00 = p00 > bl ? p00 - bl : 0u;
    p01 = p01 > bl ? p01 - bl : 0u;
    p10 = p10 > bl ? p10 - bl : 0u;
    p11 = p11 > bl ? p11 - bl : 0u;

    uint32_t rr, gg, bb;
    switch (bayer & 3u) {
    case 0: /* BGGR */
        bb = p00; gg = (p01 + p10) >> 1; rr = p11; break;
    case 1: /* GBRG */
        gg = (p00 + p11) >> 1; bb = p01; rr = p10; break;
    case 2: /* GRBG */
        gg = (p00 + p11) >> 1; rr = p01; bb = p10; break;
    default: /* RGGB */
        rr = p00; gg = (p01 + p10) >> 1; bb = p11; break;
    }

    rr = (rr * rGainQ8 * scaleBl) >> 18;
    gg = (gg * gGainQ8 * scaleBl) >> 18;
    bb = (bb * bGainQ8 * scaleBl) >> 18;
    if (rr > 1023u) rr = 1023u;
    if (gg > 1023u) gg = 1023u;
    if (bb > 1023u) bb = 1023u;
    *outR = gGammaLut[rr];
    *outG = gGammaLut[gg];
    *outB = gGammaLut[bb];
}

void qcom_isp_compute_aspect_crop(
    uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
    uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch) {
    if (!dstW || !dstH) {
        *cx = 0u; *cy = 0u; *cw = srcW; *ch = srcH;
        return;
    }
    uint64_t lhs = (uint64_t)srcW * dstH;
    uint64_t rhs = (uint64_t)dstW * srcH;
    if (lhs > rhs) {
        uint32_t w = (uint32_t)((rhs / dstH) & ~1ULL);
        *cw = w ? w : srcW;
        *ch = srcH;
        *cx = ((srcW - *cw) / 2u) & ~1u;
        *cy = 0u;
    } else if (rhs > lhs) {
        uint32_t h = (uint32_t)((lhs / dstW) & ~1ULL);
        *cw = srcW;
        *ch = h ? h : srcH;
        *cx = 0u;
        *cy = ((srcH - *ch) / 2u) & ~1u;
    } else {
        *cx = 0u; *cy = 0u; *cw = srcW; *ch = srcH;
    }
}

void qcom_isp_update_stats_raw10(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel, QcomIspState *st) {
    if (!raw10 || !st || srcW < 16u || srcH < 16u) return;
    ensure_gamma_lut();
    if (!st->initialized) qcom_isp_init(st);

    uint64_t sumR = 0, sumG = 0, sumB = 0, cnt = 0;
    const uint32_t yStart = srcH / 8u, yEnd = (srcH * 7u) / 8u;
    const uint32_t xStart = srcW / 8u, xEnd = (srcW * 7u) / 8u;
    for (uint32_t y = yStart & ~1u; y + 1u < yEnd; y += 32u) {
        const uint8_t *r0 = raw10 + (size_t)y * srcStride;
        const uint8_t *r1 = r0 + srcStride;
        for (uint32_t x = xStart & ~1u; x + 1u < xEnd; x += 32u) {
            uint32_t p00 = unpack_raw10(r0, x);
            uint32_t p01 = unpack_raw10(r0, x + 1u);
            uint32_t p10 = unpack_raw10(r1, x);
            uint32_t p11 = unpack_raw10(r1, x + 1u);
            p00 = p00 > blackLevel ? p00 - blackLevel : 0u;
            p01 = p01 > blackLevel ? p01 - blackLevel : 0u;
            p10 = p10 > blackLevel ? p10 - blackLevel : 0u;
            p11 = p11 > blackLevel ? p11 - blackLevel : 0u;
            uint32_t rr, gg, bb;
            switch (bayer & 3u) {
            case 0: bb = p00; gg = (p01 + p10) >> 1; rr = p11; break;
            case 1: gg = (p00 + p11) >> 1; bb = p01; rr = p10; break;
            case 2: gg = (p00 + p11) >> 1; rr = p01; bb = p10; break;
            default: rr = p00; gg = (p01 + p10) >> 1; bb = p11; break;
            }
            sumR += rr;
            sumG += gg;
            sumB += bb;
            ++cnt;
        }
    }
    if (!cnt) return;
    float mr = (float)sumR / (float)cnt;
    float mg = (float)sumG / (float)cnt;
    float mb = (float)sumB / (float)cnt;
    st->avgGreen10 = (uint32_t)(mg + 0.5f);
    if (mr > 8.0f && mg > 8.0f && mb > 8.0f) {
        float targetR = mg / mr;
        float targetB = mg / mb;
        if (targetR < 0.80f) targetR = 0.80f;
        if (targetR > 2.80f) targetR = 2.80f;
        if (targetB < 0.80f) targetB = 0.80f;
        if (targetB > 2.80f) targetB = 2.80f;
        st->rGain = st->rGain * 0.80f + targetR * 0.20f;
        st->bGain = st->bGain * 0.80f + targetB * 0.20f;
        st->gGain = 1.0f;
    }
    uint32_t gi = st->avgGreen10;
    if (gi > 1023u) gi = 1023u;
    st->avgY = gGammaLut[gi];
    ++st->aeFrames;
}

typedef struct Nv12JobCtx {
    const uint8_t *raw10;
    uint32_t srcW, srcH, srcStride;
    uint8_t bayer;
    uint32_t bl, scaleBl;
    uint8_t *yPlane, *uvPlane;
    uint32_t yStride, uvStride;
    uint32_t dstW, dstH;
    uint32_t cropX0, cropY0, cropW, cropH;
    uint32_t rGainQ8, gGainQ8, bGainQ8;
    uint32_t slices;
} Nv12JobCtx;

static void nv12_slice_fn(void *ctxVoid, size_t sliceIdx) {
    const Nv12JobCtx *c = (const Nv12JobCtx *)ctxVoid;
    const uint32_t pairRows = c->dstH >> 1;
    const uint32_t yPairStart = (uint32_t)((pairRows * (uint32_t)sliceIdx) / c->slices);
    const uint32_t yPairEnd = (uint32_t)((pairRows * ((uint32_t)sliceIdx + 1u)) / c->slices);

    for (uint32_t py = yPairStart; py < yPairEnd; ++py) {
        const uint32_t dy0 = py * 2u;
        const uint32_t dy1 = dy0 + 1u;
        uint32_t sy0 = (c->cropY0 + (dy0 * c->cropH) / c->dstH) & ~1u;
        uint32_t sy1 = (c->cropY0 + (dy1 * c->cropH) / c->dstH) & ~1u;
        if (sy0 + 1u >= c->srcH) sy0 = (c->srcH - 2u) & ~1u;
        if (sy1 + 1u >= c->srcH) sy1 = (c->srcH - 2u) & ~1u;

        const uint8_t *row0a = c->raw10 + (size_t)sy0 * c->srcStride;
        const uint8_t *row0b = row0a + c->srcStride;
        const uint8_t *row1a = c->raw10 + (size_t)sy1 * c->srcStride;
        const uint8_t *row1b = row1a + c->srcStride;
        uint8_t *yOut0 = c->yPlane + (size_t)dy0 * c->yStride;
        uint8_t *yOut1 = c->yPlane + (size_t)dy1 * c->yStride;
        uint8_t *uvOut = c->uvPlane + (size_t)py * c->uvStride;

        for (uint32_t dx = 0; dx + 1u < c->dstW; dx += 2u) {
            uint32_t sx0 = (c->cropX0 + (dx * c->cropW) / c->dstW) & ~1u;
            uint32_t sx1 = (c->cropX0 + ((dx + 1u) * c->cropW) / c->dstW) & ~1u;
            if (sx0 + 1u >= c->srcW) sx0 = (c->srcW - 2u) & ~1u;
            if (sx1 + 1u >= c->srcW) sx1 = (c->srcW - 2u) & ~1u;

            uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
            sample_bayer2x2(row0a, row0b, sx0, c->bayer, c->bl, c->scaleBl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r00, &g00, &b00);
            if (sx1 == sx0) {
                r01 = r00; g01 = g00; b01 = b00;
            } else {
                sample_bayer2x2(row0a, row0b, sx1, c->bayer, c->bl, c->scaleBl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r01, &g01, &b01);
            }
            if (sy1 == sy0) {
                r10 = r00; g10 = g00; b10 = b00;
                r11 = r01; g11 = g01; b11 = b01;
            } else {
                sample_bayer2x2(row1a, row1b, sx0, c->bayer, c->bl, c->scaleBl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r10, &g10, &b10);
                if (sx1 == sx0) {
                    r11 = r10; g11 = g10; b11 = b10;
                } else {
                    sample_bayer2x2(row1a, row1b, sx1, c->bayer, c->bl, c->scaleBl, c->rGainQ8, c->gGainQ8, c->bGainQ8, &r11, &g11, &b11);
                }
            }

            yOut0[dx]      = (uint8_t)((77u * r00 + 150u * g00 + 29u * b00) >> 8);
            yOut0[dx + 1u] = (uint8_t)((77u * r01 + 150u * g01 + 29u * b01) >> 8);
            yOut1[dx]      = (uint8_t)((77u * r10 + 150u * g10 + 29u * b10) >> 8);
            yOut1[dx + 1u] = (uint8_t)((77u * r11 + 150u * g11 + 29u * b11) >> 8);

            const int ar = (int)((r00 + r01 + r10 + r11) >> 2);
            const int ag = (int)((g00 + g01 + g10 + g11) >> 2);
            const int ab = (int)((b00 + b01 + b10 + b11) >> 2);
            int u = 128 + (((-43 * ar - 85 * ag + 128 * ab)) >> 8);
            int v = 128 + (((128 * ar - 107 * ag - 21 * ab)) >> 8);
            uvOut[dx]      = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
            uvOut[dx + 1u] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

void qcom_isp_process_nv12(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *yPlane, uint32_t yStride,
    uint8_t *uvPlane, uint32_t uvStride,
    uint32_t dstW, uint32_t dstH,
    QcomIspState *st, bool highQuality) {
    (void)highQuality;
    if (!raw10 || !yPlane || !uvPlane || srcW < 2u || srcH < 2u || dstW < 2u || dstH < 2u) return;
    ensure_gamma_lut();
    if (!st->initialized) qcom_isp_init(st);
    qcom_isp_update_stats_raw10(raw10, srcW, srcH, srcStride, bayer, blackLevel, st);

    uint32_t cx, cy, cw, ch;
    qcom_isp_compute_aspect_crop(srcW, srcH, dstW, dstH, &cx, &cy, &cw, &ch);
    const uint32_t scaleBl = (1023u * 1024u) / (blackLevel < 900u ? (1023u - blackLevel) : 123u);
    Nv12JobCtx ctx = {
        raw10, srcW, srcH, srcStride,
        bayer, blackLevel, scaleBl,
        yPlane, uvPlane, yStride, uvStride,
        dstW, dstH,
        cx, cy, cw, ch,
        (uint32_t)(st->rGain * 256.0f),
        (uint32_t)(st->gGain * 256.0f),
        (uint32_t)(st->bGain * 256.0f),
#ifdef __APPLE__
        4u
#else
        1u
#endif
    };
#ifdef __APPLE__
    dispatch_apply_f(ctx.slices, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &ctx, nv12_slice_fn);
#else
    nv12_slice_fn(&ctx, 0);
#endif
}

typedef struct BgraJobCtx {
    const uint8_t *raw10;
    uint32_t srcW, srcH, srcStride;
    uint8_t bayer;
    uint32_t bl, scaleBl;
    uint8_t *bgra;
    uint32_t bgraStride;
    uint32_t dstW, dstH;
    uint32_t cropX0, cropY0, cropW, cropH;
    uint32_t rGainQ8, gGainQ8, bGainQ8;
    uint32_t slices;
} BgraJobCtx;

static void bgra_slice_fn(void *ctxVoid, size_t sliceIdx) {
    const BgraJobCtx *c = (const BgraJobCtx *)ctxVoid;
    const uint32_t yStart = (uint32_t)((c->dstH * (uint32_t)sliceIdx) / c->slices);
    const uint32_t yEnd = (uint32_t)((c->dstH * ((uint32_t)sliceIdx + 1u)) / c->slices);
    for (uint32_t dy = yStart; dy < yEnd; ++dy) {
        uint32_t sy = (c->cropY0 + (dy * c->cropH) / c->dstH) & ~1u;
        if (sy + 1u >= c->srcH) sy = (c->srcH - 2u) & ~1u;
        const uint8_t *r0 = c->raw10 + (size_t)sy * c->srcStride;
        const uint8_t *r1 = r0 + c->srcStride;
        uint8_t *out = c->bgra + (size_t)dy * c->bgraStride;
        for (uint32_t dx = 0; dx < c->dstW; ++dx) {
            uint32_t sx = (c->cropX0 + (dx * c->cropW) / c->dstW) & ~1u;
            if (sx + 1u >= c->srcW) sx = (c->srcW - 2u) & ~1u;
            uint8_t rr, gg, bb;
            sample_bayer2x2(r0, r1, sx, c->bayer, c->bl, c->scaleBl,
                            c->rGainQ8, c->gGainQ8, c->bGainQ8, &rr, &gg, &bb);
            out[dx * 4u + 0u] = bb;
            out[dx * 4u + 1u] = gg;
            out[dx * 4u + 2u] = rr;
            out[dx * 4u + 3u] = 255u;
        }
    }
}

void qcom_isp_process_bgra(
    const uint8_t *raw10, uint32_t srcW, uint32_t srcH, uint32_t srcStride,
    uint8_t bayer, uint32_t blackLevel,
    uint8_t *bgra, uint32_t bgraStride,
    uint32_t dstW, uint32_t dstH,
    QcomIspState *st) {
    if (!raw10 || !bgra || srcW < 2u || srcH < 2u || dstW < 1u || dstH < 1u) return;
    ensure_gamma_lut();
    if (!st->initialized) qcom_isp_init(st);
    qcom_isp_update_stats_raw10(raw10, srcW, srcH, srcStride, bayer, blackLevel, st);

    uint32_t cx, cy, cw, ch;
    qcom_isp_compute_aspect_crop(srcW, srcH, dstW, dstH, &cx, &cy, &cw, &ch);
    const uint32_t scaleBl = (1023u * 1024u) / (blackLevel < 900u ? (1023u - blackLevel) : 123u);
    BgraJobCtx ctx = {
        raw10, srcW, srcH, srcStride,
        bayer, blackLevel, scaleBl,
        bgra, bgraStride,
        dstW, dstH,
        cx, cy, cw, ch,
        (uint32_t)(st->rGain * 256.0f),
        (uint32_t)(st->gGain * 256.0f),
        (uint32_t)(st->bGain * 256.0f),
#ifdef __APPLE__
        4u
#else
        1u
#endif
    };
#ifdef __APPLE__
    dispatch_apply_f(ctx.slices, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &ctx, bgra_slice_fn);
#else
    bgra_slice_fn(&ctx, 0);
#endif
}

bool qcom_isp_ae_update(
    const QcomIspState *st,
    uint32_t curExp, uint32_t curGain, uint32_t minVts, uint32_t targetVts,
    uint32_t gainUnity, uint32_t gainMax,
    uint32_t *outExp, uint32_t *outGain, uint32_t *outVts) {
    if (!st || (st->aeFrames % 3u) != 0u) return false;
    return qcom_cam_ae_step(
        st->avgGreen10, curExp, curGain, minVts, targetVts, gainUnity, gainMax,
        outExp, outGain, outVts);
}
