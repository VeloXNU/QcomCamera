/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 VideoToolbox SW H.264/HEVC registration + GPU-accelerated MJPEG fallback + A/V sync. */

#include "CmCaptureProfile.h"
#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"
#include "QcomCameraIsp.h"

#include <CoreAudio/CoreAudioTypes.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <ImageIO/ImageIO.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static IMP gOrigMovieVidSettings = NULL;
static IMP gOrigFcoordRender = NULL;
static IMP gOrigVcompSetCfg = NULL;
static IMP gOrigVcompRender = NULL;
static IMP gOrigQtRender = NULL;
static IMP gOrigQtFinish = NULL;
static IMP gOrigAudioStart = NULL;
static IMP gOrigAudioStop = NULL;

static _Atomic uint32_t gAudioGen = 0u;
static _Atomic bool gAudioBypassActive = false;
static pthread_mutex_t gAudioThreadLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t gAudioThread = NULL;
static bool gAudioThreadJoinable = false;

static pthread_mutex_t gMoviePathLock = PTHREAD_MUTEX_INITIALIZER;
static char gLastMoviePath[256] = {0};

/* Tier 0 = SW H.264, Tier 1 = VCPHEVC ('hvc1'), Tier 2 = GPU NV12->BGRA Motion-JPEG */
static _Atomic int gVtTier = 2;
static _Atomic int gLockedRecTier = -1;
static _Atomic bool gHeicAvailable = false;
static char gH264EncId[128] = "com.apple.videotoolbox.videoencoder.h264.sw";
static char gHevcEncId[128] = "com.apple.videotoolbox.videoencoder.hevc.vcp";

static pthread_mutex_t gVtLock = PTHREAD_MUTEX_INITIALIZER;
static VTCompressionSessionRef gVtSess = NULL;
static uint32_t gVtW = 0u;
static uint32_t gVtH = 0u;
static id gVtOutNode = nil;
static _Atomic bool gForceNextKeyframe = true;
static _Atomic uint64_t gVtOutFrames = 0u;
static _Atomic uint64_t gDirectOutFrames = 0u;
static _Atomic uint32_t gVtSessionGen = 0u;
static _Atomic bool gVtTierProven = false;
static double gLastVtEncodeHost = 0.0;
static CMTime gLastDirectPts;

static pthread_mutex_t gMjpegPoolLock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef gMjpegBgraPool = NULL;
static uint32_t gMjpegBgraW = 0u;
static uint32_t gMjpegBgraH = 0u;

static _Atomic uint64_t gQtVidFrames = 0u;
static _Atomic uint64_t gQtVidBytes = 0u;
static double gQtFirstHost = 0.0;
static double gQtLastHost = 0.0;
static _Atomic bool gFinishPending = false;

static double mach_delta_ms(uint64_t t0, uint64_t t1) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    if (t1 <= t0) return 0.0;
    return (double)(((t1 - t0) * tb.numer) / tb.denom) / 1e6;
}

/* ---------- SW Video Codec Registration & Self-Test ---------- */

typedef struct {
    _Atomic int frames;
    _Atomic int lastStatus;
    _Atomic size_t bytes;
} CodecBenchCtx;

static void codec_bench_cb(void *refCon, void *sourceFrameRefCon, OSStatus status,
                           VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    (void)sourceFrameRefCon;
    (void)infoFlags;
    CodecBenchCtx *ctx = (CodecBenchCtx *)refCon;
    if (!ctx) return;
    if (status != noErr) {
        atomic_store(&ctx->lastStatus, (int)status);
        return;
    }
    if (sampleBuffer) {
        atomic_fetch_add(&ctx->bytes, CMSampleBufferGetTotalSampleSize(sampleBuffer));
        atomic_fetch_add(&ctx->frames, 1);
    }
}

static bool test_vt_codec(uint32_t codecType, const char *encIdCstr, double *outMs) {
    if (outMs) *outMs = 0.0;
    CFStringRef encId = encIdCstr
        ? CFStringCreateWithCString(kCFAllocatorDefault, encIdCstr, kCFStringEncodingUTF8) : NULL;
    CFDictionaryRef spec = NULL;
    if (encId) {
        const void *sk[1] = {kVTVideoEncoderSpecification_EncoderID};
        const void *sv[1] = {encId};
        spec = CFDictionaryCreate(kCFAllocatorDefault, sk, sv, 1,
                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(encId);
    }

    CodecBenchCtx ctx = {0};
    VTCompressionSessionRef sess = NULL;
    OSStatus rc = VTCompressionSessionCreate(
        kCFAllocatorDefault, 1920, 1080, codecType, spec, NULL, NULL,
        codec_bench_cb, &ctx, &sess);
    if (spec) CFRelease(spec);
    if (rc != noErr || !sess) {
        if (sess) CFRelease(sess);
        return false;
    }

    (void)VTSessionSetProperty(sess, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    (void)VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    int32_t br = 12000000, ki = 30;
    CFNumberRef nBr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
    CFNumberRef nKi = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ki);
    if (nBr) { (void)VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate, nBr); CFRelease(nBr); }
    if (nKi) { (void)VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameInterval, nKi); CFRelease(nKi); }
    OSStatus prepRc = VTCompressionSessionPrepareToEncodeFrames(sess);

    CVPixelBufferPoolRef pool = (prepRc == noErr)
        ? qcam_create_64b_pool(1920u, 1080u, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) : NULL;
    CVPixelBufferRef pb = NULL;
    if (pool) CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);

    bool ok = false;
    if (prepRc == noErr && pb) {
        uint64_t t0 = mach_absolute_time();
        for (int i = 0; i < 3; ++i) {
            CMTime pts = CMTimeMake(i, 30);
            CMTime dur = CMTimeMake(1, 30);
            if (VTCompressionSessionEncodeFrame(sess, pb, pts, dur, NULL, NULL, NULL) != noErr) break;
        }
        OSStatus compRc = VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
        double elapsed = mach_delta_ms(t0, mach_absolute_time());
        if (outMs) *outMs = elapsed / 3.0;
        ok = (compRc == noErr && atomic_load(&ctx.frames) >= 1 && atomic_load(&ctx.bytes) > 0u);
    }

    if (pb) CVPixelBufferRelease(pb);
    if (pool) CVPixelBufferPoolRelease(pool);
    VTCompressionSessionInvalidate(sess);
    CFRelease(sess);
    return ok;
}

static bool test_heic_imageio_once(void) {
    const uint32_t kDim = 256u;
    const uint8_t kRefB = 50u, kRefG = 100u, kRefR = 200u, kRefA = 255u;

    CVPixelBufferPoolRef pool = qcam_create_64b_pool(kDim, kDim, kCVPixelFormatType_32BGRA);
    CVPixelBufferRef pb = NULL;
    if (pool) CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
    if (!pb) {
        if (pool) CVPixelBufferPoolRelease(pool);
        qcam_klog("HEIC_PROBE ok=0 color=0 speed=0 rt_rgb=0,0,0 bytes=0 enc_ms=0.00 est12mp_ms=0.0");
        return false;
    }

    if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        if (base && stride >= (size_t)kDim * 4u) {
            for (uint32_t y = 0u; y < kDim; ++y) {
                uint8_t *row = base + (size_t)y * stride;
                for (uint32_t x = 0u; x < kDim; ++x) {
                    row[x * 4u + 0u] = kRefB;
                    row[x * 4u + 1u] = kRefG;
                    row[x * 4u + 2u] = kRefR;
                    row[x * 4u + 3u] = kRefA;
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
    }

    bool colorOk = false;
    bool speedOk = false;
    uint8_t decR = 0u, decG = 0u, decB = 0u;
    CFIndex encLen = 0;
    double encMs = 0.0;
    double est12mpMs = 0.0;

    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        const void *base = CVPixelBufferGetBaseAddress(pb);
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        CGDataProviderRef prov = base ? CGDataProviderCreateWithData(NULL, base, stride * kDim, NULL) : NULL;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGImageRef img = (prov && cs)
            ? CGImageCreate(kDim, kDim, 8, 32, stride, cs,
                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little,
                            prov, NULL, false, kCGRenderingIntentDefault)
            : NULL;
        if (img) {
            CFMutableDataRef data = CFDataCreateMutable(kCFAllocatorDefault, 0);
            CGImageDestinationRef dst = data ? CGImageDestinationCreateWithData(data, CFSTR("public.heic"), 1, NULL) : NULL;
            if (dst) {
                uint64_t t0 = mach_absolute_time();
                CGImageDestinationAddImage(dst, img, NULL);
                bool finalized = CGImageDestinationFinalize(dst);
                uint64_t t1 = mach_absolute_time();
                encMs = mach_delta_ms(t0, t1);
                est12mpMs = encMs * ((4032.0 * 3024.0) / ((double)kDim * (double)kDim));
                encLen = data ? CFDataGetLength(data) : 0;
                CFRelease(dst);

                if (finalized && encLen > 64) {
                    speedOk = (est12mpMs <= 350.0);
                    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
                    CGImageRef decImg = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
                    if (decImg && cs) {
                        uint8_t *decBuf = (uint8_t *)calloc((size_t)kDim * (size_t)kDim * 4u, 1u);
                        CGContextRef ctx = decBuf
                            ? CGBitmapContextCreate(
                                decBuf, kDim, kDim, 8, (size_t)kDim * 4u, cs,
                                kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little)
                            : NULL;
                        if (ctx) {
                            CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)kDim, (CGFloat)kDim), decImg);
                            const uint8_t *cp = decBuf + ((size_t)(kDim / 2u) * (size_t)kDim + (size_t)(kDim / 2u)) * 4u;
                            decB = cp[0];
                            decG = cp[1];
                            decR = cp[2];
                            colorOk = (abs((int)decR - (int)kRefR) <= 45 &&
                                       abs((int)decG - (int)kRefG) <= 45 &&
                                       abs((int)decB - (int)kRefB) <= 45);
                            CGContextRelease(ctx);
                        }
                        free(decBuf);
                        CGImageRelease(decImg);
                    }
                    if (src) CFRelease(src);
                }
            }
            if (data) CFRelease(data);
            CGImageRelease(img);
        }
        if (cs) CGColorSpaceRelease(cs);
        if (prov) CGDataProviderRelease(prov);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    }

    CVPixelBufferRelease(pb);
    CVPixelBufferPoolRelease(pool);

    bool ok = colorOk && speedOk;
    qcam_klog("HEIC_PROBE ok=%d color=%d speed=%d rt_rgb=%u,%u,%u bytes=%ld enc_ms=%.2f est12mp_ms=%.1f",
              ok ? 1 : 0, colorOk ? 1 : 0, speedOk ? 1 : 0,
              decR, decG, decB, (long)encLen, encMs, est12mpMs);
    return ok;
}

static void register_sw_encoders_impl(void) {
    typedef void (*VoidFn)(void);
    typedef OSStatus (*VTRegFn)(uint32_t, CFDictionaryRef, void *);

    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_GLOBAL);
    VTRegFn regFn = vt ? (VTRegFn)dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
    CFStringRef *kId = vt ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
    CFStringRef *kName = vt ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
    CFStringRef *kHw = vt ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

    void *h264Lib = dlopen("/System/Library/VideoCodecs/H264SW.videocodec", RTLD_LAZY | RTLD_LOCAL);
    if (h264Lib) {
        VoidFn r = (VoidFn)dlsym(h264Lib, "VCPAVCRegisterEncoder");
        if (r) r();
        static const char *const kH264Factories[5] = {
            "H264VideoEncoder_CreateInstance",
            "AVCVideoEncoder_CreateInstance",
            "VCPAVCVideoEncoder_CreateInstance",
            "AVCEncoder_CreateInstance",
            "H264Encoder_CreateInstance",
        };
        for (size_t i = 0; i < sizeof(kH264Factories) / sizeof(kH264Factories[0]); ++i) {
            void *fn = dlsym(h264Lib, kH264Factories[i]);
            if (fn && regFn && kId && kName && kHw && *kId && *kName && *kHw) {
                const void *ks[3] = {*kId, *kName, *kHw};
                const void *vs[3] = {
                    CFSTR("com.apple.videotoolbox.videoencoder.h264.sw"),
                    CFSTR("H.264 (H264SW, software)"),
                    kCFBooleanFalse,
                };
                CFDictionaryRef info = CFDictionaryCreate(
                    kCFAllocatorDefault, ks, vs, 3,
                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                if (info) { (void)regFn(kCMVideoCodecType_H264, info, fn); CFRelease(info); }
                break;
            }
        }
    }

    void *hevcLib = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_LAZY | RTLD_LOCAL);
    if (hevcLib) {
        VoidFn r = (VoidFn)dlsym(hevcLib, "VCPHEVCRegisterEncoder");
        if (r) r();
        void *createFn = dlsym(hevcLib, "HEVCVideoEncoder_CreateInstance");
        if (createFn && regFn && kId && kName && kHw && *kId && *kName && *kHw) {
            const void *ks[3] = {*kId, *kName, *kHw};
            const void *vs[3] = {
                CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"),
                CFSTR("HEVC (VCPHEVC, software)"),
                kCFBooleanFalse,
            };
            CFDictionaryRef info = CFDictionaryCreate(
                kCFAllocatorDefault, ks, vs, 3,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (info) { (void)regFn(kCMVideoCodecType_HEVC, info, createFn); CFRelease(info); }
        }
    }

    const char *h264Cands[5] = {gH264EncId, NULL, NULL, NULL, NULL};
    const char *hevcCands[5] = {gHevcEncId, NULL, NULL, NULL, NULL};
    char h264Pool[4][128];
    char hevcPool[4][128];
    size_t h264Count = 1u;
    size_t hevcCount = 1u;
    memset(h264Pool, 0, sizeof(h264Pool));
    memset(hevcPool, 0, sizeof(hevcPool));

    const void *optKey = CFSTR("RevealHiddenEncoders");
    const void *optVal = kCFBooleanTrue;
    CFDictionaryRef listOpts = CFDictionaryCreate(
        kCFAllocatorDefault, &optKey, &optVal, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef list = NULL;
    if (VTCopyVideoEncoderList(listOpts, &list) == noErr && list) {
        CFIndex n = CFArrayGetCount(list);
        for (CFIndex i = 0; i < n; ++i) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
            CFNumberRef ctNum = d ? (CFNumberRef)CFDictionaryGetValue(d, kVTVideoEncoderList_CodecType) : NULL;
            CFStringRef eid = d ? (CFStringRef)CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID) : NULL;
            CFBooleanRef isHw = d ? (CFBooleanRef)CFDictionaryGetValue(d, kVTVideoEncoderList_IsHardwareAccelerated) : NULL;
            if (!ctNum || !eid) continue;
            if (isHw == kCFBooleanTrue) continue;
            uint32_t ct = 0u;
            CFNumberGetValue(ctNum, kCFNumberSInt32Type, &ct);
            char idBuf[128] = {0};
            if (!CFStringGetCString(eid, idBuf, sizeof(idBuf), kCFStringEncodingUTF8) || !idBuf[0]) continue;
            if (ct == kCMVideoCodecType_H264 && h264Count < 5u && strcmp(idBuf, gH264EncId) != 0) {
                snprintf(h264Pool[h264Count - 1u], sizeof(h264Pool[0]), "%s", idBuf);
                h264Cands[h264Count] = h264Pool[h264Count - 1u];
                ++h264Count;
            } else if (ct == kCMVideoCodecType_HEVC && hevcCount < 5u && strcmp(idBuf, gHevcEncId) != 0) {
                snprintf(hevcPool[hevcCount - 1u], sizeof(hevcPool[0]), "%s", idBuf);
                hevcCands[hevcCount] = hevcPool[hevcCount - 1u];
                ++hevcCount;
            }
        }
        CFRelease(list);
    }
    if (listOpts) CFRelease(listOpts);

    bool h264Ok = false, hevcOk = false;
    double bestH264Ms = 0.0, bestHevcMs = 0.0;
    for (size_t i = 0; i < h264Count; ++i) {
        double ms = 0.0;
        if (h264Cands[i] && test_vt_codec(kCMVideoCodecType_H264, h264Cands[i], &ms)) {
            if (!h264Ok || ms < bestH264Ms) {
                h264Ok = true;
                bestH264Ms = ms;
                if (h264Cands[i] != gH264EncId) snprintf(gH264EncId, sizeof(gH264EncId), "%s", h264Cands[i]);
            }
        }
    }
    for (size_t i = 0; i < hevcCount; ++i) {
        double ms = 0.0;
        if (hevcCands[i] && test_vt_codec(kCMVideoCodecType_HEVC, hevcCands[i], &ms)) {
            if (!hevcOk || ms < bestHevcMs) {
                hevcOk = true;
                bestHevcMs = ms;
                if (hevcCands[i] != gHevcEncId) snprintf(gHevcEncId, sizeof(gHevcEncId), "%s", hevcCands[i]);
            }
        }
    }
    bool heicOk = test_heic_imageio_once();

    bool h264Rt = h264Ok && bestH264Ms > 0.0 && bestH264Ms <= 33.0;
    bool hevcRt = hevcOk && bestHevcMs > 0.0 && bestHevcMs <= 33.0;
    int chosenTier = h264Rt ? 0 : (hevcRt ? 1 : 2);
    atomic_store(&gVtTier, chosenTier);
    atomic_store(&gHeicAvailable, heicOk);
    qcam_klog("VIDEO_CODEC_READY tier=%d h264=%d(%.2fms) hevc=%d(%.2fms) heic=%d",
              chosenTier, h264Ok ? 1 : 0, bestH264Ms, hevcOk ? 1 : 0, bestHevcMs, heicOk ? 1 : 0);
}

void qcam_register_sw_video_encoders(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, register_sw_encoders_impl);
}

bool qcam_heic_encoder_available(void) {
    return atomic_load(&gHeicAvailable);
}

/* ---------- Movie Settings & Video Compressor ---------- */

static CFDictionaryRef normalize_video_settings(CFDictionaryRef orig) {
    if (!orig || CFGetTypeID(orig) != CFDictionaryGetTypeID()) return NULL;
    /* Synchronously finish encoder probe so recording configuration never races startup thread. */
    qcam_register_sw_video_encoders();
    int tier = atomic_load(&gVtTier);
    atomic_store(&gLockedRecTier, tier);
    if (tier == 0 || tier == 1) {
        /* Keep or select working SW H.264 / HEVC; no rewrite to JPEG unless tier >= 2. */
        CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, orig);
        if (!m) return NULL;
        CFStringRef codecStr = (tier == 0) ? CFSTR("avc1") : CFSTR("hvc1");
        int32_t codecFourcc = (tier == 0) ? (int32_t)kCMVideoCodecType_H264 : (int32_t)kCMVideoCodecType_HEVC;
        CFDictionarySetValue(m, CFSTR("AVVideoCodecKey"), codecStr);
        CFNumberRef nCt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &codecFourcc);
        if (nCt) {
            if (CFDictionaryContainsKey(m, CFSTR("CodecType"))) {
                CFDictionarySetValue(m, CFSTR("CodecType"), nCt);
            }
            CFRelease(nCt);
        }
        return m;
    }

    CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, orig);
    if (!m) return NULL;
    CFDictionarySetValue(m, CFSTR("AVVideoCodecKey"), CFSTR("jpeg"));
    int32_t jCt = (int32_t)kCMVideoCodecType_JPEG;
    CFNumberRef nCt = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &jCt);
    if (nCt) {
        if (CFDictionaryContainsKey(m, CFSTR("CodecType"))) {
            CFDictionarySetValue(m, CFSTR("CodecType"), nCt);
        }
        CFRelease(nCt);
    }
    double q = 0.72;
    CFNumberRef nQ = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &q);
    if (nQ) {
        const void *qk[1] = {CFSTR("Quality")};
        const void *qv[1] = {nQ};
        CFDictionaryRef cp = CFDictionaryCreate(
            kCFAllocatorDefault, qk, qv, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (cp) {
            CFDictionarySetValue(m, CFSTR("AVVideoCompressionPropertiesKey"), cp);
            CFRelease(cp);
        }
        CFRelease(nQ);
    }
    return m;
}

static id hooked_movie_vid_settings(id self, SEL _cmd) {
    SEL urlSel = sel_registerName("outputURL");
    if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), urlSel)) {
        id u = ((id (*)(id, SEL))objc_msgSend)(self, urlSel);
        SEL pathSel = sel_registerName("path");
        if (u && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(u, sel_registerName("respondsToSelector:"), pathSel)) {
            CFStringRef ps = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(u, pathSel);
            if (ps && CFGetTypeID(ps) == CFStringGetTypeID()) {
                char buf[256] = {0};
                if (CFStringGetCString(ps, buf, sizeof(buf), kCFStringEncodingUTF8) && buf[0]) {
                    pthread_mutex_lock(&gMoviePathLock);
                    bool changed = (strcmp(gLastMoviePath, buf) != 0);
                    if (changed) {
                        snprintf(gLastMoviePath, sizeof(gLastMoviePath), "%s", buf);
                    }
                    pthread_mutex_unlock(&gMoviePathLock);
                    if (changed) {
                        qcam_klog("MOVIE_OUT_URL path=%s", buf);
                    }
                }
            }
        }
    }
    id ret = gOrigMovieVidSettings ? ((id (*)(id, SEL))gOrigMovieVidSettings)(self, _cmd) : nil;
    if (ret && CFGetTypeID((CFTypeRef)ret) == CFDictionaryGetTypeID()) {
        CFDictionaryRef norm = normalize_video_settings((CFDictionaryRef)ret);
        if (norm) {
            ((void (*)(id, SEL))objc_msgSend)((id)norm, sel_registerName("autorelease"));
            return (id)norm;
        }
    }
    return ret;
}

/* ---------- FileCoordinator & A/V Sync Telemetry ---------- */

typedef struct {
    ptrdiff_t recState;
    ptrdiff_t firstAudPts;
    ptrdiff_t startAfterPts;
    bool init;
} FcoordIvars;

static FcoordIvars gFcoordIvars = {-1, -1, -1, false};

static void init_fcoord_ivars_once(void) {
    Class cls = objc_getClass("BWFileCoordinatorNode");
    if (!cls) return;
    Ivar iv;
    if ((iv = class_getInstanceVariable(cls, "_recordingState"))) gFcoordIvars.recState = ivar_getOffset(iv);
    if ((iv = class_getInstanceVariable(cls, "_firstAudioPTSReadyForRecording"))) gFcoordIvars.firstAudPts = ivar_getOffset(iv);
    if ((iv = class_getInstanceVariable(cls, "_startAfterPTS"))) gFcoordIvars.startAfterPts = ivar_getOffset(iv);
    gFcoordIvars.init = true;
}

static void init_fcoord_ivars(id obj) {
    (void)obj;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, init_fcoord_ivars_once);
}

static pthread_mutex_t gAvLock = PTHREAD_MUTEX_INITIALIZER;
static double gLastVidPts = -1.0;
static double gLastVidHost = -1.0;
static double gLastAudPts = -1.0;
static double gLastAudHost = -1.0;
static bool gAudOffValid = false;
static CMTime gAudOff;
static CMTime gAudLastOutPts;
static bool gVidOffValid = false;
static CMTime gVidOff;
static CMTime gVidLastOutPts;

static void reset_av_sync_state(void) {
    pthread_mutex_lock(&gAvLock);
    gAudOffValid = false;
    gVidOffValid = false;
    gAudLastOutPts = kCMTimeInvalid;
    gVidLastOutPts = kCMTimeInvalid;
    gLastVidPts = -1.0;
    gLastVidHost = -1.0;
    gLastAudPts = -1.0;
    gLastAudHost = -1.0;
    pthread_mutex_unlock(&gAvLock);
}

static CMSampleBufferRef restamp_sample_pts(CMSampleBufferRef sb, CMTime newPts) {
    CMSampleTimingInfo ti = kCMTimingInfoInvalid;
    if (CMSampleBufferGetSampleTimingInfo(sb, 0, &ti) != noErr) return NULL;
    ti.presentationTimeStamp = newPts;
    if (CMTIME_IS_NUMERIC(ti.decodeTimeStamp)) ti.decodeTimeStamp = newPts;
    CMSampleBufferRef out = NULL;
    return (CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sb, 1, &ti, &out) == noErr)
        ? out : NULL;
}

static CMSampleBufferRef sync_stream_pts(CMSampleBufferRef sb, CMTime pts, CMTime hostNow,
                                         double initThreshS, double resyncThreshS,
                                         bool *offValid, CMTime *offVal, CMTime *lastOutPts,
                                         double *lastPtsOut, double *lastHostOut,
                                         CMTime *outEffectivePts, const char *tag) {
    double ptsS = CMTimeGetSeconds(pts);
    double hostS = CMTimeGetSeconds(hostNow);
    CMTime newPts = pts;
    bool needRestamp = false;
    if (!*offValid && fabs(ptsS - hostS) > initThreshS) {
        *offVal = CMTimeSubtract(hostNow, pts);
        *offValid = true;
        newPts = hostNow;
        needRestamp = true;
        qcam_klog("%s orig=%.2f host=%.2f off=%.2f", tag, ptsS, hostS, CMTimeGetSeconds(*offVal));
    } else if (*offValid) {
        newPts = CMTimeAdd(pts, *offVal);
        needRestamp = true;
        if (fabs(CMTimeGetSeconds(newPts) - hostS) > resyncThreshS) {
            *offVal = CMTimeSubtract(hostNow, pts);
            newPts = hostNow;
            qcam_klog("%s_RESYNC orig=%.2f host=%.2f off=%.2f", tag, ptsS, hostS, CMTimeGetSeconds(*offVal));
        }
    }
    /* Strict monotonicity: never emit backwards PTS even after a clock resync. */
    if (lastOutPts && CMTIME_IS_NUMERIC(*lastOutPts) && CMTimeCompare(newPts, *lastOutPts) <= 0) {
        newPts = CMTimeAdd(*lastOutPts, CMTimeMake(1, 1000));
        needRestamp = true;
    }
    if (lastOutPts) *lastOutPts = newPts;
    *lastPtsOut = CMTimeGetSeconds(newPts);
    *lastHostOut = hostS;
    if (outEffectivePts) *outEffectivePts = newPts;
    return needRestamp ? restamp_sample_pts(sb, newPts) : NULL;
}

static void hooked_fcoord_render(id self, SEL _cmd, id sbuf, id input) {
    init_fcoord_ivars(self);
    static _Atomic uint64_t vidFrameCnt = 0u;
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    CMSampleBufferRef restamped = NULL;
    uint32_t mt = 0u;
    CMTime effPts = kCMTimeInvalid;
    bool isVidFrame = false;
    double hostS = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));

    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        mt = fd ? (uint32_t)CMFormatDescriptionGetMediaType(fd) : 0u;
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        CMTime hostNow = CMClockGetTime(CMClockGetHostTimeClock());
        hostS = CMTimeGetSeconds(hostNow);
        effPts = pts;

        pthread_mutex_lock(&gAvLock);
        if (mt == kCMMediaType_Audio && CMTIME_IS_NUMERIC(pts)) {
            restamped = sync_stream_pts(sb, pts, hostNow, 0.1, 1.0,
                                        &gAudOffValid, &gAudOff, &gAudLastOutPts,
                                        &gLastAudPts, &gLastAudHost, &effPts, "FCOORD_AUD_SYNC");
        } else if (mt == kCMMediaType_Video && CMTIME_IS_NUMERIC(pts)) {
            if (CMSampleBufferGetImageBuffer(sb)) {
                isVidFrame = true;
                restamped = sync_stream_pts(sb, pts, hostNow, 0.5, 1.0,
                                            &gVidOffValid, &gVidOff, &gVidLastOutPts,
                                            &gLastVidPts, &gLastVidHost, &effPts, "FCOORD_VID_SYNC");
            } else {
                gLastVidPts = CMTimeGetSeconds(pts);
                gLastVidHost = hostS;
            }
        }
        double vPts = gLastVidPts, vHost = gLastVidHost;
        double aPts = gLastAudPts, aHost = gLastAudHost;
        pthread_mutex_unlock(&gAvLock);

        if (isVidFrame && qcam_is_video_recording_active() && vPts > 0.0 && aPts > 0.0) {
            uint64_t vn = atomic_fetch_add(&vidFrameCnt, 1u) + 1u;
            if ((vn % 30u) == 0u) {
                double skewMs = ((vPts - vHost) - (aPts - aHost)) * 1000.0;
                double rawMs = (vPts - aPts) * 1000.0;
                qcam_klog("FCOORD_AV_DELTA vid=%.3f aud=%.3f delta_ms=%.1f raw_ms=%.1f",
                          vPts, aPts, skewMs, rawMs);
            }
        }
    }

    bool recActive = qcam_is_video_recording_active();
    int32_t recState = (gFcoordIvars.recState > 0)
        ? *(const int32_t *)((const uint8_t *)self + gFcoordIvars.recState) : -1;
    if (recActive && recState == 3) {
        if (gFcoordIvars.startAfterPts > 0) {
            CMTime *saPtr = (CMTime *)((uint8_t *)self + gFcoordIvars.startAfterPts);
            if (CMTIME_IS_NUMERIC(*saPtr) && fabs(CMTimeGetSeconds(*saPtr) - hostS) > 2.0) {
                *saPtr = kCMTimeInvalid;
            }
        }
        if (mt == kCMMediaType_Audio && gFcoordIvars.firstAudPts > 0) {
            CMTime *firstAudPtr = (CMTime *)((uint8_t *)self + gFcoordIvars.firstAudPts);
            CMTime firstAud = *firstAudPtr;
            if (!CMTIME_IS_VALID(firstAud) || (CMTIME_IS_NUMERIC(effPts) && CMTimeCompare(effPts, firstAud) < 0)) {
                *firstAudPtr = kCMTimeZero;
            }
        }
    }

    if (gOrigFcoordRender) {
        ((void (*)(id, SEL, id, id))gOrigFcoordRender)(self, _cmd, restamped ? (id)restamped : sbuf, input);
    }

    if (restamped) CFRelease(restamped);
}

static void hooked_vcomp_set_cfg(id self, SEL _cmd, id settings) {
    CFDictionaryRef patched = NULL;
    if (settings && CFGetTypeID((CFTypeRef)settings) == CFDictionaryGetTypeID()) {
        patched = normalize_video_settings((CFDictionaryRef)settings);
    }
    if (gOrigVcompSetCfg) {
        ((void (*)(id, SEL, id))gOrigVcompSetCfg)(self, _cmd, patched ? (id)patched : settings);
    }
    if (patched) CFRelease(patched);
}

static void vcomp_vt_output_cb(void *refCon, void *frameRefCon, OSStatus status,
                                VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    /* Dropped real-time frame is normal under load and must never trigger a codec switch. */
    if (status == noErr && (infoFlags & kVTEncodeInfo_FrameDropped) != 0) {
        return;
    }
    if (status != noErr || !sampleBuffer || !CMSampleBufferDataIsReady(sampleBuffer)) {
        uint32_t gen = (uint32_t)(uintptr_t)frameRefCon;
        static _Atomic int errCnt = 0;
        if (atomic_fetch_add(&errCnt, 1) < 4) {
            int locked = atomic_load(&gLockedRecTier);
            qcam_klog("VCOMP_SW_ERR tier=%d gen=%u st=%d sb=%d",
                      (locked >= 0) ? locked : atomic_load(&gVtTier), gen, (int)status, sampleBuffer ? 1 : 0);
        }
        return;
    }
    atomic_store(&gVtTierProven, true);
    uint64_t n = atomic_fetch_add(&gVtOutFrames, 1u) + 1u;
    if (n == 1u || (n % 30u) == 0u) {
        int locked = atomic_load(&gLockedRecTier);
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
        qcam_klog("VCOMP_SW_OUT tier=%d n=%llu bytes=%zu",
                  (locked >= 0) ? locked : atomic_load(&gVtTier), (unsigned long long)n, bb ? CMBlockBufferGetDataLength(bb) : 0u);
    }
    id outObj = (id)refCon;
    if (!outObj) return;
    ((void (*)(id, SEL, id))objc_msgSend)(outObj, sel_registerName("emitSampleBuffer:"), (id)sampleBuffer);
}

/* Zero-malloc GPU-accelerated NV12->BGRA->JPEG fallback when VT SW H.264/HEVC isn't active. */
static CMSampleBufferRef encode_nv12_to_jpeg_gpu_sbuf(CVPixelBufferRef pb, CMTime pts) {
    if (!pb) return NULL;
    uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
    uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
    if (w < 2u || h < 2u) return NULL;

    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    CVPixelBufferRef bgraPb = NULL;
    CVPixelBufferRef lockedPb = NULL;
    if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
        lockedPb = CVPixelBufferRetain(pb);
    } else {
        pthread_mutex_lock(&gMjpegPoolLock);
        bgraPb = qcam_acquire_pooled_surface(
            &gMjpegBgraPool, &gMjpegBgraW, &gMjpegBgraH, w, h, kCVPixelFormatType_32BGRA);
        pthread_mutex_unlock(&gMjpegPoolLock);
        if (!bgraPb || !qcom_metal_nv12_to_bgra(pb, bgraPb)) {
            if (bgraPb) CVPixelBufferRelease(bgraPb);
            return NULL;
        }
        lockedPb = bgraPb;
    }

    if (CVPixelBufferLockBaseAddress(lockedPb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        CVPixelBufferRelease(lockedPb);
        return NULL;
    }
    const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(lockedPb);
    size_t stride = CVPixelBufferGetBytesPerRow(lockedPb);
    CFMutableDataRef jpgData = CFDataCreateMutable(kCFAllocatorDefault, 0);
    bool encoded = false;
    if (base && stride >= (size_t)w * 4u && jpgData) {
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, base, stride * h, NULL);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGImageRef img = (prov && cs)
            ? CGImageCreate(w, h, 8, 32, stride, cs,
                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little,
                            prov, NULL, false, kCGRenderingIntentDefault)
            : NULL;
        CGImageDestinationRef dst = img ? CGImageDestinationCreateWithData(jpgData, CFSTR("public.jpeg"), 1, NULL) : NULL;
        if (dst) {
            double q = 0.72;
            CFNumberRef nQ = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &q);
            const void *pk[1] = {kCGImageDestinationLossyCompressionQuality};
            const void *pv[1] = {nQ};
            CFDictionaryRef props = nQ ? CFDictionaryCreate(
                kCFAllocatorDefault, pk, pv, 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
            CGImageDestinationAddImage(dst, img, props);
            encoded = CGImageDestinationFinalize(dst);
            if (props) CFRelease(props);
            if (nQ) CFRelease(nQ);
            CFRelease(dst);
        }
        if (img) CGImageRelease(img);
        if (cs) CGColorSpaceRelease(cs);
        if (prov) CGDataProviderRelease(prov);
    }
    CVPixelBufferUnlockBaseAddress(lockedPb, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(lockedPb);

    size_t jpgLen = (encoded && jpgData) ? (size_t)CFDataGetLength(jpgData) : 0u;
    if (jpgLen == 0u) {
        if (jpgData) CFRelease(jpgData);
        return NULL;
    }

    void *mem = malloc(jpgLen);
    if (!mem) {
        CFRelease(jpgData);
        return NULL;
    }
    memcpy(mem, CFDataGetBytePtr(jpgData), jpgLen);
    CFRelease(jpgData);

    CMBlockBufferRef bb = NULL;
    OSStatus rc = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, mem, jpgLen, kCFAllocatorMalloc, NULL, 0, jpgLen, 0, &bb);
    if (rc != noErr || !bb) {
        free(mem);
        if (bb) CFRelease(bb);
        return NULL;
    }

    CMVideoFormatDescriptionRef vfd = NULL;
    int32_t depth = 24;
    CFNumberRef nDepth = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &depth);
    const void *vk[2] = {kCMFormatDescriptionExtension_FormatName, kCMFormatDescriptionExtension_Depth};
    const void *vv[2] = {CFSTR("Photo - JPEG"), nDepth};
    CFDictionaryRef ext = nDepth ? CFDictionaryCreate(
        kCFAllocatorDefault, vk, vv, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, kCMVideoCodecType_JPEG, (int32_t)w, (int32_t)h, ext, &vfd);
    if (ext) CFRelease(ext);
    if (nDepth) CFRelease(nDepth);
    if (rc != noErr || !vfd) {
        CFRelease(bb);
        if (vfd) CFRelease(vfd);
        return NULL;
    }

    CMSampleTimingInfo ti = {CMTimeMake(1, 30), pts, kCMTimeInvalid};
    size_t sampleSize = jpgLen;
    CMSampleBufferRef sb = NULL;
    rc = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, vfd, 1, 1, &ti, 1, &sampleSize, &sb);
    CFRelease(bb);
    CFRelease(vfd);
    if (rc != noErr || !sb) {
        if (sb) CFRelease(sb);
        return NULL;
    }

    CFArrayRef attArr = CMSampleBufferGetSampleAttachmentsArray(sb, true);
    if (attArr && CFArrayGetCount(attArr) > 0) {
        CFMutableDictionaryRef att = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attArr, 0);
        if (att) {
            CFDictionarySetValue(att, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
            CFDictionarySetValue(att, kCMSampleAttachmentKey_NotSync, kCFBooleanFalse);
        }
    }
    return sb;
}

static int active_rec_tier(void) {
    int locked = atomic_load(&gLockedRecTier);
    return (locked >= 0) ? locked : atomic_load(&gVtTier);
}

static void ensure_vt_session_locked(uint32_t w, uint32_t h, id outObj) {
    if (w == 0u || h == 0u || !outObj) return;
    qcam_register_sw_video_encoders();
    int tier = active_rec_tier();
    if (gVtSess && (gVtW != w || gVtH != h || gVtOutNode != outObj)) {
        VTCompressionSessionCompleteFrames(gVtSess, kCMTimeInvalid);
        VTCompressionSessionInvalidate(gVtSess);
        CFRelease(gVtSess);
        gVtSess = NULL;
    }
    /* Never switch codec tier mid-recording: if the locked tier fails to open, fail this recording cleanly. */
    if (!gVtSess && tier < 2) {
        if (gVtOutNode != outObj) {
            if (gVtOutNode) ((void (*)(id, SEL))objc_msgSend)(gVtOutNode, sel_registerName("release"));
            gVtOutNode = ((id (*)(id, SEL))objc_msgSend)(outObj, sel_registerName("retain"));
        }
        uint32_t codec = (tier == 0) ? kCMVideoCodecType_H264 : kCMVideoCodecType_HEVC;
        const char *eidStr = (tier == 0) ? gH264EncId : gHevcEncId;
        CFStringRef eid = CFStringCreateWithCString(kCFAllocatorDefault, eidStr, kCFStringEncodingUTF8);
        const void *sk[1] = {kVTVideoEncoderSpecification_EncoderID};
        const void *sv[1] = {eid};
        CFDictionaryRef spec = eid ? CFDictionaryCreate(
            kCFAllocatorDefault, sk, sv, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        if (eid) CFRelease(eid);

        VTCompressionSessionRef s = NULL;
        OSStatus rc = VTCompressionSessionCreate(
            kCFAllocatorDefault, (int32_t)w, (int32_t)h, codec, spec, NULL, NULL,
            vcomp_vt_output_cb, (void *)outObj, &s);
        if (spec) CFRelease(spec);
        if (rc == noErr && s) {
            (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
            (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
            int32_t br = 16000000, ki = 30, fps = 30;
            CFNumberRef nBr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
            CFNumberRef nKi = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ki);
            CFNumberRef nFps = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
            if (nBr) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, nBr); CFRelease(nBr); }
            if (nKi) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, nKi); CFRelease(nKi); }
            if (nFps) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, nFps); CFRelease(nFps); }
            rc = VTCompressionSessionPrepareToEncodeFrames(s);
            if (rc == noErr) {
                gVtSess = s;
                gVtW = w;
                gVtH = h;
                atomic_fetch_add(&gVtSessionGen, 1u);
                atomic_store(&gForceNextKeyframe, true);
                qcam_klog("VCOMP_SW_INIT tier=%d codec=0x%08x %ux%u", tier, codec, w, h);
                return;
            }
            VTCompressionSessionInvalidate(s);
            CFRelease(s);
        }
        qcam_klog("VCOMP_SW_FAIL tier=%d rc=%d %ux%u", tier, (int)rc, w, h);
    }
}

static void flush_vt_session(void) {
    pthread_mutex_lock(&gVtLock);
    VTCompressionSessionRef s = gVtSess ? (VTCompressionSessionRef)CFRetain(gVtSess) : NULL;
    pthread_mutex_unlock(&gVtLock);
    if (s) {
        (void)VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
        CFRelease(s);
    }
}

static void hooked_vcomp_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
    if (!pb) {
        flush_vt_session();
        pthread_mutex_lock(&gVtLock);
        if (gVtSess) {
            VTCompressionSessionInvalidate(gVtSess);
            CFRelease(gVtSess);
            gVtSess = NULL;
        }
        gLastVtEncodeHost = 0.0;
        gLastDirectPts = kCMTimeInvalid;
        pthread_mutex_unlock(&gVtLock);
        atomic_store(&gLockedRecTier, -1);
        atomic_store(&gForceNextKeyframe, true);
        reset_av_sync_state();
        if (gOrigVcompRender) ((void (*)(id, SEL, id, id))gOrigVcompRender)(self, _cmd, sbuf, input);
        return;
    }
    if (!qcam_is_video_recording_active()) return;

    double nowHost = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
    SEL outSel = sel_registerName("output");
    id out = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), outSel)
        ? ((id (*)(id, SEL))objc_msgSend)(self, outSel) : nil;
    if (!out) {
        SEL outsSel = sel_registerName("outputs");
        if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), outsSel)) {
            id outs = ((id (*)(id, SEL))objc_msgSend)(self, outsSel);
            if (outs && CFGetTypeID((CFTypeRef)outs) == CFArrayGetTypeID() &&
                CFArrayGetCount((CFArrayRef)outs) > 0) {
                out = (id)CFArrayGetValueAtIndex((CFArrayRef)outs, 0);
            }
        }
    }

    VTCompressionSessionRef sess = NULL;
    uint32_t sessGen = 0u;
    int activeTier = 0;
    bool paceSkip = false;
    CMTime encPts = kCMTimeInvalid;
    pthread_mutex_lock(&gVtLock);
    int curTier = active_rec_tier();
    double minInt = (curTier >= 2) ? 0.032 : 0.020;
    if (gLastVtEncodeHost > 0.0 && (nowHost - gLastVtEncodeHost) < minInt) {
        paceSkip = true;
    } else {
        gLastVtEncodeHost = nowHost;
        ensure_vt_session_locked((uint32_t)CVPixelBufferGetWidth(pb), (uint32_t)CVPixelBufferGetHeight(pb), out);
        activeTier = active_rec_tier();
        sessGen = atomic_load(&gVtSessionGen);
        if (gVtSess) sess = (VTCompressionSessionRef)CFRetain(gVtSess);
        encPts = CMSampleBufferGetPresentationTimeStamp(sb);
        if (!CMTIME_IS_NUMERIC(encPts)) encPts = CMClockGetTime(CMClockGetHostTimeClock());
        if (!sess && CMTIME_IS_NUMERIC(gLastDirectPts) && CMTimeCompare(encPts, gLastDirectPts) <= 0) {
            encPts = CMTimeAdd(gLastDirectPts, CMTimeMake(1, 30));
        }
        gLastDirectPts = encPts;
    }
    pthread_mutex_unlock(&gVtLock);

    if (paceSkip) return;
    if (sess) {
        CFDictionaryRef fProps = NULL;
        if (atomic_exchange(&gForceNextKeyframe, false)) {
            const void *fk[1] = {kVTEncodeFrameOptionKey_ForceKeyFrame};
            const void *fv[1] = {kCFBooleanTrue};
            fProps = CFDictionaryCreate(
                kCFAllocatorDefault, fk, fv, 1,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        }
        OSStatus encRc = VTCompressionSessionEncodeFrame(
            sess, pb, encPts, kCMTimeInvalid, fProps, (void *)(uintptr_t)sessGen, NULL);
        if (encRc != noErr) {
            static _Atomic int encErrCnt = 0;
            if (atomic_fetch_add(&encErrCnt, 1) < 4) {
                qcam_klog("VCOMP_ENC_ERR tier=%d rc=%d", activeTier, (int)encRc);
            }
        }
        if (fProps) CFRelease(fProps);
        CFRelease(sess);
        return;
    }
    if (activeTier >= 2 && out) {
        CMSampleBufferRef jpgSb = encode_nv12_to_jpeg_gpu_sbuf(pb, encPts);
        if (jpgSb) {
            uint64_t dn = atomic_fetch_add(&gDirectOutFrames, 1u) + 1u;
            if (dn == 1u || (dn % 30u) == 0u) {
                CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(jpgSb);
                qcam_klog("VCOMP_SW_OUT tier=2 n=%llu bytes=%zu",
                          (unsigned long long)dn, bb ? CMBlockBufferGetDataLength(bb) : 0u);
            }
            ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), (id)jpgSb);
            CFRelease(jpgSb);
        }
        return;
    }
    if (gOrigVcompRender) ((void (*)(id, SEL, id, id))gOrigVcompRender)(self, _cmd, sbuf, input);
}

static void *video_finish_thread(void *arg) {
    (void)arg;
    flush_vt_session();
    usleep(300000u);

    char wpath[256] = {0};
    pthread_mutex_lock(&gMoviePathLock);
    snprintf(wpath, sizeof(wpath), "%s", gLastMoviePath);
    gLastMoviePath[0] = '\0';
    pthread_mutex_unlock(&gMoviePathLock);

    struct stat mst = {0};
    int mstat = (wpath[0] ? stat(wpath, &mst) : -1);

    uint64_t frames = atomic_load(&gQtVidFrames);
    uint64_t totBytes = atomic_load(&gQtVidBytes);
    double dt = gQtLastHost - gQtFirstHost;
    double fps = (dt > 0.05 && frames > 1u) ? ((double)(frames - 1u) / dt) : 0.0;
    qcam_klog("MOVIE_SAVED_OK frames=%llu totBytes=%llu dur=%.2f fps=%.1f stat=%d diskSize=%lld path=%s",
              (unsigned long long)frames, (unsigned long long)totBytes,
              dt, fps, mstat, (long long)mst.st_size, wpath[0] ? wpath : "-");
    atomic_store(&gQtVidFrames, 0u);
    atomic_store(&gQtVidBytes, 0u);
    atomic_store(&gFinishPending, false);
    return NULL;
}

void qcam_schedule_video_finish(void) {
    if (atomic_exchange(&gFinishPending, true)) return;
    pthread_t vt = NULL;
    if (pthread_create(&vt, NULL, video_finish_thread, NULL) == 0) {
        pthread_detach(vt);
    } else {
        atomic_store(&gFinishPending, false);
    }
}

static void hooked_qt_render(id self, SEL _cmd, id sbuf, id input) {
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        FourCharCode mt = fd ? CMFormatDescriptionGetMediaType(fd) : 0u;
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
        size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
        if (mt == kCMMediaType_Video && len > 0u) {
            uint64_t n = atomic_fetch_add(&gQtVidFrames, 1u) + 1u;
            uint64_t tot = atomic_fetch_add(&gQtVidBytes, len) + len;
            double now = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
            if (n == 1u) gQtFirstHost = now;
            gQtLastHost = now;
            if (n == 1u || (n % 30u) == 0u) {
                double dt = now - gQtFirstHost;
                double fps = (dt > 0.05 && n > 1u) ? ((double)(n - 1u) / dt) : 0.0;
                uint32_t sub = fd ? (uint32_t)CMFormatDescriptionGetMediaSubType(fd) : 0u;
                CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
                qcam_klog("MOVIE_REC frames=%llu codec=0x%08x %dx%d totBytes=%llu fps=%.1f",
                          (unsigned long long)n, sub, (int)d.width, (int)d.height,
                          (unsigned long long)tot, fps);
            }
        }
    }
    if (gOrigQtRender) ((void (*)(id, SEL, id, id))gOrigQtRender)(self, _cmd, sbuf, input);
}

static void hooked_qt_finish(id self, SEL _cmd, id settings, int err) {
    qcam_set_video_recording_active(false);
    atomic_store(&gLockedRecTier, -1);
    reset_av_sync_state();
    qcam_klog("MOVIE_FINISH err=%d", err);
    qcam_schedule_video_finish();
    if (gOrigQtFinish) ((void (*)(id, SEL, id, int))gOrigQtFinish)(self, _cmd, settings, err);
}

/* ---------- Audio Start/Stop + Silence Fallback ---------- */

typedef struct {
    id outputObj;
    uint32_t gen;
    AudioStreamBasicDescription asbd;
} AudioSilenceCtx;

static void *audio_silence_thread(void *arg) {
    AudioSilenceCtx *ctx = (AudioSilenceCtx *)arg;
    const double rate = ctx->asbd.mSampleRate > 0 ? ctx->asbd.mSampleRate : 48000.0;
    const uint32_t channels = ctx->asbd.mChannelsPerFrame > 0 ? ctx->asbd.mChannelsPerFrame : 1u;
    const uint32_t framesPerBuf = 1024u;
    const uint32_t bpf = ctx->asbd.mBytesPerFrame > 0 ? ctx->asbd.mBytesPerFrame : (channels * 2u);
    const size_t bytesPerBuf = (size_t)framesPerBuf * bpf;

    AudioStreamBasicDescription desc = ctx->asbd;
    if (desc.mSampleRate <= 0) {
        desc.mSampleRate = 48000.0;
        desc.mFormatID = kAudioFormatLinearPCM;
        desc.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
        desc.mBitsPerChannel = 16;
        desc.mChannelsPerFrame = channels;
        desc.mFramesPerPacket = 1;
        desc.mBytesPerFrame = bpf;
        desc.mBytesPerPacket = bpf;
    }

    CMAudioFormatDescriptionRef fmt = NULL;
    (void)CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &desc, 0, NULL, 0, NULL, NULL, &fmt);
    CMTime pts = CMClockGetTime(CMClockGetHostTimeClock());

    while (atomic_load(&gAudioGen) == ctx->gen && fmt) {
        void *pcm = calloc(1, bytesPerBuf);
        if (!pcm) break;
        CMBlockBufferRef bb = NULL;
        if (CMBlockBufferCreateWithMemoryBlock(
                kCFAllocatorDefault, pcm, bytesPerBuf, kCFAllocatorMalloc, NULL, 0, bytesPerBuf, 0, &bb) != noErr || !bb) {
            free(pcm);
            if (bb) CFRelease(bb);
            break;
        }
        CMSampleBufferRef sb = NULL;
        if (CMAudioSampleBufferCreateWithPacketDescriptions(
                kCFAllocatorDefault, bb, true, NULL, NULL, fmt,
                (CMItemCount)framesPerBuf, pts, NULL, &sb) == noErr && sb) {
            ((void (*)(id, SEL, id))objc_msgSend)(ctx->outputObj, sel_registerName("emitSampleBuffer:"), (id)sb);
            CFRelease(sb);
        }
        CFRelease(bb);
        pts = CMTimeAdd(pts, CMTimeMake((int64_t)framesPerBuf, (int32_t)rate));
        usleep((useconds_t)((1000000.0 * framesPerBuf) / rate));
    }

    if (fmt) CFRelease(fmt);
    SEL endSel = sel_registerName("markEndOfLiveOutput");
    if (ctx->outputObj && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(ctx->outputObj, sel_registerName("respondsToSelector:"), endSel)) {
        ((void (*)(id, SEL))objc_msgSend)(ctx->outputObj, endSel);
    }
    if (ctx->outputObj) ((void (*)(id, SEL))objc_msgSend)(ctx->outputObj, sel_registerName("release"));
    free(ctx);
    return NULL;
}

static BOOL hooked_audio_start(id self, SEL _cmd, id *errPtr) {
    BOOL ok = gOrigAudioStart ? ((BOOL (*)(id, SEL, id *))gOrigAudioStart)(self, _cmd, errPtr) : YES;
    if (ok) {
        atomic_store(&gAudioBypassActive, false);
        return YES;
    }
    if (errPtr) *errPtr = nil;
    qcam_klog("AUDIO_BYPASS_SILENCE");
    SEL outSel = sel_registerName("output");
    id out = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), outSel)
        ? ((id (*)(id, SEL))objc_msgSend)(self, outSel) : nil;
    if (!out) return YES;

    AudioSilenceCtx *ctx = (AudioSilenceCtx *)calloc(1, sizeof(AudioSilenceCtx));
    if (!ctx) return YES;
    ctx->outputObj = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("retain"));
    ctx->gen = atomic_fetch_add(&gAudioGen, 1u) + 1u;

    SEL fmtSel = sel_registerName("format");
    id fmt = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, sel_registerName("respondsToSelector:"), fmtSel)
        ? ((id (*)(id, SEL))objc_msgSend)(out, fmtSel) : nil;
    SEL asbdSel = sel_registerName("audioStreamBasicDescription");
    if (fmt && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(fmt, sel_registerName("respondsToSelector:"), asbdSel)) {
        const AudioStreamBasicDescription *p =
            ((const AudioStreamBasicDescription *(*)(id, SEL))objc_msgSend)(fmt, asbdSel);
        if (p) ctx->asbd = *p;
    }

    pthread_mutex_lock(&gAudioThreadLock);
    atomic_store(&gAudioBypassActive, true);
    if (pthread_create(&gAudioThread, NULL, audio_silence_thread, ctx) == 0) {
        gAudioThreadJoinable = true;
    } else {
        atomic_store(&gAudioBypassActive, false);
        ((void (*)(id, SEL))objc_msgSend)(ctx->outputObj, sel_registerName("release"));
        free(ctx);
    }
    pthread_mutex_unlock(&gAudioThreadLock);
    return YES;
}

static BOOL hooked_audio_stop(id self, SEL _cmd, id *errPtr) {
    atomic_fetch_add(&gAudioGen, 1u);
    pthread_mutex_lock(&gAudioThreadLock);
    if (gAudioThreadJoinable) {
        pthread_t th = gAudioThread;
        gAudioThread = NULL;
        gAudioThreadJoinable = false;
        pthread_mutex_unlock(&gAudioThreadLock);
        pthread_join(th, NULL);
    } else {
        pthread_mutex_unlock(&gAudioThreadLock);
    }
    if (atomic_exchange(&gAudioBypassActive, false)) {
        if (errPtr) *errPtr = nil;
        return YES;
    }
    return gOrigAudioStop ? ((BOOL (*)(id, SEL, id *))gOrigAudioStop)(self, _cmd, errPtr) : YES;
}

static const QCamHookDescriptor kVideoHooks[] = {
    {"movie_vid_settings", "FigCaptureMovieFileRecordingSettings", "videoSettings", false, 18u, 99u, false, (IMP)&hooked_movie_vid_settings, &gOrigMovieVidSettings},
    {"fcoord_render", "BWFileCoordinatorNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_fcoord_render, &gOrigFcoordRender},
    {"vcomp_set_cfg", "BWVideoCompressorNode", "setCompressionSettings:", false, 18u, 99u, true, (IMP)&hooked_vcomp_set_cfg, &gOrigVcompSetCfg},
    {"vcomp_render", "BWVideoCompressorNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_vcomp_render, &gOrigVcompRender},
    {"qt_render", "BWQuickTimeMovieFileSinkNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_qt_render, &gOrigQtRender},
    {"qt_finish", "BWQuickTimeMovieFileSinkNode", "_preprocessingForEndingRecordingWithSettings:error:", false, 18u, 99u, true, (IMP)&hooked_qt_finish, &gOrigQtFinish},
    {"audio_start", "BWAudioSourceNode", "start:", false, 18u, 99u, true, (IMP)&hooked_audio_start, &gOrigAudioStart},
    {"audio_stop", "BWAudioSourceNode", "stop:", false, 18u, 99u, true, (IMP)&hooked_audio_stop, &gOrigAudioStop},
};

const QCamHookDescriptor *qcam_video_hook_descriptors(size_t *outCount) {
    if (outCount) *outCount = sizeof(kVideoHooks) / sizeof(kVideoHooks[0]);
    return kVideoHooks;
}
