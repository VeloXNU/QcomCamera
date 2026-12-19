/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 zero-copy still capture encoder, single-pass BGRA ImageIO JPEG/HEIC, and burst state-machine unlock. */

#include "ActiveModel.h"
#include "CmCaptureProfile.h"
#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"
#include "QcomCameraIsp.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <ImageIO/ImageIO.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static IMP gOrigStillQp = NULL;
static IMP gOrigIrisSetMovieMode = NULL;
static IMP gOrigTurnstileRender = NULL;
static IMP gOrigPencRender = NULL;
static IMP gOrigSicCap = NULL;
static IMP gOrigSicInitCap = NULL;
static IMP gOrigSisRender = NULL;
static IMP gOrigShouldDiscardStill = NULL;
static IMP gOrigDevSetUbMode = NULL;
static IMP gOrigDevSetFusionScheme = NULL;
static IMP gOrigDevSetDeepFusion = NULL;
static IMP gOrigDevSetGnrHdr = NULL;

static _Atomic(void *) gSicNode = NULL;
static pthread_mutex_t gSicSettingsLock = PTHREAD_MUTEX_INITIALIZER;
static id gLastSicSettings = nil;

static pthread_once_t gPhotoKeysOnce = PTHREAD_ONCE_INIT;
static CFStringRef gKeyFrameType = NULL;
static CFStringRef gKeyProcFlags = NULL;
static CFStringRef gKeyMeta = NULL;

static pthread_mutex_t gPhotoPoolLock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef gPhotoBgraPool = NULL;
static uint32_t gPhotoBgraW = 0u;
static uint32_t gPhotoBgraH = 0u;

static double mach_delta_ms(uint64_t t0, uint64_t t1) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    if (t1 <= t0) return 0.0;
    return (double)(((t1 - t0) * tb.numer) / tb.denom) / 1e6;
}

static void init_photo_keys_once(void) {
    gKeyFrameType = CFSTR("StillImageProcessing_FrameType");
    gKeyProcFlags = CFSTR("StillImageProcessing_ProcessingFlags");
    gKeyMeta = CFSTR("MetadataDictionary");
}

static bool responds_to(id obj, SEL s) {
    return obj && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"), s);
}

static id node_primary_output(id node) {
    SEL outSel = sel_registerName("output");
    if (responds_to(node, outSel)) {
        return ((id (*)(id, SEL))objc_msgSend)(node, outSel);
    }
    SEL outsSel = sel_registerName("outputs");
    if (responds_to(node, outsSel)) {
        id outs = ((id (*)(id, SEL))objc_msgSend)(node, outsSel);
        if (outs && CFGetTypeID((CFTypeRef)outs) == CFArrayGetTypeID() &&
            CFArrayGetCount((CFArrayRef)outs) > 0) {
            return (id)CFArrayGetValueAtIndex((CFArrayRef)outs, 0);
        }
    }
    return nil;
}

/* Zero-copy CGDataProvider wrapper -> ImageIO JPEG/HEIC with EXIF metadata. */
static CFDataRef encode_cgimage_with_uti(CGImageRef img,
                                         CFStringRef uti,
                                         uint32_t w,
                                         uint32_t h,
                                         const QcomCamSensorProfile *sp) {
    CFMutableDataRef outData = CFDataCreateMutable(kCFAllocatorDefault, 0);
    if (!outData) return NULL;
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(outData, uti, 1, NULL);
    if (!dest) {
        CFRelease(outData);
        return NULL;
    }

    int32_t iw = (int32_t)w;
    int32_t ih = (int32_t)h;
    int32_t csVal = 1;
    double focal = sp ? sp->focalLengthMm : 3.3;
    double fnum = sp ? sp->fNumber : 2.0;
    double qual = 0.90;

    CFNumberRef nW = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iw);
    CFNumberRef nH = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ih);
    CFNumberRef nCs = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &csVal);
    CFNumberRef nFoc = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &focal);
    CFNumberRef nFnum = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &fnum);
    CFNumberRef nQual = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &qual);

    CFDictionaryRef exif = NULL;
    if (nFoc && nFnum && nW && nH && nCs) {
        const void *ek[5] = {
            kCGImagePropertyExifFocalLength,
            kCGImagePropertyExifFNumber,
            kCGImagePropertyExifPixelXDimension,
            kCGImagePropertyExifPixelYDimension,
            kCGImagePropertyExifColorSpace,
        };
        const void *ev[5] = {nFoc, nFnum, nW, nH, nCs};
        exif = CFDictionaryCreate(
            kCFAllocatorDefault, ek, ev, 5,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    CFDictionaryRef props = NULL;
    if (nQual && nW && nH && exif) {
        const void *pk[6] = {
            kCGImageDestinationLossyCompressionQuality,
            kCGImagePropertyPixelWidth,
            kCGImagePropertyPixelHeight,
            kCGImagePropertyExifDictionary,
            kCGImagePropertyTIFFMake,
            kCGImagePropertyTIFFModel,
        };
        const void *pv[6] = {nQual, nW, nH, exif, CFSTR("Apple"), CFSTR("iPad")};
        props = CFDictionaryCreate(
            kCFAllocatorDefault, pk, pv, 6,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    CGImageDestinationAddImage(dest, img, props);
    bool ok = CGImageDestinationFinalize(dest);
    CFRelease(dest);
    if (props) CFRelease(props);
    if (exif) CFRelease(exif);
    if (nQual) CFRelease(nQual);
    if (nFnum) CFRelease(nFnum);
    if (nFoc) CFRelease(nFoc);
    if (nCs) CFRelease(nCs);
    if (nH) CFRelease(nH);
    if (nW) CFRelease(nW);

    if (!ok || CFDataGetLength(outData) < 128) {
        CFRelease(outData);
        return NULL;
    }
    return outData;
}

static CFDataRef encode_bgra_zero_copy(CVPixelBufferRef bgraPb,
                                       CFStringRef uti,
                                       uint32_t w,
                                       uint32_t h,
                                       const QcomCamSensorProfile *sp,
                                       uint8_t outCenterRgb[3]) {
    if (outCenterRgb) {
        outCenterRgb[0] = 0u;
        outCenterRgb[1] = 0u;
        outCenterRgb[2] = 0u;
    }
    if (!bgraPb || CVPixelBufferLockBaseAddress(bgraPb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return NULL;
    }
    CFDataRef encData = NULL;
    const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(bgraPb);
    size_t stride = CVPixelBufferGetBytesPerRow(bgraPb);
    if (base && stride >= (size_t)w * 4u) {
        if (outCenterRgb && w > 0u && h > 0u) {
            const uint8_t *cp = base + ((size_t)(h / 2u) * stride) + ((size_t)(w / 2u) * 4u);
            outCenterRgb[0] = cp[2];
            outCenterRgb[1] = cp[1];
            outCenterRgb[2] = cp[0];
        }
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, base, stride * h, NULL);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGImageRef img = (prov && cs)
            ? CGImageCreate(w, h, 8, 32, stride, cs,
                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little,
                            prov, NULL, false, kCGRenderingIntentDefault)
            : NULL;
        if (img) {
            encData = encode_cgimage_with_uti(img, uti, w, h, sp);
            CGImageRelease(img);
        }
        if (cs) CGColorSpaceRelease(cs);
        if (prov) CGDataProviderRelease(prov);
    }
    CVPixelBufferUnlockBaseAddress(bgraPb, kCVPixelBufferLock_ReadOnly);
    return encData;
}

static void ensure_still_attachments(CMSampleBufferRef sb) {
    pthread_once(&gPhotoKeysOnce, init_photo_keys_once);
    int32_t one = 1, zero = 0;
    CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &one);
    CFNumberRef nZero = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero);
    if (nOne && gKeyFrameType && !CMGetAttachment(sb, gKeyFrameType, NULL)) {
        CMSetAttachment(sb, gKeyFrameType, nOne, kCMAttachmentMode_ShouldPropagate);
    }
    if (nZero && gKeyProcFlags && !CMGetAttachment(sb, gKeyProcFlags, NULL)) {
        CMSetAttachment(sb, gKeyProcFlags, nZero, kCMAttachmentMode_ShouldPropagate);
    }
    if (nOne) CFRelease(nOne);
    if (nZero) CFRelease(nZero);
}

static void attach_encoded_iosurface(CMSampleBufferRef outSb,
                                     const uint8_t *bytes,
                                     size_t dataLen,
                                     uint32_t w,
                                     uint32_t h,
                                     uint32_t codecType,
                                     int32_t fileType) {
    int32_t iLen = (int32_t)dataLen;
    int32_t one = 1;
    CFNumberRef nLen = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iLen);
    CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &one);
    IOSurfaceRef surf = NULL;
    if (nLen && nOne) {
        const void *sk[5] = {
            kIOSurfaceWidth,
            kIOSurfaceHeight,
            kIOSurfaceBytesPerElement,
            kIOSurfaceBytesPerRow,
            kIOSurfaceAllocSize,
        };
        const void *sv[5] = {nLen, nOne, nOne, nLen, nLen};
        CFDictionaryRef sProps = CFDictionaryCreate(
            kCFAllocatorDefault, sk, sv, 5,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (sProps) {
            surf = IOSurfaceCreate(sProps);
            CFRelease(sProps);
        }
    }
    if (nLen) CFRelease(nLen);
    if (nOne) CFRelease(nOne);
    if (!surf) return;

    IOSurfaceLock(surf, 0, NULL);
    void *base = IOSurfaceGetBaseAddress(surf);
    if (base) memcpy(base, bytes, dataLen);
    IOSurfaceUnlock(surf, 0, NULL);
    CMSetAttachment(outSb, CFSTR("EncodedImageSurface"), surf, kCMAttachmentMode_ShouldPropagate);
    CFRelease(surf);

    int64_t sz64 = (int64_t)dataLen;
    CFNumberRef nSize = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &sz64);
    if (nSize) {
        CMSetAttachment(outSb, CFSTR("EncodedImageSurfaceSize"), nSize, kCMAttachmentMode_ShouldPropagate);
        CFRelease(nSize);
    }

    CFDictionaryRef cgSzDict = CGSizeCreateDictionaryRepresentation(CGSizeMake((CGFloat)w, (CGFloat)h));
    if (cgSzDict) {
        CMSetAttachment(outSb, CFSTR("EncodedImageSurfaceCGSize"), cgSzDict, kCMAttachmentMode_ShouldPropagate);
        CFRelease(cgSzDict);
    }

    int32_t iCodec = (int32_t)codecType;
    CFNumberRef nCodec = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iCodec);
    if (nCodec) {
        CMSetAttachment(outSb, CFSTR("EncodedImageCodecType"), nCodec, kCMAttachmentMode_ShouldPropagate);
        CFRelease(nCodec);
    }
    CFNumberRef nFt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fileType);
    if (nFt) {
        CMSetAttachment(outSb, CFSTR("EncodedImageFileType"), nFt, kCMAttachmentMode_ShouldPropagate);
        CFRelease(nFt);
    }
}

static int hooked_still_qp(id self, SEL _cmd) {
    int qp = gOrigStillQp ? ((int (*)(id, SEL))gOrigStillQp)(self, _cmd) : 1;
    return qp >= 2 ? 1 : qp;
}

static int hooked_iris_zero(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 0;
}

static void hooked_iris_set_movie_mode(id self, SEL _cmd, int mode) {
    (void)mode;
    if (gOrigIrisSetMovieMode) ((void (*)(id, SEL, int))gOrigIrisSetMovieMode)(self, _cmd, 0);
}

static BOOL hooked_iris_no(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return NO;
}

static int hooked_still_one(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return 1;
}

static void hooked_dev_set_ub_mode(id self, SEL _cmd, int mode) {
    (void)mode;
    if (gOrigDevSetUbMode) ((void (*)(id, SEL, int))gOrigDevSetUbMode)(self, _cmd, 0);
}

static void hooked_dev_set_fusion_scheme(id self, SEL _cmd, int scheme) {
    (void)scheme;
    if (gOrigDevSetFusionScheme) ((void (*)(id, SEL, int))gOrigDevSetFusionScheme)(self, _cmd, 0);
}

static void hooked_dev_set_deep_fusion(id self, SEL _cmd, BOOL enabled) {
    (void)enabled;
    if (gOrigDevSetDeepFusion) ((void (*)(id, SEL, BOOL))gOrigDevSetDeepFusion)(self, _cmd, NO);
}

static void hooked_dev_set_gnr_hdr(id self, SEL _cmd, BOOL enabled) {
    (void)enabled;
    if (gOrigDevSetGnrHdr) ((void (*)(id, SEL, BOOL))gOrigDevSetGnrHdr)(self, _cmd, NO);
}

static void hooked_node_passthrough(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    id out = node_primary_output(self);
    if (sbuf && out) {
        ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}

static void hooked_pe_render(id self, SEL _cmd, id sbuf, id input) {
    (void)_cmd;
    (void)input;
    if (sbuf) ensure_still_attachments((CMSampleBufferRef)sbuf);
    id out = node_primary_output(self);
    if (sbuf && out) {
        ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
    }
}

static void hooked_pe_prewarm(id self, SEL _cmd, id settings, id input) {
    (void)_cmd;
    (void)input;
    id out = node_primary_output(self);
    SEL preSel = sel_registerName("emitStillImagePrewarmMessageWithSettings:");
    if (out && responds_to(out, preSel)) {
        ((void (*)(id, SEL, id))objc_msgSend)(out, preSel, settings);
    }
}

static void hooked_turnstile_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    if (sb && !CMGetAttachment(sb, CFSTR("StillImageSettings"), NULL)) {
        id ss = (id)CMGetAttachment(sb, CFSTR("StillSettings"), NULL);
        SEL reqSel = sel_registerName("requestedSettings");
        if (responds_to(ss, reqSel)) {
            id req = ((id (*)(id, SEL))objc_msgSend)(ss, reqSel);
            if (req) {
                CMSetAttachment(sb, CFSTR("StillImageSettings"), (CFTypeRef)req,
                                kCMAttachmentMode_ShouldPropagate);
            }
        }
    }
    if (gOrigTurnstileRender) {
        ((void (*)(id, SEL, id, id))gOrigTurnstileRender)(self, _cmd, sbuf, input);
        return;
    }
    hooked_node_passthrough(self, _cmd, sbuf, input);
}

static void hooked_penc_render(id self, SEL _cmd, id sbuf, id input) {
    pthread_once(&gPhotoKeysOnce, init_photo_keys_once);
    CMSampleBufferRef inSb = (CMSampleBufferRef)sbuf;
    CVImageBufferRef pb = inSb ? CMSampleBufferGetImageBuffer(inSb) : NULL;
    id out = node_primary_output(self);
    if (!pb || !out) {
        if (gOrigPencRender) ((void (*)(id, SEL, id, id))gOrigPencRender)(self, _cmd, sbuf, input);
        return;
    }

    const QcomCamDeviceProfile *devProf = qcom_active_camera_profile();
    const QcomCamSensorProfile *sp = &devProf->sensors[0];
    if (gKeyMeta) {
        CFDictionaryRef metaDict = (CFDictionaryRef)CMGetAttachment(inSb, gKeyMeta, NULL);
        if (metaDict && CFGetTypeID(metaDict) == CFDictionaryGetTypeID()) {
            CFStringRef pt = (CFStringRef)CFDictionaryGetValue(metaDict, CFSTR("PortType"));
            if (pt && CFGetTypeID(pt) == CFStringGetTypeID() &&
                CFStringFind(pt, CFSTR("Front"), 0).location != kCFNotFound && devProf->sensorCount > 1u) {
                sp = &devProf->sensors[1];
            }
        }
    }

    uint32_t reqFmt = kCMVideoCodecType_JPEG;
    id reqSettings = nil;
    CFTypeRef ssAtt = CMGetAttachment(inSb, CFSTR("StillSettings"), NULL);
    if (ssAtt && responds_to((id)ssAtt, sel_registerName("requestedSettings"))) {
        reqSettings = ((id (*)(id, SEL))objc_msgSend)((id)ssAtt, sel_registerName("requestedSettings"));
    }
    if (!reqSettings) {
        reqSettings = (id)CMGetAttachment(inSb, CFSTR("StillImageSettings"), NULL);
    }
    if (responds_to(reqSettings, sel_registerName("outputFormat"))) {
        reqFmt = ((uint32_t (*)(id, SEL))objc_msgSend)(reqSettings, sel_registerName("outputFormat"));
    }

    int32_t reqFileType = (reqFmt == 'hvc1') ? 3 : 1;
    if (responds_to(reqSettings, sel_registerName("outputFileType"))) {
        int32_t ft = ((int32_t (*)(id, SEL))objc_msgSend)(reqSettings, sel_registerName("outputFileType"));
        if (ft > 0) reqFileType = ft;
    }

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(inSb);
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    uint32_t pf = (uint32_t)CVPixelBufferGetPixelFormatType(pb);

    bool wantHeic = (reqFmt == 'hvc1' && qcam_heic_encoder_available());
    CFStringRef targetUti = wantHeic ? CFSTR("public.heic") : CFSTR("public.jpeg");
    uint32_t outCodec = wantHeic ? 'hvc1' : kCMVideoCodecType_JPEG;
    int32_t outFileType = wantHeic ? reqFileType : 1;

    uint64_t t0 = mach_absolute_time();
    uint64_t tConvEnd = t0;
    uint8_t centerRgb[3] = {0, 0, 0};
    CFDataRef encData = NULL;
    if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
        encData = encode_bgra_zero_copy(pb, targetUti, w, h, sp, centerRgb);
    } else {
        pthread_mutex_lock(&gPhotoPoolLock);
        CVPixelBufferRef bgraPb = qcam_acquire_pooled_surface(
            &gPhotoBgraPool, &gPhotoBgraW, &gPhotoBgraH, w, h, kCVPixelFormatType_32BGRA);
        pthread_mutex_unlock(&gPhotoPoolLock);
        if (bgraPb && qcom_metal_nv12_to_bgra(pb, bgraPb)) {
            tConvEnd = mach_absolute_time();
            encData = encode_bgra_zero_copy(bgraPb, targetUti, w, h, sp, centerRgb);
        }
        if (bgraPb) CVPixelBufferRelease(bgraPb);
    }
    if (!encData && wantHeic) {
        qcam_klog("PHOTO_HEIC_FALLBACK %ux%u pf=0x%08x", w, h, pf);
        wantHeic = false;
        targetUti = CFSTR("public.jpeg");
        outCodec = kCMVideoCodecType_JPEG;
        outFileType = 1;
        if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
            encData = encode_bgra_zero_copy(pb, targetUti, w, h, sp, centerRgb);
        } else {
            pthread_mutex_lock(&gPhotoPoolLock);
            CVPixelBufferRef bgraPb = qcam_acquire_pooled_surface(
                &gPhotoBgraPool, &gPhotoBgraW, &gPhotoBgraH, w, h, kCVPixelFormatType_32BGRA);
            pthread_mutex_unlock(&gPhotoPoolLock);
            if (bgraPb && qcom_metal_nv12_to_bgra(pb, bgraPb)) {
                encData = encode_bgra_zero_copy(bgraPb, targetUti, w, h, sp, centerRgb);
            }
            if (bgraPb) CVPixelBufferRelease(bgraPb);
        }
    }
    uint64_t t1 = mach_absolute_time();
    double convMs = mach_delta_ms(t0, tConvEnd);
    double jpgMs = mach_delta_ms(tConvEnd, t1);

    if (!encData) {
        qcam_klog("PHOTO_ENC_FAIL %ux%u pf=0x%08x", w, h, pf);
        if (gOrigPencRender) ((void (*)(id, SEL, id, id))gOrigPencRender)(self, _cmd, sbuf, input);
        return;
    }

    if (reqFmt != outCodec && reqSettings) {
        SEL setFmt = sel_registerName("setOutputFormat:");
        SEL setFt = sel_registerName("setOutputFileType:");
        if (responds_to(reqSettings, setFmt)) {
            ((void (*)(id, SEL, uint32_t))objc_msgSend)(reqSettings, setFmt, outCodec);
        }
        if (responds_to(reqSettings, setFt)) {
            ((void (*)(id, SEL, int))objc_msgSend)(reqSettings, setFt, outFileType);
        }
    }

    size_t dataLen = (size_t)CFDataGetLength(encData);
    const uint8_t *encBytes = CFDataGetBytePtr(encData);
    void *bufCopy = malloc(dataLen);
    if (!bufCopy) {
        CFRelease(encData);
        return;
    }
    memcpy(bufCopy, encBytes, dataLen);

    CMBlockBufferRef blockBuf = NULL;
    OSStatus err = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, bufCopy, dataLen, kCFAllocatorMalloc, NULL, 0, dataLen, 0, &blockBuf);
    if (err != noErr || !blockBuf) {
        free(bufCopy);
        if (blockBuf) CFRelease(blockBuf);
        CFRelease(encData);
        return;
    }

    CMVideoFormatDescriptionRef fdesc = NULL;
    err = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, outCodec, (int32_t)w, (int32_t)h, NULL, &fdesc);
    CMSampleBufferRef outSb = NULL;
    if (err == noErr && fdesc) {
        CMSampleTimingInfo ti = {kCMTimeInvalid, pts, kCMTimeInvalid};
        size_t sampleSize = dataLen;
        (void)CMSampleBufferCreateReady(
            kCFAllocatorDefault, blockBuf, fdesc, 1, 1, &ti, 1, &sampleSize, &outSb);
    }
    if (fdesc) CFRelease(fdesc);
    CFRelease(blockBuf);

    if (outSb) {
        CMPropagateAttachments(inSb, outSb);
        attach_encoded_iosurface(outSb, encBytes, dataLen, w, h, outCodec, outFileType);
        CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(outSb, true);
        if (atts && CFArrayGetCount(atts) > 0) {
            CFMutableDictionaryRef sd = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(atts, 0);
            if (sd) CFDictionarySetValue(sd, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
        }
        qcam_klog("PHOTO_ENC_OK req=0x%08x codec=0x%08x %ux%u pf=0x%08x bytes=%zu conv_ms=%.2f enc_ms=%.2f px=%u,%u,%u",
                  reqFmt, outCodec, w, h, pf, dataLen, convMs, jpgMs,
                  centerRgb[0], centerRgb[1], centerRgb[2]);
        ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), (id)outSb);
        CFRelease(outSb);
    }
    CFRelease(encData);
}

static int32_t read_ivar_i32(id obj, const char *name, int32_t defVal) {
    if (!obj || !name) return defVal;
    Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
    if (!iv) return defVal;
    ptrdiff_t off = ivar_getOffset(iv);
    return *(const int32_t *)((const uint8_t *)obj + off);
}

static uint32_t sic_state(id sic, id *outSm) {
    if (outSm) *outSm = nil;
    if (!sic) return 0u;
    Ivar smIv = class_getInstanceVariable(object_getClass(sic), "_stateMachine");
    id sm = smIv ? object_getIvar(sic, smIv) : nil;
    if (outSm) *outSm = sm;
    SEL stSel = sel_registerName("currentState");
    if (sm && responds_to(sm, stSel)) {
        return ((uint32_t (*)(id, SEL))objc_msgSend)(sm, stSel);
    }
    return 0u;
}

static void resolve_still_cap_stream_and_delegate(id *outCapStr, id *outDelegate) {
    id capStr = nil;
    id mscsn = (id)qcam_get_mscsn_node();
    SEL capStrSel = sel_registerName("captureStream");
    if (mscsn && responds_to(mscsn, capStrSel)) {
        capStr = ((id (*)(id, SEL))objc_msgSend)(mscsn, capStrSel);
    }
    id delegate = nil;
    SEL delSel = sel_registerName("stillImageCaptureDelegate");
    if (capStr && responds_to(capStr, delSel)) {
        delegate = ((id (*)(id, SEL))objc_msgSend)(capStr, delSel);
    }
    if (!delegate) delegate = (id)atomic_load(&gSicNode);
    if (outCapStr) *outCapStr = capStr;
    if (outDelegate) *outDelegate = delegate;
}

void qcam_notify_still_reference_frame(CMTime pts) {
    id capStr = nil, delegate = nil;
    resolve_still_cap_stream_and_delegate(&capStr, &delegate);
    if (!delegate || !capStr) return;

    SEL refSel = sel_registerName("captureStream:didCaptureReferenceFrameWithPTS:referenceFrameBracketedCaptureSequenceNumber:");
    if (responds_to(delegate, refSel)) {
        int32_t oneVal = 1;
        CFNumberRef nOne = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &oneVal);
        CMTime usePts = CMTIME_IS_NUMERIC(pts) ? pts : CMClockGetTime(CMClockGetHostTimeClock());
        ((void (*)(id, SEL, id, CMTime, id))objc_msgSend)(delegate, refSel, capStr, usePts, (id)nOne);
        if (nOne) CFRelease(nOne);
    }
}

static int64_t read_obj_settings_id(id obj) {
    if (!obj) return 0;
    SEL s = sel_registerName("settingsID");
    if (!responds_to(obj, s)) return 0;
    return ((int64_t (*)(id, SEL))objc_msgSend)(obj, s);
}

void qcam_notify_still_did_complete(CMTime pts) {
    (void)pts;
    id capStr = nil, delegate = nil;
    resolve_still_cap_stream_and_delegate(&capStr, &delegate);
    if (!delegate || !capStr) return;

    SEL compSel = sel_registerName("captureStreamDidCompleteStillImageCapture:");
    if (responds_to(delegate, compSel)) {
        ((void (*)(id, SEL, id))objc_msgSend)(delegate, compSel, capStr);
    }
}

static int handle_sic_cap_common(id self, SEL _cmd, id settings, IMP origFn) {
    atomic_store(&gSicNode, (void *)self);
    uint32_t stPre = sic_state(self, NULL);

    int32_t fm = 0;
    if (settings) {
        SEL fmSel = sel_registerName("flashMode");
        if (responds_to(settings, fmSel)) {
            fm = ((int32_t (*)(id, SEL))objc_msgSend)(settings, fmSel);
        }
        qcam_set_next_still_flash_mode(fm);
        pthread_mutex_lock(&gSicSettingsLock);
        id prev = gLastSicSettings;
        gLastSicSettings = ((id (*)(id, SEL))objc_msgSend)(settings, sel_registerName("retain"));
        pthread_mutex_unlock(&gSicSettingsLock);
        if (prev) ((void (*)(id, SEL))objc_msgSend)(prev, sel_registerName("release"));
    }

    int rc = origFn ? ((int (*)(id, SEL, id))origFn)(self, _cmd, settings) : 0;
    uint32_t stPost = sic_state(self, NULL);
    qcam_klog("SIC_CAP_NOW rc=%d st=%u->%u fm=%d sel=%s", rc, stPre, stPost, fm, sel_getName(_cmd));
    return rc;
}

static int hooked_sic_cap(id self, SEL _cmd, id settings) {
    return handle_sic_cap_common(self, _cmd, settings, gOrigSicCap);
}

static int hooked_sic_init_cap(id self, SEL _cmd, id settings) {
    return handle_sic_cap_common(self, _cmd, settings, gOrigSicInitCap);
}

static BOOL hooked_should_discard_still(id self, SEL _cmd, id sbuf, BOOL sensorRaw) {
    BOOL orig = gOrigShouldDiscardStill
        ? ((BOOL (*)(id, SEL, id, BOOL))gOrigShouldDiscardStill)(self, _cmd, sbuf, sensorRaw)
        : NO;
    if (!sensorRaw) return NO;
    return orig;
}

static void read_sic_frame_counts(id sic,
                                  int32_t *outExp,
                                  int32_t *outRecv,
                                  int32_t *outCapType,
                                  id *outFirstPort) {
    int32_t expSum = -1;
    int32_t recvSum = -1;
    int32_t capType = -1;
    id firstPort = nil;

    Class cls = sic ? object_getClass(sic) : Nil;
    Ivar resIv = cls ? class_getInstanceVariable(cls, "_currentResolvedStillImageCaptureSettings") : NULL;
    id res = (resIv && sic) ? object_getIvar(sic, resIv) : nil;
    id csArr = nil;

    if (res) {
        SEL ctSel = sel_registerName("captureType");
        if (responds_to(res, ctSel)) {
            capType = ((int32_t (*)(id, SEL))objc_msgSend)(res, ctSel);
        }
        SEL csSel = sel_registerName("captureStreamSettings");
        if (responds_to(res, csSel)) {
            id arr = ((id (*)(id, SEL))objc_msgSend)(res, csSel);
            if (arr && CFGetTypeID((CFTypeRef)arr) == CFArrayGetTypeID()) {
                csArr = arr;
                CFIndex n = CFArrayGetCount((CFArrayRef)arr);
                SEL expSel = sel_registerName("expectedFrameCount");
                SEL ptSel = sel_registerName("portType");
                expSum = 0;
                for (CFIndex i = 0; i < n; ++i) {
                    id cs = (id)CFArrayGetValueAtIndex((CFArrayRef)arr, i);
                    if (responds_to(cs, expSel)) {
                        expSum += ((int32_t (*)(id, SEL))objc_msgSend)(cs, expSel);
                    }
                    if (!firstPort && responds_to(cs, ptSel)) {
                        firstPort = ((id (*)(id, SEL))objc_msgSend)(cs, ptSel);
                    }
                }
            }
        }
    }

    Ivar recvIv = cls ? class_getInstanceVariable(cls, "_receivedImagesOrErrorsForRequestByPortType") : NULL;
    id recvDict = (recvIv && sic) ? object_getIvar(sic, recvIv) : nil;
    if (recvDict && CFGetTypeID((CFTypeRef)recvDict) == CFDictionaryGetTypeID() && csArr) {
        CFIndex n = CFArrayGetCount((CFArrayRef)csArr);
        SEL ptSel = sel_registerName("portType");
        recvSum = 0;
        for (CFIndex i = 0; i < n; ++i) {
            id cs = (id)CFArrayGetValueAtIndex((CFArrayRef)csArr, i);
            id pt = responds_to(cs, ptSel) ? ((id (*)(id, SEL))objc_msgSend)(cs, ptSel) : nil;
            if (!pt) continue;
            CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)recvDict, (CFTypeRef)pt);
            if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
                int32_t cnt = 0;
                CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &cnt);
                recvSum += cnt;
            }
        }
    }

    if (outExp) *outExp = expSum;
    if (outRecv) *outRecv = recvSum;
    if (outCapType) *outCapType = capType;
    if (outFirstPort) *outFirstPort = firstPort;
}

typedef struct {
    id sic;
    id figSettings;
    int64_t settingsID;
    size_t bytes;
    bool secondPass;
} SicCheckCtx;

static void sic_check_on_queue(void *rawCtx) {
    SicCheckCtx *ctx = (SicCheckCtx *)rawCtx;
    if (!ctx) return;

    id sic = ctx->sic;
    Class cls = sic ? object_getClass(sic) : Nil;
    uint32_t st = sic_state(sic, NULL);
    Ivar resIv = cls ? class_getInstanceVariable(cls, "_currentResolvedStillImageCaptureSettings") : NULL;
    id curRes = (resIv && sic) ? object_getIvar(sic, resIv) : nil;
    int hasRes = (curRes != nil) ? 1 : 0;
    int64_t curId = read_obj_settings_id(curRes);
    int32_t expF = -1, recvF = -1, capType = -1;
    id firstPort = nil;
    read_sic_frame_counts(sic, &expF, &recvF, &capType, &firstPort);

    uint32_t flags = (uint32_t)read_ivar_i32(sic, "_firedDelegateCallbackFlags", 0);
    int32_t cexp = read_ivar_i32(sic, "_clientExpectedImagesOrErrorsForRequest", -1);
    int32_t crecv = read_ivar_i32(sic, "_clientReceivedImagesOrErrorsForRequest", -1);

    if (!ctx->secondPass) {
        if (st == 512u && hasRes && ctx->settingsID != 0 && curId != 0 && curId != ctx->settingsID) {
            qcam_klog("SIC_COMPLETE ok=1 bytes=%zu st=%u next=%lld",
                      ctx->bytes, st, (long long)curId);
        } else {
            qcam_klog("SIC_COMPLETE ok=1 bytes=%zu st=%u", ctx->bytes, st);
            if (st == 512u && hasRes) {
                bool kicked = false;
                SEL payloadSel = sel_registerName("clientReceivedPayloadForSettings:status:clientIsMidStillImageGraph:");
                if ((flags & 0x04u) == 0u) {
                    qcam_notify_still_reference_frame(kCMTimeInvalid);
                    kicked = true;
                }
                if ((flags & 0x20u) == 0u) {
                    qcam_notify_still_did_complete(kCMTimeInvalid);
                    kicked = true;
                }
                if (expF > 0 && recvF < expF && crecv >= cexp && cexp > 0 && firstPort) {
                    Ivar recvIv = cls ? class_getInstanceVariable(cls, "_receivedImagesOrErrorsForRequestByPortType") : NULL;
                    id recvDict = recvIv ? object_getIvar(sic, recvIv) : nil;
                    if (recvDict && CFGetTypeID((CFTypeRef)recvDict) == CFDictionaryGetTypeID()) {
                        CFNumberRef nExp = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &expF);
                        if (nExp) {
                            CFDictionarySetValue((CFMutableDictionaryRef)recvDict, (CFTypeRef)firstPort, (CFTypeRef)nExp);
                            CFRelease(nExp);
                        }
                    }
                    if (ctx->figSettings && capType != 0 && responds_to(sic, payloadSel)) {
                        ((void (*)(id, SEL, id, int, BOOL))objc_msgSend)(sic, payloadSel, ctx->figSettings, 0, NO);
                        kicked = true;
                    }
                } else if (cexp > 0 && crecv < cexp && ctx->figSettings && responds_to(sic, payloadSel)) {
                    ((void (*)(id, SEL, id, int, BOOL))objc_msgSend)(sic, payloadSel, ctx->figSettings, 0, NO);
                    kicked = true;
                }
                if (kicked) {
                    if (ctx->figSettings) {
                        ((void (*)(id, SEL))objc_msgSend)(ctx->figSettings, sel_registerName("release"));
                        ctx->figSettings = nil;
                    }
                    ctx->secondPass = true;
                    Ivar qIv = cls ? class_getInstanceVariable(cls, "_stillImageDispatchQueue") : NULL;
                    dispatch_queue_t q = qIv ? (dispatch_queue_t)object_getIvar(sic, qIv) : NULL;
                    if (q) {
                        dispatch_async_f(q, ctx, sic_check_on_queue);
                        return;
                    }
                }
            }
        }
    }

    if (ctx->figSettings) ((void (*)(id, SEL))objc_msgSend)(ctx->figSettings, sel_registerName("release"));
    if (ctx->sic) ((void (*)(id, SEL))objc_msgSend)(ctx->sic, sel_registerName("release"));
    free(ctx);
}

static void hooked_sis_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    CMBlockBufferRef bb = sb ? CMSampleBufferGetDataBuffer(sb) : NULL;
    size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
    if (gOrigSisRender) {
        ((void (*)(id, SEL, id, id))gOrigSisRender)(self, _cmd, sbuf, input);
    }

    id sic = (id)atomic_load(&gSicNode);
    if (!sic) {
        qcam_klog("SIC_COMPLETE ok=1 bytes=%zu sic=0", len);
        return;
    }

    id figSettings = sb ? (id)CMGetAttachment(sb, CFSTR("StillImageSettings"), NULL) : nil;
    if (!figSettings && sb) {
        id bwSettings = (id)CMGetAttachment(sb, CFSTR("StillSettings"), NULL);
        SEL reqSel = sel_registerName("requestedSettings");
        if (responds_to(bwSettings, reqSel)) {
            figSettings = ((id (*)(id, SEL))objc_msgSend)(bwSettings, reqSel);
        }
    }
    if (figSettings) {
        figSettings = ((id (*)(id, SEL))objc_msgSend)(figSettings, sel_registerName("retain"));
    } else {
        pthread_mutex_lock(&gSicSettingsLock);
        if (gLastSicSettings) {
            figSettings = ((id (*)(id, SEL))objc_msgSend)(gLastSicSettings, sel_registerName("retain"));
        }
        pthread_mutex_unlock(&gSicSettingsLock);
    }

    Ivar qIv = class_getInstanceVariable(object_getClass(sic), "_stillImageDispatchQueue");
    dispatch_queue_t q = qIv ? (dispatch_queue_t)object_getIvar(sic, qIv) : NULL;
    if (!q) {
        qcam_klog("SIC_COMPLETE ok=1 bytes=%zu st=%u noq=1", len, sic_state(sic, NULL));
        if (figSettings) ((void (*)(id, SEL))objc_msgSend)(figSettings, sel_registerName("release"));
        return;
    }

    SicCheckCtx *ctx = (SicCheckCtx *)calloc(1, sizeof(SicCheckCtx));
    if (!ctx) {
        if (figSettings) ((void (*)(id, SEL))objc_msgSend)(figSettings, sel_registerName("release"));
        return;
    }
    ctx->sic = ((id (*)(id, SEL))objc_msgSend)(sic, sel_registerName("retain"));
    ctx->figSettings = figSettings;
    ctx->settingsID = read_obj_settings_id(figSettings);
    ctx->bytes = len;
    ctx->secondPass = false;
    dispatch_async_f(q, ctx, sic_check_on_queue);
}

static const QCamHookDescriptor kPhotoHooks[] = {
    {"still_qp", "FigCaptureStillImageSettings", "qualityPrioritization", false, 18u, 99u, true, (IMP)&hooked_still_qp, &gOrigStillQp},
    {"still_cqp", "FigCaptureStillImageSettings", "clientQualityPrioritization", false, 18u, 99u, true, (IMP)&hooked_still_one, NULL},
    {"still_hdr", "FigCaptureStillImageSettings", "HDRMode", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"still_dflash", "FigCaptureStillImageSettings", "digitalFlashMode", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"dev_set_ub", "BWFigVideoCaptureDevice", "setUnifiedBracketingMode:", false, 18u, 99u, true, (IMP)&hooked_dev_set_ub_mode, &gOrigDevSetUbMode},
    {"dev_get_ub", "BWFigVideoCaptureDevice", "unifiedBracketingMode", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"dev_set_fus", "BWFigVideoCaptureDevice", "setStillImageFusionScheme:", false, 18u, 99u, true, (IMP)&hooked_dev_set_fusion_scheme, &gOrigDevSetFusionScheme},
    {"dev_get_fus", "BWFigVideoCaptureDevice", "stillImageFusionScheme", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"dev_set_df", "BWFigVideoCaptureDevice", "setDeepFusionEnabled:", false, 18u, 99u, true, (IMP)&hooked_dev_set_deep_fusion, &gOrigDevSetDeepFusion},
    {"dev_get_df", "BWFigVideoCaptureDevice", "deepFusionEnabled", false, 18u, 99u, true, (IMP)&hooked_iris_no, NULL},
    {"dev_set_gnrhdr", "BWFigVideoCaptureDevice", "setStillImageGNRHDREnabled:", false, 18u, 99u, true, (IMP)&hooked_dev_set_gnr_hdr, &gOrigDevSetGnrHdr},
    {"iris_mm", "FigCaptureIrisStillImageSettings", "movieMode", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"iris_set_mm", "FigCaptureIrisStillImageSettings", "setMovieMode:", false, 18u, 99u, true, (IMP)&hooked_iris_set_movie_mode, &gOrigIrisSetMovieMode},
    {"iris_sink_mc", "FigCaptureIrisSinkConfiguration", "irisMovieCaptureEnabled", false, 18u, 99u, true, (IMP)&hooked_iris_no, NULL},
    {"iris_sink_fh", "FigCaptureIrisSinkConfiguration", "irisFrameHarvestingEnabled", false, 18u, 99u, true, (IMP)&hooked_iris_no, NULL},
    {"iris_sink_at", "FigCaptureIrisSinkConfiguration", "irisMovieAutoTrimMethod", false, 18u, 99u, true, (IMP)&hooked_iris_zero, NULL},
    {"gnr_render", "BWGNRNode", "renderSampleBuffer:forInput:", false, 18u, 99u, true, (IMP)&hooked_node_passthrough, NULL},
    {"pe_render", "BWPhotonicEngineNode", "renderSampleBuffer:forInput:", false, 18u, 99u, true, (IMP)&hooked_pe_render, NULL},
    {"pe_prewarm", "BWPhotonicEngineNode", "handleStillImagePrewarmWithSettings:forInput:", false, 18u, 99u, true, (IMP)&hooked_pe_prewarm, NULL},
    {"ub_prewarm", "BWUBNode", "handleStillImagePrewarmWithSettings:forInput:", false, 18u, 99u, true, (IMP)&hooked_pe_prewarm, NULL},
    {"turnstile", "BWStillImageTurnstileNode", "renderSampleBuffer:forInput:", false, 18u, 99u, true, (IMP)&hooked_turnstile_render, &gOrigTurnstileRender},
    {"still_scaler", "BWStillImageScalerNode", "renderSampleBuffer:forInput:", false, 18u, 99u, true, (IMP)&hooked_node_passthrough, NULL},
    {"meteor", "BWMeteorHeadroomNode", "renderSampleBuffer:forInput:", false, 18u, 99u, true, (IMP)&hooked_node_passthrough, NULL},
    {"penc_render", "BWPhotoEncoderNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_penc_render, &gOrigPencRender},
    {"sic_cap", "BWStillImageCoordinatorNode", "captureStillImageNowWithSettings:", false, 18u, 99u, false, (IMP)&hooked_sic_cap, &gOrigSicCap},
    {"sic_init_cap", "BWStillImageCoordinatorNode", "initiateStillImageCaptureNowWithSettings:", false, 18u, 99u, true, (IMP)&hooked_sic_init_cap, &gOrigSicInitCap},
    {"sis_render", "BWStillImageSampleBufferSinkNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_sis_render, &gOrigSisRender},
    {"should_discard_still", "BWFigVideoCaptureStream", "sourceNodeShouldDiscardStillImageSampleBuffer:sensorRawOutput:", false, 18u, 99u, true, (IMP)&hooked_should_discard_still, &gOrigShouldDiscardStill},
};

const QCamHookDescriptor *qcam_photo_hook_descriptors(size_t *outCount) {
    if (outCount) *outCount = sizeof(kPhotoHooks) / sizeof(kPhotoHooks[0]);
    return kPhotoHooks;
}
