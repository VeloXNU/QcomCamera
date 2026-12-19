/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <metal_stdlib>
using namespace metal;

#include "QcomIspParams.h"

static inline uint unpack_raw10(device const uchar *row, uint x) {
    device const uchar *g = row + (x >> 2) * 5u;
    uint r = x & 3u;
    return ((uint)g[r] << 2) | (((uint)g[4] >> (r * 2u)) & 3u);
}

static inline float read_raw10_norm(
    device const uchar *raw10,
    uint srcW,
    uint srcH,
    uint srcStride,
    int x,
    int y,
    float bl,
    float invRange)
{
    uint cx = (uint)clamp(x, 0, (int)srcW - 1);
    uint cy = (uint)clamp(y, 0, (int)srcH - 1);
    uint v = unpack_raw10(raw10 + cy * srcStride, cx);
    return max((float)v - bl, 0.0f) * invRange;
}

static inline float3 srgb_gamma(float3 rgb) {
    float3 x = clamp(rgb, 0.0f, 1.0f);
    float3 low = x * 12.92f;
    float3 high = 1.055f * pow(max(x, float3(1e-6f)), float3(1.0f / 2.4f)) - 0.055f;
    return clamp(select(high, low, x <= 0.0031308f), 0.0f, 1.0f);
}

static inline float3 apply_ccm_and_gamma(float3 lin, constant QcomIspParamsV2 &p) {
    float3 c0 = float3(p.ccm[0], p.ccm[1], p.ccm[2]);
    float3 c1 = float3(p.ccm[4], p.ccm[5], p.ccm[6]);
    float3 c2 = float3(p.ccm[8], p.ccm[9], p.ccm[10]);
    float3 out = float3(dot(c0, lin), dot(c1, lin), dot(c2, lin));
    return srgb_gamma(out);
}

static inline void apply_gdc_coords(
    float nx,
    float ny,
    constant QcomIspParamsV2 &p,
    thread float &sx,
    thread float &sy)
{
    float x = nx;
    float y = ny;
    if ((p.flags & QCOM_ISP_FLAG_GDC) != 0u) {
        float dx = (nx - 0.5f) * 2.0f;
        float dy = (ny - 0.5f) * 2.0f;
        float r2 = dx * dx + dy * dy;
        float scale = clamp(1.0f + p.gdcK1 * r2 + p.gdcK2 * r2 * r2, 0.7f, 1.3f);
        x = clamp(0.5f + 0.5f * dx * scale, 0.0f, 1.0f);
        y = clamp(0.5f + 0.5f * dy * scale, 0.0f, 1.0f);
    }
    sx = (float)p.cropX0 + x * (float)(p.cropW - 1u);
    sy = (float)p.cropY0 + y * (float)(p.cropH - 1u);
}

static inline float3 demosaic_3x3_rgb(
    device const uchar *raw10,
    constant QcomIspParamsV2 &p,
    int ix,
    int iy,
    thread uint &outG10)
{
    float bl = (float)p.blackLevel;
    float invRange = 1.0f / max(1023.0f - bl, 123.0f);

    float p00 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix - 1, iy - 1, bl, invRange);
    float p01 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix,     iy - 1, bl, invRange);
    float p02 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix + 1, iy - 1, bl, invRange);
    float p10 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix - 1, iy,     bl, invRange);
    float p11 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix,     iy,     bl, invRange);
    float p12 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix + 1, iy,     bl, invRange);
    float p20 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix - 1, iy + 1, bl, invRange);
    float p21 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix,     iy + 1, bl, invRange);
    float p22 = read_raw10_norm(raw10, p.srcW, p.srcH, p.srcStride, ix + 1, iy + 1, bl, invRange);

    uint cfa = (p.bayer ^ ((uint)(ix & 1)) ^ ((uint)(iy & 1) << 1)) & 3u;
    /* 0=B, 1=Gb, 2=Gr, 3=R after XOR with pixel parity */
    float r, g, b;
    if (cfa == 0u) {
        b = p11;
        float dh = fabs(p10 - p12);
        float dv = fabs(p01 - p21);
        g = (dh + 0.01f < dv) ? 0.5f * (p10 + p12)
            : ((dv + 0.01f < dh) ? 0.5f * (p01 + p21) : 0.25f * (p10 + p12 + p01 + p21));
        r = 0.25f * (p00 + p02 + p20 + p22);
    } else if (cfa == 3u) {
        r = p11;
        float dh = fabs(p10 - p12);
        float dv = fabs(p01 - p21);
        g = (dh + 0.01f < dv) ? 0.5f * (p10 + p12)
            : ((dv + 0.01f < dh) ? 0.5f * (p01 + p21) : 0.25f * (p10 + p12 + p01 + p21));
        b = 0.25f * (p00 + p02 + p20 + p22);
    } else if (cfa == 1u) {
        g = p11;
        b = 0.5f * (p10 + p12);
        r = 0.5f * (p01 + p21);
    } else {
        g = p11;
        r = 0.5f * (p10 + p12);
        b = 0.5f * (p01 + p21);
    }

    outG10 = (uint)clamp(round(g * 1023.0f), 0.0f, 1023.0f);
    float3 lin = float3(r * p.rGain, g * p.gGain, b * p.bGain);
    return apply_ccm_and_gamma(lin, p);
}

static inline float3 sample_fast2x2_rgb(
    device const uchar *raw10,
    constant QcomIspParamsV2 &p,
    int ix,
    int iy,
    thread uint &outG10)
{
    uint sx0 = min((uint)max(ix, 0), p.srcW - 2u) & ~1u;
    uint sy0 = min((uint)max(iy, 0), p.srcH - 2u) & ~1u;
    device const uchar *r0 = raw10 + sy0 * p.srcStride;
    device const uchar *r1 = r0 + p.srcStride;

    float bl = (float)p.blackLevel;
    float invRange = 1.0f / max(1023.0f - bl, 123.0f);
    float f00 = max((float)unpack_raw10(r0, sx0) - bl, 0.0f) * invRange;
    float f01 = max((float)unpack_raw10(r0, sx0 + 1u) - bl, 0.0f) * invRange;
    float f10 = max((float)unpack_raw10(r1, sx0) - bl, 0.0f) * invRange;
    float f11 = max((float)unpack_raw10(r1, sx0 + 1u) - bl, 0.0f) * invRange;

    float rr, gg, bb;
    uint bayer = p.bayer & 3u;
    if (bayer == 0u) {
        bb = f00; gg = 0.5f * (f01 + f10); rr = f11;
    } else if (bayer == 1u) {
        gg = 0.5f * (f00 + f11); bb = f01; rr = f10;
    } else if (bayer == 2u) {
        gg = 0.5f * (f00 + f11); rr = f01; bb = f10;
    } else {
        rr = f00; gg = 0.5f * (f01 + f10); bb = f11;
    }

    outG10 = (uint)clamp(round(gg * 1023.0f), 0.0f, 1023.0f);
    float3 lin = float3(rr * p.rGain, gg * p.gGain, bb * p.bGain);
    return apply_ccm_and_gamma(lin, p);
}

static inline void rgb_to_yuv_norm(float3 rgb, bool videoRange, thread float &yOut, thread float2 &uvOut) {
    float yFull = dot(rgb, float3(0.299f, 0.587f, 0.114f));
    float uOff = dot(rgb, float3(-0.168736f, -0.331264f, 0.5f));
    float vOff = dot(rgb, float3(0.5f, -0.418688f, -0.081312f));
    if (videoRange) {
        yOut = clamp((16.0f + yFull * 219.0f) / 255.0f, 0.0f, 1.0f);
        float u = (128.0f + uOff * 224.0f) / 255.0f;
        float v = (128.0f + vOff * 224.0f) / 255.0f;
        uvOut = clamp(float2(u, v), 0.0f, 1.0f);
    } else {
        yOut = clamp(yFull, 0.0f, 1.0f);
        uvOut = clamp(float2(0.5f + uOff, 0.5f + vOff), 0.0f, 1.0f);
    }
}

kernel void qcom_isp_nv12_tex(
    device const uchar *raw10 [[buffer(0)]],
    constant QcomIspParamsV2 &p [[buffer(1)]],
    device atomic_uint *stats [[buffer(2)]],
    texture2d<float, access::write> yTex [[texture(0)]],
    texture2d<float, access::write> uvTex [[texture(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint px = gid.x * 2u;
    uint py = p.tileY0 + gid.y * 2u;
    if (px + 1u >= p.dstW || py + 1u >= p.tileY0 + p.tileH || py + 1u >= p.dstH) return;

    float invDw = 1.0f / (float)max(p.dstW - 1u, 1u);
    float invDh = 1.0f / (float)max(p.dstH - 1u, 1u);

    float sx0, sy0, sx1, sy1;
    apply_gdc_coords((float)px * invDw, (float)py * invDh, p, sx0, sy0);
    apply_gdc_coords((float)(px + 1u) * invDw, (float)(py + 1u) * invDh, p, sx1, sy1);

    uint g10_00 = 0, g10_01 = 0, g10_10 = 0, g10_11 = 0;
    bool hq = (p.flags & QCOM_ISP_FLAG_HQ_DEMOSAIC) != 0u;
    float3 c00 = hq ? demosaic_3x3_rgb(raw10, p, (int)round(sx0), (int)round(sy0), g10_00)
                    : sample_fast2x2_rgb(raw10, p, (int)round(sx0), (int)round(sy0), g10_00);
    float3 c01 = hq ? demosaic_3x3_rgb(raw10, p, (int)round(sx1), (int)round(sy0), g10_01)
                    : sample_fast2x2_rgb(raw10, p, (int)round(sx1), (int)round(sy0), g10_01);
    float3 c10 = hq ? demosaic_3x3_rgb(raw10, p, (int)round(sx0), (int)round(sy1), g10_10)
                    : sample_fast2x2_rgb(raw10, p, (int)round(sx0), (int)round(sy1), g10_10);
    float3 c11 = hq ? demosaic_3x3_rgb(raw10, p, (int)round(sx1), (int)round(sy1), g10_11)
                    : sample_fast2x2_rgb(raw10, p, (int)round(sx1), (int)round(sy1), g10_11);

    bool videoRange = (p.flags & QCOM_ISP_FLAG_VIDEO_RANGE) != 0u;
    float y00, y01, y10, y11;
    float2 uv00, uv01, uv10, uv11;
    rgb_to_yuv_norm(c00, videoRange, y00, uv00);
    rgb_to_yuv_norm(c01, videoRange, y01, uv01);
    rgb_to_yuv_norm(c10, videoRange, y10, uv10);
    rgb_to_yuv_norm(c11, videoRange, y11, uv11);

    yTex.write(float4(y00, 0.0f, 0.0f, 1.0f), uint2(px, py));
    yTex.write(float4(y01, 0.0f, 0.0f, 1.0f), uint2(px + 1u, py));
    yTex.write(float4(y10, 0.0f, 0.0f, 1.0f), uint2(px, py + 1u));
    yTex.write(float4(y11, 0.0f, 0.0f, 1.0f), uint2(px + 1u, py + 1u));

    float2 uvAvg = 0.25f * (uv00 + uv01 + uv10 + uv11);
    uvTex.write(float4(uvAvg.x, uvAvg.y, 0.0f, 1.0f), uint2(gid.x, py >> 1u));

    if ((p.flags & QCOM_ISP_FLAG_STATS) != 0u && (gid.x & 15u) == 0u && (gid.y & 15u) == 0u) {
        uint ur = (uint)clamp(round(c00.r * 255.0f), 0.0f, 255.0f);
        uint ug = (uint)clamp(round(c00.g * 255.0f), 0.0f, 255.0f);
        uint ub = (uint)clamp(round(c00.b * 255.0f), 0.0f, 255.0f);
        uint uy = (uint)clamp(round(y00 * 255.0f), 0.0f, 255.0f);
        uint sharp = (uint)clamp(round((fabs(y00 - y01) + fabs(y00 - y10)) * 255.0f), 0.0f, 510.0f);
        atomic_fetch_add_explicit(&stats[0], ur, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[1], ug, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[2], ub, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[3], uy, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[4], 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[5], sharp, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[6], g10_00, memory_order_relaxed);
    }
}

kernel void qcom_isp_bgra_tex(
    device const uchar *raw10 [[buffer(0)]],
    constant QcomIspParamsV2 &p [[buffer(1)]],
    device atomic_uint *stats [[buffer(2)]],
    texture2d<float, access::write> bgraTex [[texture(0)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint px = gid.x;
    uint py = p.tileY0 + gid.y;
    if (px >= p.dstW || py >= p.tileY0 + p.tileH || py >= p.dstH) return;

    float sx, sy;
    apply_gdc_coords((float)px / (float)max(p.dstW - 1u, 1u),
                     (float)py / (float)max(p.dstH - 1u, 1u), p, sx, sy);

    uint g10 = 0;
    float3 rgb = ((p.flags & QCOM_ISP_FLAG_HQ_DEMOSAIC) != 0u)
        ? demosaic_3x3_rgb(raw10, p, (int)round(sx), (int)round(sy), g10)
        : sample_fast2x2_rgb(raw10, p, (int)round(sx), (int)round(sy), g10);
    bgraTex.write(float4(rgb.r, rgb.g, rgb.b, 1.0f), uint2(px, py));

    if ((p.flags & QCOM_ISP_FLAG_STATS) != 0u && (gid.x & 31u) == 0u && (gid.y & 31u) == 0u) {
        uint ur = (uint)clamp(round(rgb.r * 255.0f), 0.0f, 255.0f);
        uint ug = (uint)clamp(round(rgb.g * 255.0f), 0.0f, 255.0f);
        uint ub = (uint)clamp(round(rgb.b * 255.0f), 0.0f, 255.0f);
        uint uy = (uint)clamp(round(dot(rgb, float3(0.299f, 0.587f, 0.114f)) * 255.0f), 0.0f, 255.0f);
        atomic_fetch_add_explicit(&stats[0], ur, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[1], ug, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[2], ub, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[3], uy, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[4], 1u, memory_order_relaxed);
        atomic_fetch_add_explicit(&stats[6], g10, memory_order_relaxed);
    }
}

kernel void qcom_nv12_to_bgra_tex(
    constant QcomIspConvertParams &p [[buffer(0)]],
    texture2d<float, access::read> yTex [[texture(0)]],
    texture2d<float, access::read> uvTex [[texture(1)]],
    texture2d<float, access::write> bgraTex [[texture(2)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.dstW || gid.y >= p.dstH) return;
    float yRaw = yTex.read(gid).r;
    float2 uvRaw = uvTex.read(uint2(gid.x >> 1u, gid.y >> 1u)).rg;

    bool videoRange = (p.flags & QCOM_ISP_FLAG_VIDEO_RANGE) != 0u;
    float y = videoRange ? ((yRaw - (16.0f / 255.0f)) * (255.0f / 219.0f)) : yRaw;
    float uvScale = videoRange ? (255.0f / 224.0f) : 1.0f;
    float u = (uvRaw.x - 0.5f) * uvScale;
    float v = (uvRaw.y - 0.5f) * uvScale;

    float r = clamp(y + 1.402f * v, 0.0f, 1.0f);
    float g = clamp(y - 0.344136f * u - 0.714136f * v, 0.0f, 1.0f);
    float b = clamp(y + 1.772f * u, 0.0f, 1.0f);
    bgraTex.write(float4(r, g, b, 1.0f), gid);
}

kernel void qcom_nv12_scale_rotate_tex(
    constant QcomIspConvertParams &p [[buffer(0)]],
    texture2d<float, access::read> srcY [[texture(0)]],
    texture2d<float, access::read> srcUV [[texture(1)]],
    texture2d<float, access::write> dstY [[texture(2)]],
    texture2d<float, access::write> dstUV [[texture(3)]],
    uint2 gid [[thread_position_in_grid]])
{
    uint px = gid.x * 2u;
    uint py = gid.y * 2u;
    if (px + 1u >= p.dstW || py + 1u >= p.dstH) return;

    bool rot90 = (p.flags & QCOM_ISP_FLAG_ROT90_CW) != 0u;
    for (uint dy = 0u; dy < 2u; ++dy) {
        for (uint dx = 0u; dx < 2u; ++dx) {
            uint ox = px + dx;
            uint oy = py + dy;
            uint sx, sy;
            if (rot90) {
                sx = min((oy * p.srcW) / p.dstH, p.srcW - 1u);
                uint invY = (ox * p.srcH) / p.dstW;
                sy = (invY < p.srcH) ? (p.srcH - 1u - invY) : 0u;
            } else {
                sx = min((ox * p.srcW) / p.dstW, p.srcW - 1u);
                sy = min((oy * p.srcH) / p.dstH, p.srcH - 1u);
            }
            float y = srcY.read(uint2(sx, sy)).r;
            dstY.write(float4(y, 0.0f, 0.0f, 1.0f), uint2(ox, oy));
            if (dx == 0u && dy == 0u) {
                float2 uv = srcUV.read(uint2(sx >> 1u, sy >> 1u)).rg;
                dstUV.write(float4(uv.x, uv.y, 0.0f, 1.0f), gid);
            }
        }
    }
}
