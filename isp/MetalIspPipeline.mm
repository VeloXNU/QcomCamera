/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "QcomCameraIsp.h"
#include <pthread.h>
#include <string.h>

extern "C" bool qcom_metal_isp_process_pixelbuffer(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    QcomIspState *st);

namespace {

struct QcomMetalIspParams {
    uint32_t srcW;
    uint32_t srcH;
    uint32_t srcStride;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t yStride;
    uint32_t uvStride;
    uint32_t cropX0;
    uint32_t cropY0;
    uint32_t cropW;
    uint32_t cropH;
    uint32_t bayer;
    uint32_t blackLevel;
    float rGain;
    float gGain;
    float bGain;
};

static pthread_once_t gMetalOnce = PTHREAD_ONCE_INIT;
static id<MTLDevice> gDev = nil;
static id<MTLCommandQueue> gQueue = nil;
static id<MTLComputePipelineState> gNv12Pso = nil;
static id<MTLComputePipelineState> gBgraPso = nil;
static id<MTLBuffer> gRawBuf = nil;
static size_t gRawBufSize = 0;
static id<MTLBuffer> gParamsBuf = nil;
static size_t gParamsBufSize = 0;
static id<MTLBuffer> gYBuf = nil;
static size_t gYBufSize = 0;
static id<MTLBuffer> gUvBuf = nil;
static size_t gUvBufSize = 0;
static id<MTLBuffer> gBgraBuf = nil;
static size_t gBgraBufSize = 0;
static bool gMetalReady = false;
static pthread_mutex_t gMetalLock = PTHREAD_MUTEX_INITIALIZER;

static id<MTLBuffer> ensure_shared_buffer(id<MTLBuffer> __strong *buf, size_t *cap, size_t needBytes) {
    if (*buf && *cap >= needBytes) return *buf;
    if (*buf) {
        [*buf release];
        *buf = nil;
    }
    size_t allocBytes = (needBytes + 4095u) & ~size_t(4095u);
    if (allocBytes == 0) allocBytes = 4096u;
    *buf = [gDev newBufferWithLength:allocBytes options:MTLResourceStorageModeShared];
    *cap = (*buf != nil) ? allocBytes : 0u;
    return *buf;
}

static void copy_plane_rows(uint8_t *dst, size_t dstStride, const uint8_t *src, size_t srcStride, uint32_t rows) {
    if (dstStride == srcStride) {
        memcpy(dst, src, dstStride * rows);
        return;
    }
    size_t copyBytes = srcStride < dstStride ? srcStride : dstStride;
    for (uint32_t r = 0; r < rows; ++r) {
        memcpy(dst + static_cast<size_t>(r) * dstStride,
               src + static_cast<size_t>(r) * srcStride,
               copyBytes);
    }
}

static void init_metal_isp_once(void) {
    @autoreleasepool {
        gDev = MTLCreateSystemDefaultDevice();
        if (!gDev) return;
        gQueue = [gDev newCommandQueue];
        if (!gQueue) return;

        const char *candidates[] = {
            "/usr/lib/QcomCamIsp.metallib",
            "/private/var/ngpu/fw/QcomCamIsp.metallib",
        };
        id<MTLLibrary> lib = nil;
        for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
            NSString *p = [NSString stringWithUTF8String:candidates[i]];
            if ([[NSFileManager defaultManager] fileExistsAtPath:p]) {
                NSError *err = nil;
                NSURL *url = [NSURL fileURLWithPath:p];
                lib = [gDev newLibraryWithURL:url error:&err];
                if (lib) break;
            }
        }
        if (!lib) return;

        NSError *err = nil;
        id<MTLFunction> fnNv12 = [lib newFunctionWithName:@"qcom_raw10_to_nv12"];
        id<MTLFunction> fnBgra = [lib newFunctionWithName:@"qcom_raw10_to_bgra"];
        if (fnNv12) gNv12Pso = [gDev newComputePipelineStateWithFunction:fnNv12 error:&err];
        if (fnBgra) gBgraPso = [gDev newComputePipelineStateWithFunction:fnBgra error:&err];
        [fnNv12 release];
        [fnBgra release];
        [lib release];
        gMetalReady = (gNv12Pso != nil || gBgraPso != nil);
    }
}

}  // namespace

extern "C" bool qcom_metal_isp_process_pixelbuffer(
    const uint8_t *raw10,
    size_t rawBytes,
    uint32_t srcW,
    uint32_t srcH,
    uint32_t srcStride,
    uint8_t bayer,
    uint32_t blackLevel,
    CVPixelBufferRef pb,
    QcomIspState *st) {
    if (!raw10 || !pb || !st || srcW < 2u || srcH < 2u) return false;
    pthread_once(&gMetalOnce, init_metal_isp_once);
    if (!gMetalReady) return false;

    OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    uint32_t dstW = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
    uint32_t dstH = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
    if (dstW < 2u || dstH < 2u) return false;

    bool isNv12 = (fmt == '420f' || fmt == '420v' ||
                   fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
                   fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    bool isBgra = (fmt == 'BGRA' || fmt == kCVPixelFormatType_32BGRA);
    if (isNv12 && !gNv12Pso) return false;
    if (isBgra && !gBgraPso) return false;
    if (!isNv12 && !isBgra) return false;

    qcom_isp_update_stats_raw10(raw10, srcW, srcH, srcStride, bayer, blackLevel, st);
    uint32_t cx, cy, cw, ch;
    qcom_isp_compute_aspect_crop(srcW, srcH, dstW, dstH, &cx, &cy, &cw, &ch);
    uint32_t yStride = isNv12 ? dstW : (dstW * 4u);
    uint32_t uvStride = (dstW + 1u) & ~1u;
    QcomMetalIspParams params = {
        srcW, srcH, srcStride, dstW, dstH, yStride, uvStride, cx, cy, cw, ch,
        bayer, blackLevel, st->rGain, st->gGain, st->bGain,
    };

    pthread_mutex_lock(&gMetalLock);
    bool ok = false;
    @autoreleasepool {
        if (!ensure_shared_buffer(&gRawBuf, &gRawBufSize, rawBytes) ||
            !ensure_shared_buffer(&gParamsBuf, &gParamsBufSize, 4096u)) {
            pthread_mutex_unlock(&gMetalLock);
            return false;
        }
        memcpy([gRawBuf contents], raw10, rawBytes);
        memcpy([gParamsBuf contents], &params, sizeof(params));

        size_t yBytes = static_cast<size_t>(yStride) * dstH;
        size_t uvBytes = static_cast<size_t>(uvStride) * (dstH / 2u);
        if (isNv12) {
            if (!ensure_shared_buffer(&gYBuf, &gYBufSize, yBytes) ||
                !ensure_shared_buffer(&gUvBuf, &gUvBufSize, uvBytes)) {
                pthread_mutex_unlock(&gMetalLock);
                return false;
            }
            uint8_t *uvPtr = static_cast<uint8_t *>([gUvBuf contents]);
            uvPtr[0] = 0u;
            uvPtr[1] = 0u;
        } else {
            if (!ensure_shared_buffer(&gBgraBuf, &gBgraBufSize, yBytes)) {
                pthread_mutex_unlock(&gMetalLock);
                return false;
            }
            uint8_t *bPtr = static_cast<uint8_t *>([gBgraBuf contents]);
            bPtr[3] = 0u;
        }

        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!cb || !enc) {
            pthread_mutex_unlock(&gMetalLock);
            return false;
        }

        if (isNv12) {
            [enc setComputePipelineState:gNv12Pso];
            [enc setBuffer:gRawBuf offset:0 atIndex:0];
            [enc setBuffer:gParamsBuf offset:0 atIndex:1];
            [enc setBuffer:gYBuf offset:0 atIndex:2];
            [enc setBuffer:gUvBuf offset:0 atIndex:3];
            MTLSize tg = MTLSizeMake(16, 16, 1);
            MTLSize grid = MTLSizeMake(((dstW / 2u) + 15u) / 16u, ((dstH / 2u) + 15u) / 16u, 1);
            [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        } else {
            [enc setComputePipelineState:gBgraPso];
            [enc setBuffer:gRawBuf offset:0 atIndex:0];
            [enc setBuffer:gParamsBuf offset:0 atIndex:1];
            [enc setBuffer:gBgraBuf offset:0 atIndex:2];
            MTLSize tg = MTLSizeMake(16, 16, 1);
            MTLSize grid = MTLSizeMake((dstW + 15u) / 16u, (dstH + 15u) / 16u, 1);
            [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        }

        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        ok = ([cb status] == MTLCommandBufferStatusCompleted);
        if (ok && isNv12) {
            const uint8_t *ySrc = static_cast<const uint8_t *>([gYBuf contents]);
            const uint8_t *uvSrc = static_cast<const uint8_t *>([gUvBuf contents]);
            ok = (uvSrc[0] != 0u || uvSrc[1] != 0u);
            if (ok && CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
                uint8_t *yDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                uint8_t *uvDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                size_t yDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                size_t uvDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (yDst && uvDst) {
                    copy_plane_rows(yDst, yDstStride, ySrc, yStride, dstH);
                    copy_plane_rows(uvDst, uvDstStride, uvSrc, uvStride, dstH / 2u);
                } else {
                    ok = false;
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
            } else {
                ok = false;
            }
        } else if (ok && isBgra) {
            const uint8_t *bSrc = static_cast<const uint8_t *>([gBgraBuf contents]);
            ok = (bSrc[3] == 255u);
            if (ok && CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
                uint8_t *bDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pb));
                size_t bDstStride = CVPixelBufferGetBytesPerRow(pb);
                if (bDst) {
                    copy_plane_rows(bDst, bDstStride, bSrc, yStride, dstH);
                } else {
                    ok = false;
                }
                CVPixelBufferUnlockBaseAddress(pb, 0);
            } else {
                ok = false;
            }
        }
    }

    pthread_mutex_unlock(&gMetalLock);
    return ok;
}
