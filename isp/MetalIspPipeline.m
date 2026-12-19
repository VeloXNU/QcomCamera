/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Zero-copy Metal compute ISP + direct IOSurface output + GPU preview/scaler helpers (pure Objective-C / C11). */

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "QcomCameraAbi.h"
#include "QcomCameraIsp.h"
#include "QcomIspParams.h"
#include "ZoomController.h"

#define QCOM_STATS_POOL_SIZE 8u

static pthread_once_t gMetalOnce = PTHREAD_ONCE_INIT;
static id<MTLDevice> gDev = nil;
static id<MTLCommandQueue> gQueue = nil;
static id<MTLComputePipelineState> gNv12Pso = nil;
static id<MTLComputePipelineState> gBgraPso = nil;
static id<MTLComputePipelineState> gYuvToBgraPso = nil;
static id<MTLComputePipelineState> gScaleRotPso = nil;
static bool gMetalReady = false;

static pthread_mutex_t gResLock = PTHREAD_MUTEX_INITIALIZER;
static id<MTLBuffer> gSlotNoCopyBufs[kQcomCamRingSlots];
static const void *gSlotNoCopyPtrs[kQcomCamRingSlots];
static size_t gSlotNoCopySizes[kQcomCamRingSlots];

static id<MTLBuffer> gStatsPool[QCOM_STATS_POOL_SIZE];
static bool gStatsInUse[QCOM_STATS_POOL_SIZE];

static dispatch_semaphore_t gAsyncSem = NULL;
static pthread_mutex_t gMsLock = PTHREAD_MUTEX_INITIALIZER;
static double gLastPreviewMs = 0.0;
static double gLastStillMs = 0.0;

static double mach_delta_ms(uint64_t t0, uint64_t t1) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    if (t1 <= t0) return 0.0;
    return (double)(((t1 - t0) * tb.numer) / tb.denom) / 1e6;
}

static id<MTLComputePipelineState> load_pso(id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) return nil;
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [gDev newComputePipelineStateWithFunction:fn error:&err];
    [fn release];
    return pso;
}

static void init_metal_isp_once(void) {
    @autoreleasepool {
        gDev = MTLCreateSystemDefaultDevice();
        if (!gDev) return;
        gQueue = [gDev newCommandQueue];
        if (!gQueue) return;

        static const char *const kCandidates[2] = {
            "/usr/lib/QcomCamIsp.metallib",
            "/private/var/ngpu/fw/QcomCamIsp.metallib",
        };
        id<MTLLibrary> lib = nil;
        for (size_t i = 0; i < 2u; ++i) {
            NSString *p = [NSString stringWithUTF8String:kCandidates[i]];
            if ([[NSFileManager defaultManager] fileExistsAtPath:p]) {
                NSError *err = nil;
                lib = [gDev newLibraryWithURL:[NSURL fileURLWithPath:p] error:&err];
                if (lib) break;
            }
        }
        if (!lib) return;

        gNv12Pso = load_pso(lib, @"qcom_isp_nv12_tex");
        gBgraPso = load_pso(lib, @"qcom_isp_bgra_tex");
        gYuvToBgraPso = load_pso(lib, @"qcom_nv12_to_bgra_tex");
        gScaleRotPso = load_pso(lib, @"qcom_nv12_scale_rotate_tex");
        [lib release];

        for (uint32_t i = 0; i < QCOM_STATS_POOL_SIZE; ++i) {
            gStatsPool[i] = [gDev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            gStatsInUse[i] = false;
        }
        gAsyncSem = dispatch_semaphore_create(2);
        gMetalReady = (gNv12Pso != nil || gBgraPso != nil);
    }
}

static id<MTLBuffer> acquire_stats_buf(int *outPoolIdx) {
    if (outPoolIdx) *outPoolIdx = -1;
    pthread_mutex_lock(&gResLock);
    for (uint32_t i = 0; i < QCOM_STATS_POOL_SIZE; ++i) {
        if (!gStatsInUse[i] && gStatsPool[i]) {
            gStatsInUse[i] = true;
            id<MTLBuffer> b = [gStatsPool[i] retain];
            pthread_mutex_unlock(&gResLock);
            if (outPoolIdx) *outPoolIdx = (int)i;
            return b;
        }
    }
    pthread_mutex_unlock(&gResLock);
    return [gDev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
}

static void release_stats_buf(id<MTLBuffer> buf, int poolIdx) {
    if (poolIdx >= 0 && (uint32_t)poolIdx < QCOM_STATS_POOL_SIZE) {
        pthread_mutex_lock(&gResLock);
        gStatsInUse[poolIdx] = false;
        pthread_mutex_unlock(&gResLock);
    }
    if (buf) [buf release];
}

static id<MTLBuffer> acquire_raw_buffer(const uint8_t *raw10, size_t rawBytes, int32_t ringSlot, size_t slotBytes) {
    if (!raw10 || rawBytes == 0u) return nil;

    if (ringSlot >= 0 && (uint32_t)ringSlot < kQcomCamRingSlots && slotBytes >= rawBytes) {
        pthread_mutex_lock(&gResLock);
        uint32_t s = (uint32_t)ringSlot;
        if (!gSlotNoCopyBufs[s] || gSlotNoCopyPtrs[s] != raw10 || gSlotNoCopySizes[s] != slotBytes) {
            if (gSlotNoCopyBufs[s]) {
                [gSlotNoCopyBufs[s] release];
                gSlotNoCopyBufs[s] = nil;
            }
            gSlotNoCopyBufs[s] = [gDev newBufferWithBytesNoCopy:(void *)raw10
                                                         length:slotBytes
                                                        options:MTLResourceStorageModeShared
                                                    deallocator:nil];
            gSlotNoCopyPtrs[s] = raw10;
            gSlotNoCopySizes[s] = slotBytes;
        }
        if (gSlotNoCopyBufs[s]) {
            id<MTLBuffer> ret = [gSlotNoCopyBufs[s] retain];
            pthread_mutex_unlock(&gResLock);
            return ret;
        }
        pthread_mutex_unlock(&gResLock);
    }

    /* Per-call fallback buffer so concurrent GPU dispatches can never overwrite each other's RAW data. */
    size_t need = (rawBytes + 4095u) & ~(size_t)4095u;
    id<MTLBuffer> fb = [gDev newBufferWithLength:need options:MTLResourceStorageModeShared];
    if (fb) memcpy([fb contents], raw10, rawBytes);
    return fb;
}

static id<MTLTexture> tex_for_iosurface_plane(IOSurfaceRef surf,
                                              size_t plane,
                                              uint32_t w,
                                              uint32_t h,
                                              MTLPixelFormat fmt,
                                              MTLTextureUsage usage) {
    if (!surf || w == 0u || h == 0u) return nil;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:w
                                                                                 height:h
                                                                              mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    return [gDev newTextureWithDescriptor:td iosurface:surf plane:plane];
}

static void extract_gpu_stats(const uint32_t *stats, QcomIspGpuStats *out) {
    memset(out, 0, sizeof(*out));
    if (!stats) return;
    uint32_t cnt = stats[4];
    if (cnt == 0u) return;
    out->valid = true;
    out->rAvg = stats[0] / cnt;
    out->gAvg = stats[1] / cnt;
    out->bAvg = stats[2] / cnt;
    out->yAvg = stats[3] / cnt;
    out->sharp = stats[5] / cnt;
    out->g10Avg = stats[6] / cnt;
}

static void fill_params_v2(uint32_t srcW,
                           uint32_t srcH,
                           uint32_t srcStride,
                           uint32_t dstW,
                           uint32_t dstH,
                           uint8_t bayer,
                           uint32_t blackLevel,
                           bool videoRange,
                           const QcomIspState *st,
                           const QcomIspRenderOpts *opts,
                           struct QcomIspParamsV2 *out) {
    memset(out, 0, sizeof(*out));
    uint32_t cx = 0, cy = 0, cw = srcW, ch = srcH;
    float zoom = (opts && opts->zoomFactor > 1.0f) ? opts->zoomFactor : 1.0f;
    qcom_zoom_compute_crop(srcW, srcH, dstW, dstH, zoom, &cx, &cy, &cw, &ch);

    out->srcW = srcW;
    out->srcH = srcH;
    out->srcStride = srcStride;
    out->dstW = dstW;
    out->dstH = dstH;
    out->cropX0 = cx;
    out->cropY0 = cy;
    out->cropW = cw;
    out->cropH = ch;
    out->tileY0 = 0u;
    out->tileH = dstH;
    out->bayer = bayer;
    out->blackLevel = blackLevel;

    uint32_t flags = 0u;
    if (videoRange) flags |= QCOM_ISP_FLAG_VIDEO_RANGE;
    if (opts && opts->highQuality) flags |= QCOM_ISP_FLAG_HQ_DEMOSAIC;
    if (opts && opts->gdcEnable) flags |= QCOM_ISP_FLAG_GDC;
    if (opts && opts->enableStats) flags |= QCOM_ISP_FLAG_STATS;
    out->flags = flags;

    out->rGain = st->rGain > 0.1f ? st->rGain : 1.5f;
    out->gGain = st->gGain > 0.1f ? st->gGain : 1.0f;
    out->bGain = st->bGain > 0.1f ? st->bGain : 1.5f;

    if (opts && opts->ccm) {
        out->ccm[0] = opts->ccm[0]; out->ccm[1] = opts->ccm[1]; out->ccm[2] = opts->ccm[2];
        out->ccm[4] = opts->ccm[3]; out->ccm[5] = opts->ccm[4]; out->ccm[6] = opts->ccm[5];
        out->ccm[8] = opts->ccm[6]; out->ccm[9] = opts->ccm[7]; out->ccm[10] = opts->ccm[8];
    } else {
        out->ccm[0] = 1.0f; out->ccm[5] = 1.0f; out->ccm[10] = 1.0f;
    }
    out->gdcK1 = opts ? opts->gdcK1 : 0.0f;
    out->gdcK2 = opts ? opts->gdcK2 : 0.0f;
}

static bool dispatch_isp_impl(const uint8_t *raw10,
                              size_t rawBytes,
                              uint32_t srcW,
                              uint32_t srcH,
                              uint32_t srcStride,
                              uint8_t bayer,
                              uint32_t blackLevel,
                              CVPixelBufferRef pb,
                              QcomIspState *syncSt,
                              const QcomIspState *readOnlySt,
                              const QcomIspRenderOpts *opts,
                              bool asyncMode,
                              void (*completionCb)(void *, bool, double, const QcomIspGpuStats *),
                              void *completionCtx) {
    const QcomIspState *inSt = readOnlySt ? readOnlySt : syncSt;
    if (!raw10 || !pb || !inSt || srcW < 2u || srcH < 2u) return false;
    pthread_once(&gMetalOnce, init_metal_isp_once);
    if (!gMetalReady) return false;

    OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    uint32_t dstW = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t dstH = (uint32_t)CVPixelBufferGetHeight(pb);
    if (dstW < 2u || dstH < 2u) return false;

    bool isNv12_8 = (fmt == '420f' || fmt == '420v' ||
                     fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                     fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    bool isNv12_10 = (fmt == 'xf20' || fmt == 'x420' ||
                      fmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                      fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    bool isBgra = (fmt == 'BGRA' || fmt == kCVPixelFormatType_32BGRA);
    bool isYuv = isNv12_8 || isNv12_10;
    if ((isYuv && !gNv12Pso) || (isBgra && !gBgraPso) || (!isYuv && !isBgra)) return false;

    IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
    if (!surf) return false;

    if (asyncMode && gAsyncSem) {
        if (dispatch_semaphore_wait(gAsyncSem, dispatch_time(DISPATCH_TIME_NOW, 2000LL * NSEC_PER_MSEC)) != 0) {
            return false;
        }
    }

    @autoreleasepool {
        id<MTLBuffer> rawBuf = acquire_raw_buffer(
            raw10, rawBytes, opts ? opts->ringSlot : -1, opts ? opts->slotBytes : 0u);
        if (!rawBuf) {
            if (asyncMode && gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
            return false;
        }

        id<MTLTexture> tex0 = nil;
        id<MTLTexture> tex1 = nil;
        if (isYuv) {
            MTLPixelFormat yFmt = isNv12_10 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
            MTLPixelFormat uvFmt = isNv12_10 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm;
            tex0 = tex_for_iosurface_plane(surf, 0, dstW, dstH, yFmt, MTLTextureUsageShaderWrite);
            tex1 = tex_for_iosurface_plane(surf, 1, dstW / 2u, dstH / 2u, uvFmt, MTLTextureUsageShaderWrite);
            if (!tex0 || !tex1) {
                [tex1 release];
                [tex0 release];
                [rawBuf release];
                if (asyncMode && gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
                return false;
            }
        } else {
            tex0 = tex_for_iosurface_plane(surf, 0, dstW, dstH, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderWrite);
            if (!tex0) {
                [rawBuf release];
                if (asyncMode && gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
                return false;
            }
        }

        bool videoRange = (fmt == '420v' || fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                           fmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
        struct QcomIspParamsV2 baseParams;
        fill_params_v2(srcW, srcH, srcStride, dstW, dstH, bayer, blackLevel, videoRange, inSt, opts, &baseParams);

        uint32_t strips = (opts && opts->stripCount > 1u && !asyncMode) ? opts->stripCount : 1u;
        if (strips > 8u) strips = 8u;
        uint32_t stripRows = ((dstH / strips) + 1u) & ~1u;
        if (stripRows < 2u) {
            strips = 1u;
            stripRows = dstH;
        }

        uint64_t t0 = mach_absolute_time();
        bool allOk = true;
        int statsPoolIdx = -1;
        id<MTLBuffer> sBuf = acquire_stats_buf(&statsPoolIdx);
        if (!sBuf) {
            [tex1 release];
            [tex0 release];
            [rawBuf release];
            if (asyncMode && gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
            return false;
        }
        if (baseParams.flags & QCOM_ISP_FLAG_STATS) {
            memset([sBuf contents], 0, QCOM_ISP_STATS_WORDS * sizeof(uint32_t));
        }

        if (asyncMode) {
            id<MTLCommandBuffer> cb = [gQueue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!cb || !enc) {
                release_stats_buf(sBuf, statsPoolIdx);
                [tex1 release];
                [tex0 release];
                [rawBuf release];
                if (gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
                return false;
            }
            if (isYuv) {
                [enc setComputePipelineState:gNv12Pso];
                [enc setBuffer:rawBuf offset:0 atIndex:0];
                [enc setBytes:&baseParams length:sizeof(baseParams) atIndex:1];
                [enc setBuffer:sBuf offset:0 atIndex:2];
                [enc setTexture:tex0 atIndex:0];
                [enc setTexture:tex1 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(((dstW / 2u) + 15u) / 16u, ((dstH / 2u) + 15u) / 16u, 1)
                    threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            } else {
                [enc setComputePipelineState:gBgraPso];
                [enc setBuffer:rawBuf offset:0 atIndex:0];
                [enc setBytes:&baseParams length:sizeof(baseParams) atIndex:1];
                [enc setBuffer:sBuf offset:0 atIndex:2];
                [enc setTexture:tex0 atIndex:0];
                [enc dispatchThreadgroups:MTLSizeMake((dstW + 15u) / 16u, (dstH + 15u) / 16u, 1)
                    threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            }
            [enc endEncoding];

            uint32_t capFlags = baseParams.flags;
            CFRetain(pb);
            [cb addCompletedHandler:^(id<MTLCommandBuffer> completedCb) {
                bool ok = ([completedCb status] == MTLCommandBufferStatusCompleted);
                double ms = mach_delta_ms(t0, mach_absolute_time());
                pthread_mutex_lock(&gMsLock);
                gLastPreviewMs = ms;
                pthread_mutex_unlock(&gMsLock);
                QcomIspGpuStats gpuStats;
                memset(&gpuStats, 0, sizeof(gpuStats));
                if (ok && (capFlags & QCOM_ISP_FLAG_STATS)) {
                    extract_gpu_stats((const uint32_t *)[sBuf contents], &gpuStats);
                }
                release_stats_buf(sBuf, statsPoolIdx);
                if (gAsyncSem) dispatch_semaphore_signal(gAsyncSem);
                if (completionCb) completionCb(completionCtx, ok, ms, &gpuStats);
                CFRelease(pb);
            }];
            [cb commit];
            [tex1 release];
            [tex0 release];
            [rawBuf release];
            return true;
        }

        id<MTLCommandBuffer> lastCb = nil;
        for (uint32_t si = 0; si < strips; ++si) {
            uint32_t y0 = si * stripRows;
            if (y0 >= dstH) break;
            uint32_t th = (si + 1u == strips) ? (dstH - y0) : stripRows;
            if (y0 + th > dstH) th = dstH - y0;

            struct QcomIspParamsV2 sp = baseParams;
            sp.tileY0 = y0;
            sp.tileH = th;
            if (si > 0u) sp.flags &= ~QCOM_ISP_FLAG_STATS;

            id<MTLCommandBuffer> cb = [gQueue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            if (!cb || !enc) {
                allOk = false;
                break;
            }
            if (isYuv) {
                [enc setComputePipelineState:gNv12Pso];
                [enc setBuffer:rawBuf offset:0 atIndex:0];
                [enc setBytes:&sp length:sizeof(sp) atIndex:1];
                [enc setBuffer:sBuf offset:0 atIndex:2];
                [enc setTexture:tex0 atIndex:0];
                [enc setTexture:tex1 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(((dstW / 2u) + 15u) / 16u, (((th + 1u) / 2u) + 15u) / 16u, 1)
                    threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            } else {
                [enc setComputePipelineState:gBgraPso];
                [enc setBuffer:rawBuf offset:0 atIndex:0];
                [enc setBytes:&sp length:sizeof(sp) atIndex:1];
                [enc setBuffer:sBuf offset:0 atIndex:2];
                [enc setTexture:tex0 atIndex:0];
                [enc dispatchThreadgroups:MTLSizeMake((dstW + 15u) / 16u, (th + 15u) / 16u, 1)
                    threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            }
            [enc endEncoding];
            [cb commit];
            if (lastCb) [lastCb release];
            lastCb = [cb retain];
        }
        if (lastCb) {
            [lastCb waitUntilCompleted];
            allOk = allOk && ([lastCb status] == MTLCommandBufferStatusCompleted);
            [lastCb release];
        } else {
            allOk = false;
        }
        double ms = mach_delta_ms(t0, mach_absolute_time());
        pthread_mutex_lock(&gMsLock);
        if (opts && opts->highQuality) gLastStillMs = ms;
        else gLastPreviewMs = ms;
        pthread_mutex_unlock(&gMsLock);
        QcomIspGpuStats gpuStats;
        memset(&gpuStats, 0, sizeof(gpuStats));
        if (allOk && (baseParams.flags & QCOM_ISP_FLAG_STATS)) {
            extract_gpu_stats((const uint32_t *)[sBuf contents], &gpuStats);
            if (syncSt) qcom_isp_apply_gpu_stats(&gpuStats, syncSt);
        }

        release_stats_buf(sBuf, statsPoolIdx);
        [tex1 release];
        [tex0 release];
        [rawBuf release];
        if (completionCb) completionCb(completionCtx, allOk, ms, &gpuStats);
        return allOk;
    }
}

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
    const QcomIspRenderOpts *opts) {
    return dispatch_isp_impl(raw10, rawBytes, srcW, srcH, srcStride, bayer, blackLevel,
                             pb, st, NULL, opts, false, NULL, NULL);
}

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
    void *completionCtx) {
    return dispatch_isp_impl(raw10, rawBytes, srcW, srcH, srcStride, bayer, blackLevel,
                             pb, NULL, st, opts, true, completionCb, completionCtx);
}

bool qcom_metal_isp_process_pixelbuffer(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    QcomIspState *st) {
    QcomIspRenderOpts opts;
    memset(&opts, 0, sizeof(opts));
    opts.ringSlot = -1;
    opts.enableStats = true;
    opts.stripCount = 1u;
    return dispatch_isp_impl(raw10, rawBytes, srcW, srcH, srcStride, bayer, blackLevel,
                             pb, st, NULL, &opts, false, NULL, NULL);
}

bool qcom_metal_nv12_to_bgra(CVPixelBufferRef srcPb, CVPixelBufferRef dstBgraPb) {
    if (!srcPb || !dstBgraPb) return false;
    pthread_once(&gMetalOnce, init_metal_isp_once);
    if (!gYuvToBgraPso) return false;

    OSType spf = CVPixelBufferGetPixelFormatType(srcPb);
    bool is10 = (spf == 'xf20' || spf == 'x420' ||
                 spf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                 spf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    bool is8 = (spf == '420f' || spf == '420v' ||
                spf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                spf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    if (!is8 && !is10) return false;

    IOSurfaceRef sSurf = CVPixelBufferGetIOSurface(srcPb);
    IOSurfaceRef dSurf = CVPixelBufferGetIOSurface(dstBgraPb);
    if (!sSurf || !dSurf) return false;

    uint32_t w = (uint32_t)CVPixelBufferGetWidth(dstBgraPb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(dstBgraPb);
    uint32_t sw = (uint32_t)CVPixelBufferGetWidth(srcPb);
    uint32_t sh = (uint32_t)CVPixelBufferGetHeight(srcPb);
    if (w == 0u || h == 0u || sw < w || sh < h) return false;

    @autoreleasepool {
        id<MTLTexture> sY = tex_for_iosurface_plane(
            sSurf, 0, sw, sh, is10 ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
        id<MTLTexture> sUV = tex_for_iosurface_plane(
            sSurf, 1, sw / 2u, sh / 2u, is10 ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
        id<MTLTexture> dTex = tex_for_iosurface_plane(
            dSurf, 0, w, h, MTLPixelFormatBGRA8Unorm, MTLTextureUsageShaderWrite);
        if (!sY || !sUV || !dTex) {
            [dTex release];
            [sUV release];
            [sY release];
            return false;
        }
        struct QcomIspConvertParams cp;
        memset(&cp, 0, sizeof(cp));
        cp.srcW = sw;
        cp.srcH = sh;
        cp.dstW = w;
        cp.dstH = h;
        cp.flags = (spf == '420v' || spf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                    spf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
            ? QCOM_ISP_FLAG_VIDEO_RANGE : 0u;

        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!cb || !enc) {
            [dTex release];
            [sUV release];
            [sY release];
            return false;
        }
        [enc setComputePipelineState:gYuvToBgraPso];
        [enc setBytes:&cp length:sizeof(cp) atIndex:0];
        [enc setTexture:sY atIndex:0];
        [enc setTexture:sUV atIndex:1];
        [enc setTexture:dTex atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake((w + 15u) / 16u, (h + 15u) / 16u, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        bool ok = ([cb status] == MTLCommandBufferStatusCompleted);
        [dTex release];
        [sUV release];
        [sY release];
        return ok;
    }
}

bool qcom_metal_scale_rotate_nv12(CVPixelBufferRef srcPb, CVPixelBufferRef dstPb, bool rot90) {
    if (!srcPb || !dstPb) return false;
    pthread_once(&gMetalOnce, init_metal_isp_once);
    if (!gScaleRotPso) return false;

    OSType spf = CVPixelBufferGetPixelFormatType(srcPb);
    OSType dpf = CVPixelBufferGetPixelFormatType(dstPb);
    if ((spf != '420f' && spf != '420v') || (dpf != '420f' && dpf != '420v')) return false;

    IOSurfaceRef sSurf = CVPixelBufferGetIOSurface(srcPb);
    IOSurfaceRef dSurf = CVPixelBufferGetIOSurface(dstPb);
    if (!sSurf || !dSurf) return false;

    uint32_t sw = (uint32_t)CVPixelBufferGetWidth(srcPb);
    uint32_t sh = (uint32_t)CVPixelBufferGetHeight(srcPb);
    uint32_t dw = (uint32_t)CVPixelBufferGetWidth(dstPb);
    uint32_t dh = (uint32_t)CVPixelBufferGetHeight(dstPb);
    if (sw < 2u || sh < 2u || dw < 2u || dh < 2u) return false;

    @autoreleasepool {
        id<MTLTexture> sY = tex_for_iosurface_plane(sSurf, 0, sw, sh, MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead);
        id<MTLTexture> sUV = tex_for_iosurface_plane(sSurf, 1, sw / 2u, sh / 2u, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead);
        id<MTLTexture> dY = tex_for_iosurface_plane(dSurf, 0, dw, dh, MTLPixelFormatR8Unorm, MTLTextureUsageShaderWrite);
        id<MTLTexture> dUV = tex_for_iosurface_plane(dSurf, 1, dw / 2u, dh / 2u, MTLPixelFormatRG8Unorm, MTLTextureUsageShaderWrite);
        if (!sY || !sUV || !dY || !dUV) {
            [dUV release];
            [dY release];
            [sUV release];
            [sY release];
            return false;
        }
        struct QcomIspConvertParams cp;
        memset(&cp, 0, sizeof(cp));
        cp.srcW = sw;
        cp.srcH = sh;
        cp.dstW = dw;
        cp.dstH = dh;
        cp.flags = rot90 ? QCOM_ISP_FLAG_ROT90_CW : 0u;

        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!cb || !enc) {
            [dUV release];
            [dY release];
            [sUV release];
            [sY release];
            return false;
        }
        [enc setComputePipelineState:gScaleRotPso];
        [enc setBytes:&cp length:sizeof(cp) atIndex:0];
        [enc setTexture:sY atIndex:0];
        [enc setTexture:sUV atIndex:1];
        [enc setTexture:dY atIndex:2];
        [enc setTexture:dUV atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(((dw / 2u) + 15u) / 16u, ((dh / 2u) + 15u) / 16u, 1)
            threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        bool ok = ([cb status] == MTLCommandBufferStatusCompleted);
        [dUV release];
        [dY release];
        [sUV release];
        [sY release];
        return ok;
    }
}

double qcom_metal_isp_last_ms(bool isStill) {
    pthread_mutex_lock(&gMsLock);
    double v = isStill ? gLastStillMs : gLastPreviewMs;
    pthread_mutex_unlock(&gMsLock);
    return v;
}
