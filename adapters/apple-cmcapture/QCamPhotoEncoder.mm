/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Swizzle BWPhotoEncoderNode / BWGNRNode / BWPhotonicEngineNode so JPEG/HEIC stills flow through stock Apple sinks into Photos.app. */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <atomic>
#include <dirent.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"
#include "models/qvanise.h"

namespace {

static IMP gOrigStillQp = nullptr;
static IMP gOrigGnrRender = nullptr;
static IMP gOrigPeRender = nullptr;
static IMP gOrigPePrewarm = nullptr;
static IMP gOrigUbPrewarm = nullptr;
static IMP gOrigTurnstileRender = nullptr;
static IMP gOrigStillScalerRender = nullptr;
static IMP gOrigMeteorRender = nullptr;
static IMP gOrigPencRender = nullptr;
static IMP gOrigSisRender = nullptr;
static IMP gOrigNodeEmitErr = nullptr;
static IMP gOrigSicCap = nullptr;
static IMP gOrigSicInitCap = nullptr;
static IMP gOrigIrisSetMovieMode = nullptr;
static std::atomic<void *> gSicNode{nullptr};
static std::atomic<bool> gPhotoScanPending{false};

static CFStringRef gKeyMeta = nullptr;
static CFStringRef gKeyFrameType = nullptr;
static CFStringRef gKeyProcFlags = nullptr;
static pthread_once_t gPhotoKeysOnce = PTHREAD_ONCE_INIT;

static CFStringRef load_cf_sym(const char *sym, CFStringRef fallback) {
    void *p = dlsym(RTLD_DEFAULT, sym);
    if (p && *reinterpret_cast<CFStringRef *>(p)) {
        return *reinterpret_cast<CFStringRef *>(p);
    }
    return fallback;
}

static void init_photo_keys_once(void) {
    gKeyMeta = load_cf_sym("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", CFSTR("MetadataDictionary"));
    gKeyFrameType = load_cf_sym("kFigCaptureSampleBufferAttachmentKey_StillImageBufferFrameType", CFSTR("StillImageBufferFrameType"));
    gKeyProcFlags = load_cf_sym("kFigCaptureSampleBufferAttachmentKey_StillImageProcessingFlags", CFSTR("StillImageProcessingFlags"));
}

static id node_primary_output(id node) {
    if (!node) return nil;
    SEL sOut = sel_registerName("output");
    if ([node respondsToSelector:sOut]) {
        id o = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(node, sOut);
        if (o) return o;
    }
    SEL sOuts = sel_registerName("outputs");
    if ([node respondsToSelector:sOuts]) {
        id outs = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(node, sOuts);
        if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 0) {
            return [(NSArray *)outs objectAtIndex:0];
        }
    }
    return nil;
}

static inline uint8_t clamp_u8(int32_t v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static CGImageRef create_cgimage_from_pixelbuffer(CVPixelBufferRef pb, uint32_t w, uint32_t h, uint32_t pf) {
    if (!pb || w == 0 || h == 0) return nullptr;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return nullptr;

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef img = nullptr;

    if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
        const uint8_t *base = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(pb));
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        if (base && stride >= static_cast<size_t>(w) * 4u) {
            CGContextRef ctx = CGBitmapContextCreate(
                const_cast<uint8_t *>(base), w, h, 8, stride, cs,
                kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
            if (ctx) {
                img = CGBitmapContextCreateImage(ctx);
                CGContextRelease(ctx);
            }
        }
    } else if (pf == '420f' || pf == '420v' ||
               pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
               pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        const uint8_t *yPlane = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        const uint8_t *uvPlane = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        if (yPlane && uvPlane) {
            size_t rgbaBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
            uint8_t *rgba = static_cast<uint8_t *>(malloc(rgbaBytes));
            if (rgba) {
                const bool videoRange = (pf == '420v' || pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
                for (uint32_t y = 0; y < h; ++y) {
                    const uint8_t *yr = yPlane + static_cast<size_t>(y) * yStride;
                    const uint8_t *uvr = uvPlane + static_cast<size_t>(y >> 1) * uvStride;
                    uint8_t *dr = rgba + static_cast<size_t>(y) * w * 4u;
                    for (uint32_t x = 0; x < w; ++x) {
                        int32_t Y = static_cast<int32_t>(yr[x]) - (videoRange ? 16 : 0);
                        size_t uvi = static_cast<size_t>(x & ~1u);
                        int32_t U = static_cast<int32_t>(uvr[uvi + 0]) - 128;
                        int32_t V = static_cast<int32_t>(uvr[uvi + 1]) - 128;
                        int32_t cY = videoRange ? ((Y * 298 + 128) >> 8) : Y;
                        int32_t r = cY + ((359 * V + 128) >> 8);
                        int32_t g = cY - ((88 * U + 183 * V + 128) >> 8);
                        int32_t b = cY + ((454 * U + 128) >> 8);
                        dr[x * 4u + 0] = clamp_u8(r);
                        dr[x * 4u + 1] = clamp_u8(g);
                        dr[x * 4u + 2] = clamp_u8(b);
                        dr[x * 4u + 3] = 255u;
                    }
                }
                CGContextRef ctx = CGBitmapContextCreate(
                    rgba, w, h, 8, static_cast<size_t>(w) * 4u, cs,
                    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
                if (ctx) {
                    img = CGBitmapContextCreateImage(ctx);
                    CGContextRelease(ctx);
                }
                free(rgba);
            }
        }
    }

    if (cs) CGColorSpaceRelease(cs);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return img;
}

static NSData *encode_cgimage_with_uti(CGImageRef img, CFStringRef uti, uint32_t w, uint32_t h,
                                       const QcomCamSensorProfile *sp) {
    NSMutableData *outData = [NSMutableData dataWithCapacity:static_cast<size_t>(w) * h / 4u];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(
        (__bridge CFMutableDataRef)outData, uti, 1, nullptr);
    if (!dest) return nil;

    NSDictionary *exif = @{
        (__bridge NSString *)kCGImagePropertyExifFocalLength : @(sp->focalLengthMm),
        (__bridge NSString *)kCGImagePropertyExifFNumber : @(sp->fNumber),
        (__bridge NSString *)kCGImagePropertyExifPixelXDimension : @(w),
        (__bridge NSString *)kCGImagePropertyExifPixelYDimension : @(h),
        (__bridge NSString *)kCGImagePropertyExifColorSpace : @(1),
    };
    NSDictionary *props = @{
        (__bridge NSString *)kCGImageDestinationLossyCompressionQuality : @(0.90),
        (__bridge NSString *)kCGImagePropertyPixelWidth : @(w),
        (__bridge NSString *)kCGImagePropertyPixelHeight : @(h),
        (__bridge NSString *)kCGImagePropertyExifDictionary : exif,
        (__bridge NSString *)kCGImagePropertyTIFFMake : @"Apple",
        (__bridge NSString *)kCGImagePropertyTIFFModel : @"iPad",
    };
    CGImageDestinationAddImage(dest, img, (__bridge CFDictionaryRef)props);
    bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    if (!ok || [outData length] < 128u) return nil;
    return outData;
}

static CVPixelBufferRef convert_xf20_to_nv12(CVPixelBufferRef srcPb, id outObj, uint32_t targetPf) {
    uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPb));
    uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPb));
    CVPixelBufferRef outPb = nullptr;
    id bwPool = [outObj respondsToSelector:sel_registerName("livePixelBufferPool")]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(outObj, sel_registerName("livePixelBufferPool"))
        : nil;
    if (bwPool && [bwPool respondsToSelector:sel_registerName("newPixelBuffer")]) {
        outPb = reinterpret_cast<CVPixelBufferRef (*)(id, SEL)>(objc_msgSend)(
            bwPool, sel_registerName("newPixelBuffer"));
    }
    if (!outPb) {
        NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}};
        CVPixelBufferCreate(kCFAllocatorDefault, w, h, targetPf, (__bridge CFDictionaryRef)attrs, &outPb);
    }
    if (!outPb) return nullptr;

    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        if (CVPixelBufferLockBaseAddress(outPb, 0) == kCVReturnSuccess) {
            uint32_t cw = static_cast<uint32_t>(CVPixelBufferGetWidth(outPb));
            uint32_t ch = static_cast<uint32_t>(CVPixelBufferGetHeight(outPb));
            if (w < cw) cw = w;
            if (h < ch) ch = h;
            const uint8_t *sy = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 0));
            const uint8_t *suv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 1));
            size_t sys = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
            size_t suvs = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
            uint8_t *dy = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(outPb, 0));
            uint8_t *duv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(outPb, 1));
            size_t dys = CVPixelBufferGetBytesPerRowOfPlane(outPb, 0);
            size_t duvs = CVPixelBufferGetBytesPerRowOfPlane(outPb, 1);
            if (sy && dy) {
                for (uint32_t y = 0; y < ch; ++y) {
                    const uint16_t *sr = reinterpret_cast<const uint16_t *>(sy + static_cast<size_t>(y) * sys);
                    uint8_t *dr = dy + static_cast<size_t>(y) * dys;
                    for (uint32_t x = 0; x < cw; ++x) dr[x] = static_cast<uint8_t>(sr[x] >> 8);
                }
            }
            if (suv && duv) {
                uint32_t uvh = ch / 2u;
                for (uint32_t y = 0; y < uvh; ++y) {
                    const uint16_t *sr = reinterpret_cast<const uint16_t *>(suv + static_cast<size_t>(y) * suvs);
                    uint8_t *dr = duv + static_cast<size_t>(y) * duvs;
                    for (uint32_t x = 0; x < cw; ++x) dr[x] = static_cast<uint8_t>(sr[x] >> 8);
                }
            }
            CVPixelBufferUnlockBaseAddress(outPb, 0);
        }
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
    }
    CVBufferSetAttachment(outPb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(outPb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(outPb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                          kCVAttachmentMode_ShouldPropagate);
    return outPb;
}

static void ensure_still_attachments(CMSampleBufferRef sb) {
    pthread_once(&gPhotoKeysOnce, init_photo_keys_once);
    int32_t one = 1, zero = 0;
    CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &one);
    CFNumberRef nZero = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero);
    if (nOne && gKeyFrameType && !CMGetAttachment(sb, gKeyFrameType, nullptr)) {
        CMSetAttachment(sb, gKeyFrameType, nOne, kCMAttachmentMode_ShouldPropagate);
    }
    if (nZero && gKeyProcFlags && !CMGetAttachment(sb, gKeyProcFlags, nullptr)) {
        CMSetAttachment(sb, gKeyProcFlags, nZero, kCMAttachmentMode_ShouldPropagate);
    }
    if (nOne) CFRelease(nOne);
    if (nZero) CFRelease(nZero);
}

static void attach_encoded_iosurface(CMSampleBufferRef outSb, const void *bytes, size_t dataLen,
                                     uint32_t w, uint32_t h, uint32_t codecType) {
    int32_t iLen = static_cast<int32_t>(dataLen);
    NSDictionary *sProps = @{
        (__bridge NSString *)kIOSurfaceWidth : @(iLen),
        (__bridge NSString *)kIOSurfaceHeight : @(1),
        (__bridge NSString *)kIOSurfaceBytesPerElement : @(1),
        (__bridge NSString *)kIOSurfaceBytesPerRow : @(iLen),
        (__bridge NSString *)kIOSurfaceAllocSize : @(iLen),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)sProps);
    if (!surf) return;
    IOSurfaceLock(surf, 0, nullptr);
    void *base = IOSurfaceGetBaseAddress(surf);
    if (base) memcpy(base, bytes, dataLen);
    IOSurfaceUnlock(surf, 0, nullptr);

    CMSetAttachment(outSb, CFSTR("EncodedImageSurface"), surf, kCMAttachmentMode_ShouldPropagate);
    CFRelease(surf);

    NSNumber *nSize = [NSNumber numberWithUnsignedLong:dataLen];
    CMSetAttachment(outSb, CFSTR("EncodedImageSurfaceSize"), (__bridge CFTypeRef)nSize,
                    kCMAttachmentMode_ShouldPropagate);

    CFDictionaryRef cgSzDict = CGSizeCreateDictionaryRepresentation(
        CGSizeMake(static_cast<CGFloat>(w), static_cast<CGFloat>(h)));
    if (cgSzDict) {
        CMSetAttachment(outSb, CFSTR("EncodedImageSurfaceCGSize"), cgSzDict, kCMAttachmentMode_ShouldPropagate);
        CFRelease(cgSzDict);
    }

    NSNumber *nCodec = [NSNumber numberWithUnsignedInt:codecType];
    CMSetAttachment(outSb, CFSTR("EncodedImageCodecType"), (__bridge CFTypeRef)nCodec,
                    kCMAttachmentMode_ShouldPropagate);

    NSNumber *nFileType = [NSNumber numberWithInt:1];
    CMSetAttachment(outSb, CFSTR("EncodedImageFileType"), (__bridge CFTypeRef)nFileType,
                    kCMAttachmentMode_ShouldPropagate);
}

static int hooked_still_qp(id self, SEL _cmd) {
    int qp = gOrigStillQp
        ? reinterpret_cast<int (*)(id, SEL)>(gOrigStillQp)(self, _cmd)
        : 1;
    return qp >= 2 ? 1 : qp;
}

static int hooked_iris_movie_mode_zero(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 0;
}

static void hooked_iris_set_movie_mode(id self, SEL _cmd, int mode) {
    (void)mode;
    if (gOrigIrisSetMovieMode) {
        reinterpret_cast<void (*)(id, SEL, int)>(gOrigIrisSetMovieMode)(self, _cmd, 0);
    }
}

static BOOL hooked_iris_sink_no(id self, SEL _cmd) {
    (void)self;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 6) {
        qcam_log("IRIS_SINK_DISABLE sel=%s", sel_getName(_cmd));
    }
    return NO;
}

static int hooked_iris_sink_zero(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 0;
}

static void hooked_gnr_render(id self, SEL _cmd, id sbuf, id input) {
    id out = node_primary_output(self);
    if (sbuf && out) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (gOrigGnrRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigGnrRender)(self, _cmd, sbuf, input);
    }
}

static void hooked_turnstile_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    int hasFig = 0;
    if (sb) {
        CFTypeRef fig = CMGetAttachment(sb, CFSTR("StillImageSettings"), nullptr);
        if (!fig) {
            if (CFTypeRef ssAtt = CMGetAttachment(sb, CFSTR("StillSettings"), nullptr)) {
                id ss = (__bridge id)ssAtt;
                if ([ss respondsToSelector:sel_registerName("requestedSettings")]) {
                    id req = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
                        ss, sel_registerName("requestedSettings"));
                    if (req) {
                        CMSetAttachment(sb, CFSTR("StillImageSettings"), (__bridge CFTypeRef)req,
                                        kCMAttachmentMode_ShouldPropagate);
                        fig = (__bridge CFTypeRef)req;
                    }
                }
            }
        }
        hasFig = fig ? 1 : 0;
    }
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 8) {
        qcam_log("TURNSTILE_PASS hasFig=%d", hasFig);
    }
    if (gOrigTurnstileRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigTurnstileRender)(self, _cmd, sbuf, input);
        return;
    }
    id out = node_primary_output(self);
    if (sbuf && out) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}

static void hooked_pe_prewarm(id self, SEL _cmd, id settings, id input) {
    (void)_cmd;
    (void)input;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 8) {
        const char *cls = self ? class_getName(object_getClass(self)) : "nil";
        qcam_log("PE_PREWARM_PASS cls=%s", cls ? cls : "?");
    }
    id out = node_primary_output(self);
    if (out && [out respondsToSelector:sel_registerName("emitStillImagePrewarmMessageWithSettings:")]) {
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
            out, sel_registerName("emitStillImagePrewarmMessageWithSettings:"), settings);
    }
}

static void hooked_still_scaler_render(id self, SEL _cmd, id sbuf, id input) {
    id out = node_primary_output(self);
    if (sbuf && out) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 6) {
            qcam_log("STILL_SCALER_PASS");
        }
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (gOrigStillScalerRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigStillScalerRender)(self, _cmd, sbuf, input);
    }
}

static void hooked_meteor_render(id self, SEL _cmd, id sbuf, id input) {
    id out = node_primary_output(self);
    if (sbuf && out) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 6) {
            qcam_log("METEOR_PASS");
        }
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (gOrigMeteorRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigMeteorRender)(self, _cmd, sbuf, input);
    }
}

static void hooked_node_emit_err(id self, SEL _cmd, id err) {
    id node = [self respondsToSelector:sel_registerName("node")]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("node"))
        : nil;
    const char *cn = node ? class_getName(object_getClass(node)) : "nil";
    int code = (err && [err respondsToSelector:sel_registerName("errorCode")])
        ? reinterpret_cast<int (*)(id, SEL)>(objc_msgSend)(err, sel_registerName("errorCode"))
        : 0;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 16) {
        qcam_log("NODE_ERR node=%s code=%d", cn ? cn : "?", code);
    }
    if (gOrigNodeEmitErr) {
        reinterpret_cast<void (*)(id, SEL, id)>(gOrigNodeEmitErr)(self, _cmd, err);
    }
}

static const char *output_consumer_node_name(id out) {
    if (!out || ![out respondsToSelector:sel_registerName("consumer")]) return "?";
    id consumer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("consumer"));
    if (!consumer || ![consumer respondsToSelector:sel_registerName("node")]) return "?";
    id node = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(consumer, sel_registerName("node"));
    return node ? class_getName(object_getClass(node)) : "nil";
}

static void hooked_pe_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = inSb ? CMSampleBufferGetImageBuffer(inSb) : nullptr;
    id out = node_primary_output(self);
    if (out && inSb) {
        uint32_t inPf = pb ? static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(pb)) : 0u;
        uint32_t outPf = 0u;
        if ([out respondsToSelector:sel_registerName("videoFormat")]) {
            id vf = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("videoFormat"));
            if (vf && [vf respondsToSelector:sel_registerName("pixelFormat")]) {
                outPf = reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(vf, sel_registerName("pixelFormat"));
            }
        }
        uint32_t targetPf = (outPf == '420f' || outPf == '420v') ? outPf : '420f';
        if (pb && (inPf == 'xf20' || inPf == 'x420') && inPf != targetPf) {
            CVPixelBufferRef outPb = convert_xf20_to_nv12(pb, out, targetPf);
            if (outPb) {
                CMVideoFormatDescriptionRef fdesc = nullptr;
                CMSampleBufferRef outSb = nullptr;
                if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, outPb, &fdesc) == 0 && fdesc) {
                    CMSampleTimingInfo ti = {
                        kCMTimeInvalid, CMSampleBufferGetPresentationTimeStamp(inSb), kCMTimeInvalid
                    };
                    CMSampleBufferCreateForImageBuffer(
                        kCFAllocatorDefault, outPb, true, nullptr, nullptr, fdesc, &ti, &outSb);
                    CFRelease(fdesc);
                }
                CVPixelBufferRelease(outPb);
                if (outSb) {
                    CMPropagateAttachments(inSb, outSb);
                    ensure_still_attachments(outSb);
                    qcam_log("PE_BYPASS inPf=0x%08x targetPf=0x%08x dst=%s",
                             inPf, targetPf, output_consumer_node_name(out));
                    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                        out, sel_registerName("emitSampleBuffer:"), (__bridge id)outSb);
                    CFRelease(outSb);
                    return;
                }
            }
        }
        ensure_still_attachments(inSb);
        qcam_log("PE_BYPASS inPf=0x%08x targetPf=0x%08x dst=%s",
                 inPf, targetPf, output_consumer_node_name(out));
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }
    if (gOrigPeRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPeRender)(self, _cmd, sbuf, input);
    }
}

static void hooked_penc_render(id self, SEL _cmd, id sbuf, id input) {
    pthread_once(&gPhotoKeysOnce, init_photo_keys_once);
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = inSb ? CMSampleBufferGetImageBuffer(inSb) : nullptr;
    id out = node_primary_output(self);
    if (!pb || !out) {
        if (gOrigPencRender) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPencRender)(self, _cmd, sbuf, input);
        }
        return;
    }

    uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
    uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
    uint32_t pf = static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(pb));
    CGImageRef cgImg = create_cgimage_from_pixelbuffer(pb, w, h, pf);
    if (!cgImg) {
        qcam_log("PHOTO_ENC_FAIL cgimage nil %ux%u pf=0x%08x", w, h, pf);
        if (gOrigPencRender) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPencRender)(self, _cmd, sbuf, input);
        }
        return;
    }

    const QcomCamDeviceProfile *devProf = qcom_active_camera_profile();
    const QcomCamSensorProfile *sp = &devProf->sensors[0];
    if (gKeyMeta) {
        CFDictionaryRef metaDict = static_cast<CFDictionaryRef>(CMGetAttachment(inSb, gKeyMeta, nullptr));
        if (metaDict && CFGetTypeID(metaDict) == CFDictionaryGetTypeID()) {
            CFStringRef pt = static_cast<CFStringRef>(CFDictionaryGetValue(metaDict, CFSTR("PortType")));
            if (pt && CFGetTypeID(pt) == CFStringGetTypeID() &&
                CFStringFind(pt, CFSTR("Front"), 0).location != kCFNotFound && devProf->sensorCount > 1u) {
                sp = &devProf->sensors[1];
            }
        }
    }

    uint32_t reqFmt = kCMVideoCodecType_JPEG;
    id reqSettings = nil;
    if (CFTypeRef ssAtt = CMGetAttachment(inSb, CFSTR("StillSettings"), nullptr)) {
        id ss = (__bridge id)ssAtt;
        if ([ss respondsToSelector:sel_registerName("requestedSettings")]) {
            reqSettings = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(ss, sel_registerName("requestedSettings"));
        }
    }
    if (!reqSettings) {
        if (CFTypeRef sisAtt = CMGetAttachment(inSb, CFSTR("StillImageSettings"), nullptr)) {
            reqSettings = (__bridge id)sisAtt;
        }
    }
    if (reqSettings && [reqSettings respondsToSelector:sel_registerName("outputFormat")]) {
        reqFmt = reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(reqSettings, sel_registerName("outputFormat"));
    }

    uint32_t outCodec = kCMVideoCodecType_JPEG;
    NSData *encData = encode_cgimage_with_uti(cgImg, CFSTR("public.jpeg"), w, h, sp);
    if (encData && reqFmt != kCMVideoCodecType_JPEG && reqSettings) {
        if ([reqSettings respondsToSelector:sel_registerName("setOutputFormat:")]) {
            reinterpret_cast<void (*)(id, SEL, uint32_t)>(objc_msgSend)(
                reqSettings, sel_registerName("setOutputFormat:"), kCMVideoCodecType_JPEG);
        }
        if ([reqSettings respondsToSelector:sel_registerName("setOutputFileType:")]) {
            reinterpret_cast<void (*)(id, SEL, int)>(objc_msgSend)(
                reqSettings, sel_registerName("setOutputFileType:"), 1);
        }
    }
    CGImageRelease(cgImg);

    if (!encData) {
        qcam_log("PHOTO_ENC_FAIL encode nil");
        if (gOrigPencRender) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPencRender)(self, _cmd, sbuf, input);
        }
        return;
    }

    size_t dataLen = [encData length];
    void *bufCopy = malloc(dataLen);
    if (!bufCopy) return;
    memcpy(bufCopy, [encData bytes], dataLen);

    CMBlockBufferRef blockBuf = nullptr;
    OSStatus err = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, bufCopy, dataLen, kCFAllocatorMalloc, nullptr, 0, dataLen, 0, &blockBuf);
    if (err != noErr || !blockBuf) {
        free(bufCopy);
        if (blockBuf) CFRelease(blockBuf);
        return;
    }

    CMVideoFormatDescriptionRef fdesc = nullptr;
    err = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, outCodec, static_cast<int32_t>(w), static_cast<int32_t>(h), nullptr, &fdesc);
    CMSampleBufferRef outSb = nullptr;
    if (err == noErr && fdesc) {
        CMSampleTimingInfo ti = {kCMTimeInvalid, CMSampleBufferGetPresentationTimeStamp(inSb), kCMTimeInvalid};
        size_t sampleSize = dataLen;
        err = CMSampleBufferCreateReady(
            kCFAllocatorDefault, blockBuf, fdesc, 1, 1, &ti, 1, &sampleSize, &outSb);
    }
    if (fdesc) CFRelease(fdesc);
    CFRelease(blockBuf);

    if (outSb) {
        CMPropagateAttachments(inSb, outSb);
        attach_encoded_iosurface(outSb, [encData bytes], dataLen, w, h, outCodec);
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(outSb, true);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFMutableDictionaryRef sd = const_cast<CFMutableDictionaryRef>(
                static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(atts, 0)));
            if (sd) {
                CFDictionarySetValue(sd, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
            }
        }
        qcam_log("PHOTO_ENC_OK req=0x%08x codec=0x%08x %ux%u bytes=%zu",
                 reqFmt, outCodec, w, h, dataLen);
        reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
            out, sel_registerName("emitSampleBuffer:"), (__bridge id)outSb);
        CFRelease(outSb);
    }
}

static int hooked_sic_cap(id self, SEL _cmd, id settings) {
    gSicNode.store((__bridge void *)self);
    int rc = gOrigSicCap
        ? reinterpret_cast<int (*)(id, SEL, id)>(gOrigSicCap)(self, _cmd, settings)
        : 0;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 8) {
        qcam_log("SIC_CAP_NOW rc=%d sel=%s", rc, sel_getName(_cmd));
    }
    return rc;
}

static int hooked_sic_init_cap(id self, SEL _cmd, id settings) {
    gSicNode.store((__bridge void *)self);
    int rc = gOrigSicInitCap
        ? reinterpret_cast<int (*)(id, SEL, id)>(gOrigSicInitCap)(self, _cmd, settings)
        : 0;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 8) {
        qcam_log("SIC_CAP_NOW rc=%d sel=%s", rc, sel_getName(_cmd));
    }
    return rc;
}

static void log_dcim_dir(const char *tag, const char *dirPath) {
    DIR *d = opendir(dirPath);
    if (!d) {
        qcam_log("DCIM_SCAN tag=%s dir=%s err=open", tag, dirPath);
        return;
    }
    struct EntryInfo {
        char name[96];
        long long size;
        time_t mtime;
        uint8_t hdr[4];
    };
    EntryInfo items[64] = {};
    int count = 0;
    struct dirent *de = nullptr;
    while ((de = readdir(d)) != nullptr && count < 64) {
        if (de->d_name[0] == '.') continue;
        char full[384] = {0};
        snprintf(full, sizeof(full), "%s/%s", dirPath, de->d_name);
        struct stat st = {};
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        EntryInfo &e = items[count++];
        snprintf(e.name, sizeof(e.name), "%s", de->d_name);
        e.size = static_cast<long long>(st.st_size);
        e.mtime = st.st_mtime;
        FILE *fp = fopen(full, "rb");
        if (fp) {
            (void)fread(e.hdr, 1, 4, fp);
            fclose(fp);
        }
    }
    closedir(d);

    for (int i = 0; i < count; ++i) {
        for (int j = i + 1; j < count; ++j) {
            if (strcmp(items[j].name, items[i].name) > 0) {
                EntryInfo tmp = items[i];
                items[i] = items[j];
                items[j] = tmp;
            }
        }
    }
    int limit = count < 6 ? count : 6;
    time_t nowSec = time(nullptr);
    qcam_log("DCIM_SCAN tag=%s dir=%s total=%d shown=%d now=%lld",
             tag, dirPath, count, limit, static_cast<long long>(nowSec));
    for (int i = 0; i < limit; ++i) {
        long long ageSec = static_cast<long long>(nowSec - items[i].mtime);
        qcam_log("DCIM_SCAN tag=%s file=%s size=%lld mtime=%lld age=%lld hdr=%02x%02x%02x%02x",
                 tag, items[i].name, items[i].size,
                 static_cast<long long>(items[i].mtime), ageSec,
                 items[i].hdr[0], items[i].hdr[1], items[i].hdr[2], items[i].hdr[3]);
    }
}

static void *dcim_scan_photo_thread(void *arg) {
    (void)arg;
    usleep(2500000);
    log_dcim_dir("PHOTO", "/var/mobile/Media/DCIM/100APPLE");
    log_dcim_dir("PHOTO", "/var/mobile/Media/DCIM/.MISC/Incoming");
    gPhotoScanPending.store(false);
    return nullptr;
}

static void hooked_sis_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CMBlockBufferRef bb = sb ? CMSampleBufferGetDataBuffer(sb) : nullptr;
    size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
    qcam_log("STILL_SINK_EMIT bytes=%zu", len);
    if (gOrigSisRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigSisRender)(self, _cmd, sbuf, input);
    }
    id sic = (__bridge id)gSicNode.load();
    if (sic) {
        id figSettings = sb ? (__bridge id)CMGetAttachment(sb, CFSTR("StillImageSettings"), nullptr) : nil;
        if (!figSettings && sb) {
            id bwSettings = (__bridge id)CMGetAttachment(sb, CFSTR("StillSettings"), nullptr);
            if (bwSettings && [bwSettings respondsToSelector:sel_registerName("requestedSettings")]) {
                figSettings = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
                    bwSettings, sel_registerName("requestedSettings"));
            }
        }
        id mscsn = (__bridge id)qcam_get_mscsn_node();
        id capStr = (mscsn && [mscsn respondsToSelector:sel_registerName("captureStream")])
            ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(mscsn, sel_registerName("captureStream"))
            : nil;
        if (capStr && [sic respondsToSelector:sel_registerName("captureStream:didCaptureReferenceFrameWithPTS:referenceFrameBracketedCaptureSequenceNumber:")]) {
            @try {
                CMTime pts = sb ? CMSampleBufferGetPresentationTimeStamp(sb) : CMClockGetTime(CMClockGetHostTimeClock());
                reinterpret_cast<void (*)(id, SEL, id, CMTime, id)>(objc_msgSend)(
                    sic, sel_registerName("captureStream:didCaptureReferenceFrameWithPTS:referenceFrameBracketedCaptureSequenceNumber:"),
                    capStr, pts, @(1));
            } @catch (NSException *ex) {
                qcam_log("SIC_REF_EXC %s", [[ex reason] UTF8String]);
            }
        }
        if ([sic respondsToSelector:sel_registerName("captureStreamDidCompleteStillImageCapture:")]) {
            @try {
                reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                    sic, sel_registerName("captureStreamDidCompleteStillImageCapture:"), capStr);
            } @catch (NSException *ex) {
                qcam_log("SIC_COMPLETE_EXC %s", [[ex reason] UTF8String]);
            }
        }
        if (figSettings &&
            [sic respondsToSelector:sel_registerName("clientReceivedPayloadForSettings:status:clientIsMidStillImageGraph:")]) {
            @try {
                reinterpret_cast<void (*)(id, SEL, id, int, BOOL)>(objc_msgSend)(
                    sic, sel_registerName("clientReceivedPayloadForSettings:status:clientIsMidStillImageGraph:"),
                    figSettings, 0, NO);
            } @catch (NSException *ex) {
                qcam_log("SIC_PAYLOAD_ACK_EXC %s", [[ex reason] UTF8String]);
            }
        }
        qcam_log("SIC_COMPLETE ok=1");
    }
    if (!gPhotoScanPending.exchange(true)) {
        pthread_t th = nullptr;
        if (pthread_create(&th, nullptr, dcim_scan_photo_thread, nullptr) == 0) {
            pthread_detach(th);
        } else {
            gPhotoScanPending.store(false);
        }
    }
}

static void hook_inst(Class cls, const char *selName, IMP imp, IMP *origOut) {
    if (!cls) return;
    Method m = class_getInstanceMethod(cls, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, imp);
}

}  // namespace

extern "C" void qcam_install_photo_encoder_hooks(void) {
    if (Class c = objc_getClass("FigCaptureStillImageSettings")) {
        hook_inst(c, "qualityPrioritization", reinterpret_cast<IMP>(&hooked_still_qp), &gOrigStillQp);
    }
    if (Class c = objc_getClass("FigCaptureIrisStillImageSettings")) {
        hook_inst(c, "movieMode", reinterpret_cast<IMP>(&hooked_iris_movie_mode_zero), nullptr);
        hook_inst(c, "setMovieMode:", reinterpret_cast<IMP>(&hooked_iris_set_movie_mode), &gOrigIrisSetMovieMode);
    }
    if (Class c = objc_getClass("FigCaptureIrisSinkConfiguration")) {
        hook_inst(c, "irisMovieCaptureEnabled", reinterpret_cast<IMP>(&hooked_iris_sink_no), nullptr);
        hook_inst(c, "irisFrameHarvestingEnabled", reinterpret_cast<IMP>(&hooked_iris_sink_no), nullptr);
        hook_inst(c, "irisMovieAutoTrimMethod", reinterpret_cast<IMP>(&hooked_iris_sink_zero), nullptr);
    }
    if (Class c = objc_getClass("BWGNRNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_gnr_render), &gOrigGnrRender);
    }
    if (Class c = objc_getClass("BWPhotonicEngineNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_pe_render), &gOrigPeRender);
        hook_inst(c, "handleStillImagePrewarmWithSettings:forInput:", reinterpret_cast<IMP>(&hooked_pe_prewarm), &gOrigPePrewarm);
    }
    if (Class c = objc_getClass("BWUBNode")) {
        hook_inst(c, "handleStillImagePrewarmWithSettings:forInput:", reinterpret_cast<IMP>(&hooked_pe_prewarm), &gOrigUbPrewarm);
    }
    if (Class c = objc_getClass("BWStillImageTurnstileNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_turnstile_render), &gOrigTurnstileRender);
    }
    if (Class c = objc_getClass("BWStillImageScalerNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_still_scaler_render), &gOrigStillScalerRender);
    }
    if (Class c = objc_getClass("BWMeteorHeadroomNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_meteor_render), &gOrigMeteorRender);
    }
    if (Class c = objc_getClass("BWNodeOutput")) {
        hook_inst(c, "emitNodeError:", reinterpret_cast<IMP>(&hooked_node_emit_err), &gOrigNodeEmitErr);
    }
    if (Class c = objc_getClass("BWPhotoEncoderNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_penc_render), &gOrigPencRender);
    }
    if (Class c = objc_getClass("BWStillImageCoordinatorNode")) {
        hook_inst(c, "captureStillImageNowWithSettings:", reinterpret_cast<IMP>(&hooked_sic_cap), &gOrigSicCap);
        hook_inst(c, "initiateCaptureNowWithSettings:", reinterpret_cast<IMP>(&hooked_sic_init_cap), &gOrigSicInitCap);
    }
    if (Class c = objc_getClass("BWStillImageSampleBufferSinkNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_sis_render), &gOrigSisRender);
    }
}
