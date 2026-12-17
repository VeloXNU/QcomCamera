/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <metal_stdlib>
using namespace metal;

struct QcomIspParams {
    uint srcW;
    uint srcH;
    uint srcStride;
    uint dstW;
    uint dstH;
    uint yStride;
    uint uvStride;
    uint cropX0;
    uint cropY0;
    uint cropW;
    uint cropH;
    uint bayer;
    uint blackLevel;
    float rGain;
    float gGain;
    float bGain;
};

static inline uint unpack_raw10(device const uchar *row, uint x) {
    device const uchar *g = row + (x >> 2) * 5u;
    uint r = x & 3u;
    return ((uint)g[r] << 2) | (((uint)g[4] >> (r * 2u)) & 3u);
}

static inline float3 srgb_gamma(float3 rgb) {
    float3 low = rgb * 12.92f;
    float3 high = 1.055f * pow(max(rgb, float3(0.0f)), float3(1.0f / 2.4f)) - 0.055f;
    return select(high, low, rgb <= 0.0031308f);
}

static inline float3 sample_bayer2x2_rgb(
    device const uchar *raw10,
    constant QcomIspParams &p,
    uint sx0,
    uint sy0)
{
    sx0 = min(sx0, p.srcW - 2u) & ~1u;
    sy0 = min(sy0, p.srcH - 2u) & ~1u;
    device const uchar *r0 = raw10 + sy0 * p.srcStride;
    device const uchar *r1 = r0 + p.srcStride;

    uint p00 = unpack_raw10(r0, sx0);
    uint p01 = unpack_raw10(r0, sx0 + 1u);
    uint p10 = unpack_raw10(r1, sx0);
    uint p11 = unpack_raw10(r1, sx0 + 1u);

    float bl = (float)p.blackLevel;
    float invRange = 1.0f / max(1023.0f - bl, 123.0f);
    float f00 = max((float)p00 - bl, 0.0f) * invRange;
    float f01 = max((float)p01 - bl, 0.0f) * invRange;
    float f10 = max((float)p10 - bl, 0.0f) * invRange;
    float f11 = max((float)p11 - bl, 0.0f) * invRange;

    float rr, gg, bb;
    if ((p.bayer & 3u) == 0u) {
        bb = f00; gg = 0.5f * (f01 + f10); rr = f11;
    } else if ((p.bayer & 3u) == 1u) {
        gg = 0.5f * (f00 + f11); bb = f01; rr = f10;
    } else if ((p.bayer & 3u) == 2u) {
        gg = 0.5f * (f00 + f11); rr = f01; bb = f10;
    } else {
        rr = f00; gg = 0.5f * (f01 + f10); bb = f11;
    }

    float3 rgb = float3(rr * p.rGain, gg * p.gGain, bb * p.bGain);
    return clamp(srgb_gamma(clamp(rgb, 0.0f, 1.0f)), 0.0f, 1.0f);
}

kernel void qcom_raw10_to_nv12(
    device const uchar *raw10 [[buffer(0)]],
    constant QcomIspParams &p [[buffer(1)]],
    device uchar *yOut [[buffer(2)]],
    device uchar *uvOut [[buffer(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint px = gid.x * 2u;
    uint py = gid.y * 2u;
    if (px + 1u >= p.dstW || py + 1u >= p.dstH) return;

    uint sx0 = (p.cropX0 + (px * p.cropW) / p.dstW) & ~1u;
    uint sx1 = (p.cropX0 + ((px + 1u) * p.cropW) / p.dstW) & ~1u;
    uint sy0 = (p.cropY0 + (py * p.cropH) / p.dstH) & ~1u;
    uint sy1 = (p.cropY0 + ((py + 1u) * p.cropH) / p.dstH) & ~1u;

    float3 c00 = sample_bayer2x2_rgb(raw10, p, sx0, sy0);
    float3 c01 = sample_bayer2x2_rgb(raw10, p, sx1, sy0);
    float3 c10 = sample_bayer2x2_rgb(raw10, p, sx0, sy1);
    float3 c11 = sample_bayer2x2_rgb(raw10, p, sx1, sy1);

    const float3 yWeights = float3(0.299f, 0.587f, 0.114f) * 255.0f;
    yOut[py * p.yStride + px] = (uchar)clamp(round(dot(c00, yWeights)), 0.0f, 255.0f);
    yOut[py * p.yStride + px + 1u] = (uchar)clamp(round(dot(c01, yWeights)), 0.0f, 255.0f);
    yOut[(py + 1u) * p.yStride + px] = (uchar)clamp(round(dot(c10, yWeights)), 0.0f, 255.0f);
    yOut[(py + 1u) * p.yStride + px + 1u] = (uchar)clamp(round(dot(c11, yWeights)), 0.0f, 255.0f);

    float3 avg = 0.25f * (c00 + c01 + c10 + c11);
    float u = 128.0f + (-43.0277f * avg.r - 84.4723f * avg.g + 127.5f * avg.b);
    float v = 128.0f + (127.5f * avg.r - 106.7654f * avg.g - 20.7346f * avg.b);
    uint uvIdx = gid.y * p.uvStride + gid.x * 2u;
    uvOut[uvIdx + 0u] = (uchar)clamp(round(u), 0.0f, 255.0f);
    uvOut[uvIdx + 1u] = (uchar)clamp(round(v), 0.0f, 255.0f);
}

kernel void qcom_raw10_to_bgra(
    device const uchar *raw10 [[buffer(0)]],
    constant QcomIspParams &p [[buffer(1)]],
    device uchar *bgraOut [[buffer(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstW || gid.y >= p.dstH) return;
    uint sx = (p.cropX0 + (gid.x * p.cropW) / p.dstW) & ~1u;
    uint sy = (p.cropY0 + (gid.y * p.cropH) / p.dstH) & ~1u;
    float3 rgb = sample_bayer2x2_rgb(raw10, p, sx, sy);
    uint idx = gid.y * p.yStride + gid.x * 4u;
    bgraOut[idx + 0u] = (uchar)clamp(round(rgb.b * 255.0f), 0.0f, 255.0f);
    bgraOut[idx + 1u] = (uchar)clamp(round(rgb.g * 255.0f), 0.0f, 255.0f);
    bgraOut[idx + 2u] = (uchar)clamp(round(rgb.r * 255.0f), 0.0f, 255.0f);
    bgraOut[idx + 3u] = 255u;
}
