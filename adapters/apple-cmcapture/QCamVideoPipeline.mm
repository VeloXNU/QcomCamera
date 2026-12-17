/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real-time H.264 (avc1) video compressor + BWFileCoordinatorNode PTS restamp/fallback + BWAudioSourceNode silence. */

#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudioTypes.h>
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <math.h>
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
#include <atomic>

#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"

namespace {

static IMP gOrigMovieVidSettings = nullptr;
static IMP gOrigFcoordRender = nullptr;
static IMP gOrigVcompSetCfg = nullptr;
static IMP gOrigVcompRender = nullptr;
static IMP gOrigQtRender = nullptr;
static IMP gOrigQtFinish = nullptr;
static IMP gOrigAudioStart = nullptr;
static IMP gOrigAudioStop = nullptr;

static std::atomic<uint32_t> gAudioGen{0};
static std::atomic<bool> gAudioBypassActive{false};
static pthread_mutex_t gAudioThreadLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t gAudioThread = nullptr;
static bool gAudioThreadJoinable = false;

static pthread_mutex_t gMoviePathLock = PTHREAD_MUTEX_INITIALIZER;
static char gLastMoviePath[256] = {0};

static pthread_mutex_t gVtLock = PTHREAD_MUTEX_INITIALIZER;
static VTCompressionSessionRef gVtSess = nullptr;
static uint32_t gVtW = 0;
static uint32_t gVtH = 0;
static id gVtOutNode = nil;
static std::atomic<bool> gForceNextKeyframe{true};
static std::atomic<uint64_t> gVtOutFrames{0};
static std::atomic<uint64_t> gDirectOutFrames{0};
static std::atomic<int> gVtTier{3};
static std::atomic<uint32_t> gVtSessionGen{0};
static std::atomic<uint32_t> gVtFailedGen{0};
static std::atomic<bool> gVtTierProven{false};
static std::atomic<bool> gVtTier3Logged{false};
static double gLastVtEncodeHost = 0.0;
static CMTime gLastDirectPts = kCMTimeInvalid;

static std::atomic<uint64_t> gQtVidFrames{0};
static std::atomic<uint64_t> gQtVidBytes{0};
static double gQtFirstHost = 0.0;
static double gQtLastHost = 0.0;
static std::atomic<bool> gFinishPending{false};

static std::atomic<int> gSwH264Enc{0};
static std::atomic<int> gSwH264Dec{0};
static std::atomic<int> gSwHevcEnc{0};
static std::atomic<int> gSwHevcDec{0};
static std::atomic<bool> gSwRegLogged{false};

static void register_sw_video_codecs(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, []() {
        typedef void (*RegFn)(void);
        void *h264 = dlopen("/System/Library/VideoCodecs/H264SW.videocodec", RTLD_LAZY | RTLD_LOCAL);
        RegFn avcEnc = h264 ? reinterpret_cast<RegFn>(dlsym(h264, "VCPAVCRegisterEncoder")) : nullptr;
        RegFn avcDec = h264 ? reinterpret_cast<RegFn>(dlsym(h264, "VCPAVCRegisterDecoder")) : nullptr;
        if (avcEnc) {
            avcEnc();
            gSwH264Enc.store(1);
        }
        if (avcDec) {
            avcDec();
            gSwH264Dec.store(1);
        }

        void *hevc = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_LAZY | RTLD_LOCAL);
        RegFn hevcEnc = hevc ? reinterpret_cast<RegFn>(dlsym(hevc, "VCPHEVCRegisterEncoder")) : nullptr;
        RegFn hevcDec = hevc ? reinterpret_cast<RegFn>(dlsym(hevc, "VCPHEVCRegisterDecoder")) : nullptr;
        if (hevcEnc) {
            hevcEnc();
            gSwHevcEnc.store(1);
        }
        if (hevcDec) {
            hevcDec();
            gSwHevcDec.store(1);
        }
    });
}

static NSDictionary *normalize_video_settings(NSDictionary *orig) {
    if (![orig isKindOfClass:[NSDictionary class]]) return orig;
    NSMutableDictionary *m = [orig mutableCopy];
    bool touched = false;
    id codec = [m objectForKey:@"AVVideoCodecKey"];
    if ([codec isKindOfClass:[NSString class]] &&
        ([(NSString *)codec isEqualToString:@"hvc1"] ||
         [(NSString *)codec isEqualToString:@"hevc"] ||
         [(NSString *)codec isEqualToString:@"avc1"] ||
         [(NSString *)codec isEqualToString:@"jpeg"])) {
        [m setObject:@"jpeg" forKey:@"AVVideoCodecKey"];
        touched = true;
    }
    id codecNum = [m objectForKey:@"CodecType"];
    if ([codecNum isKindOfClass:[NSNumber class]]) {
        uint32_t ct = [(NSNumber *)codecNum unsignedIntValue];
        if (ct == 'hvc1' || ct == 'avc1' || ct == 'jpeg') {
            [m setObject:@(static_cast<uint32_t>(kCMVideoCodecType_JPEG)) forKey:@"CodecType"];
            touched = true;
        }
    }
    if (touched) {
        [m setObject:@{ @"Quality" : @(0.70) } forKey:@"AVVideoCompressionPropertiesKey"];
    }
    return [m autorelease];
}

static id hooked_movie_vid_settings(id self, SEL _cmd) {
    if ([self respondsToSelector:sel_registerName("outputURL")]) {
        NSURL *u = reinterpret_cast<NSURL *(*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputURL"));
        if ([u isKindOfClass:[NSURL class]] && [u path]) {
            const char *url = [[u path] UTF8String];
            if (url && url[0]) {
                pthread_mutex_lock(&gMoviePathLock);
                bool changed = (strcmp(url, gLastMoviePath) != 0);
                if (changed) {
                    snprintf(gLastMoviePath, sizeof(gLastMoviePath), "%s", url);
                }
                pthread_mutex_unlock(&gMoviePathLock);
                if (changed) {
                    qcam_log("MOVIE_OUT_URL path=%s", url);
                }
            }
        }
    }
    id ret = gOrigMovieVidSettings
        ? reinterpret_cast<id (*)(id, SEL)>(gOrigMovieVidSettings)(self, _cmd)
        : nil;
    return [ret isKindOfClass:[NSDictionary class]] ? normalize_video_settings((NSDictionary *)ret) : ret;
}

static pthread_mutex_t gAudPtsLock = PTHREAD_MUTEX_INITIALIZER;
static bool gAudPtsOffValid = false;
static CMTime gAudPtsOff = kCMTimeZero;

static void hooked_fcoord_render(id self, SEL _cmd, id sbuf, id input) {
    static std::atomic<uint64_t> fcoordCnt{0};
    uint64_t n = fcoordCnt.fetch_add(1) + 1u;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CMSampleBufferRef restamped = nullptr;

    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        uint32_t mt = fd ? static_cast<uint32_t>(CMFormatDescriptionGetMediaType(fd)) : 0u;
        CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
        CMTime hostNow = CMClockGetTime(CMClockGetHostTimeClock());
        double ptsS = CMTIME_IS_NUMERIC(pts) ? CMTimeGetSeconds(pts) : -1.0;
        double hostS = CMTimeGetSeconds(hostNow);
        if (mt == kCMMediaType_Audio && CMTIME_IS_NUMERIC(pts)) {
            CMTime newPts = pts;
            pthread_mutex_lock(&gAudPtsLock);
            if (!gAudPtsOffValid) {
                gAudPtsOff = CMTimeSubtract(hostNow, pts);
                gAudPtsOffValid = true;
                qcam_log("FCOORD_AUD_SYNC orig=%.2f host=%.2f off=%.2f",
                         ptsS, hostS, CMTimeGetSeconds(gAudPtsOff));
                newPts = hostNow;
            } else {
                newPts = CMTimeAdd(pts, gAudPtsOff);
                if (fabs(CMTimeGetSeconds(newPts) - hostS) > 0.5) {
                    gAudPtsOff = CMTimeSubtract(hostNow, pts);
                    newPts = hostNow;
                    qcam_log("FCOORD_AUD_RESYNC orig=%.2f host=%.2f off=%.2f",
                             ptsS, hostS, CMTimeGetSeconds(gAudPtsOff));
                }
            }
            pthread_mutex_unlock(&gAudPtsLock);
            if (fabs(ptsS - hostS) > 0.1) {
                CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                if (CMSampleBufferGetSampleTimingInfo(sb, 0, &ti) == noErr) {
                    ti.presentationTimeStamp = newPts;
                    if (CMTIME_IS_NUMERIC(ti.decodeTimeStamp)) ti.decodeTimeStamp = newPts;
                    if (CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sb, 1, &ti, &restamped) == noErr && restamped) {
                        ptsS = CMTimeGetSeconds(newPts);
                    }
                }
            }
        } else if (mt == kCMMediaType_Video && pb) {
            if (ptsS < 0.0 || fabs(ptsS - hostS) > 0.5) {
                CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                if (CMSampleBufferGetSampleTimingInfo(sb, 0, &ti) == noErr) {
                    ti.presentationTimeStamp = hostNow;
                    if (CMTIME_IS_NUMERIC(ti.decodeTimeStamp)) ti.decodeTimeStamp = hostNow;
                    if (CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sb, 1, &ti, &restamped) == noErr && restamped) {
                        ptsS = hostS;
                    }
                }
            }
        }
        if (n <= 6 || (n % 120) == 0) {
            qcam_log("FCOORD_IN n=%llu mt=0x%08x pb=%d pts=%.2f rec=%d",
                     static_cast<unsigned long long>(n), mt, pb ? 1 : 0, ptsS,
                     qcam_is_video_recording_active() ? 1 : 0);
        }
    }

    (void)qcam_consume_fcoord_emitted_video();
    if (gOrigFcoordRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigFcoordRender)(
            self, _cmd, restamped ? (__bridge id)restamped : sbuf, input);
    }
    (void)qcam_consume_fcoord_emitted_video();
    if (restamped) CFRelease(restamped);
}

static void hooked_vcomp_set_cfg(id self, SEL _cmd, id settings) {
    id patched = [settings isKindOfClass:[NSDictionary class]]
        ? normalize_video_settings((NSDictionary *)settings)
        : settings;
    if ([patched isKindOfClass:[NSDictionary class]]) {
        static std::atomic<int> cfgLog{0};
        if (cfgLog.fetch_add(1) < 4) {
            qcam_log("VCOMP_CFG keys=%s",
                     [[[(NSDictionary *)patched allKeys] componentsJoinedByString:@","] UTF8String]);
        }
    }
    if (gOrigVcompSetCfg) {
        reinterpret_cast<void (*)(id, SEL, id)>(gOrigVcompSetCfg)(self, _cmd, patched);
    }
}

static void vcomp_vt_output_cb(void *refCon, void *frameRefCon, OSStatus status,
                                VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
    (void)infoFlags;
    if (status != noErr || !sampleBuffer || !CMSampleBufferDataIsReady(sampleBuffer)) {
        uint32_t gen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(frameRefCon));
        static std::atomic<int> errCnt{0};
        if (errCnt.fetch_add(1) < 12) {
            qcam_log("VCOMP_SW_ERR tier=%d gen=%u st=%d sb=%d",
                     gVtTier.load(), gen, static_cast<int>(status), sampleBuffer ? 1 : 0);
        }
        if (!gVtTierProven.load() && gen == gVtSessionGen.load() && gen != 0) {
            gVtFailedGen.store(gen);
        }
        return;
    }
    gVtTierProven.store(true);
    id outObj = (__bridge id)refCon;
    if (!outObj) return;
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sampleBuffer);
    size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
    uint64_t n = gVtOutFrames.fetch_add(1) + 1u;
    if (n == 1 || (n % 30) == 0) {
        qcam_log("VCOMP_SW_OUT tier=%d n=%llu bytes=%zu",
                 gVtTier.load(), static_cast<unsigned long long>(n), len);
    }
    reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
        outObj, sel_registerName("emitSampleBuffer:"), (__bridge id)sampleBuffer);
}

static void log_vt_encoder_list(void) {
    typedef OSStatus (*VTCopyFn)(CFDictionaryRef, CFArrayRef *);
    VTCopyFn copyFn = reinterpret_cast<VTCopyFn>(dlsym(RTLD_DEFAULT, "VTCopyVideoEncoderList"));
    if (!copyFn) {
        qcam_log("VT_ENCLIST missing");
        return;
    }
    CFArrayRef list = nullptr;
    NSDictionary *opts = @{
        @"RevealHiddenEncoders" : @YES,
        @"RevealHardwareAcceleratedEncoders" : @YES,
    };
    OSStatus rc = copyFn((__bridge CFDictionaryRef)opts, &list);
    if (rc != noErr || !list) {
        qcam_log("VT_ENCLIST rc=%d", static_cast<int>(rc));
        return;
    }
    CFIndex n = CFArrayGetCount(list);
    CFIndex shown = n < 12 ? n : 12;
    qcam_log("VT_ENCLIST count=%ld shown=%ld", static_cast<long>(n), static_cast<long>(shown));
    for (CFIndex i = 0; i < shown; ++i) {
        id item = (__bridge id)CFArrayGetValueAtIndex(list, i);
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *d = (NSDictionary *)item;
        NSString *eid = [d objectForKey:@"EncoderID"];
        NSNumber *ct = [d objectForKey:@"CodecType"];
        NSNumber *hw = [d objectForKey:@"IsHardwareAccelerated"];
        NSNumber *hid = [d objectForKey:@"IsHidden"];
        qcam_log("VT_ENC[%ld] codec=0x%08x hw=%d hid=%d id=%s",
                 static_cast<long>(i),
                 [ct isKindOfClass:[NSNumber class]] ? [ct unsignedIntValue] : 0u,
                 [hw isKindOfClass:[NSNumber class]] ? ([hw boolValue] ? 1 : 0) : -1,
                 [hid isKindOfClass:[NSNumber class]] ? ([hid boolValue] ? 1 : 0) : -1,
                 [eid isKindOfClass:[NSString class]] ? [eid UTF8String] : "-");
    }
    CFRelease(list);
}

static inline uint8_t vcomp_clamp_u8(int32_t v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void vcomp_free_data_cb(void *info, const void *data, size_t size) {
    (void)info;
    (void)size;
    free(const_cast<void *>(data));
}

static CMSampleBufferRef encode_nv12_to_jpeg_sbuf(CVPixelBufferRef pb, CMTime pts) {
    if (!pb) return nullptr;
    uint32_t srcW = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
    uint32_t srcH = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
    if (srcW == 0 || srcH == 0) return nullptr;
    uint32_t pf = static_cast<uint32_t>(CVPixelBufferGetPixelFormatType(pb));

    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        return nullptr;
    }

    size_t rowBytes = static_cast<size_t>(srcW) * 4u;
    size_t bufBytes = rowBytes * static_cast<size_t>(srcH);
    uint8_t *pxBuf = static_cast<uint8_t *>(malloc(bufBytes));
    CGBitmapInfo bmpInfo = 0;

    if (pxBuf) {
        if (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            pf == '420v' || pf == '420f') {
            const uint8_t *yPlane = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            const uint8_t *uvPlane = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            if (yPlane && uvPlane) {
                const bool videoRange = (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || pf == '420v');
                for (uint32_t y = 0; y < srcH; ++y) {
                    const uint8_t *yr = yPlane + static_cast<size_t>(y) * yStride;
                    const uint8_t *uvr = uvPlane + static_cast<size_t>(y >> 1) * uvStride;
                    uint8_t *dr = pxBuf + static_cast<size_t>(y) * rowBytes;
                    uint32_t x = 0;
                    for (; x + 1u < srcW; x += 2u) {
                        int32_t U = static_cast<int32_t>(uvr[x + 0]) - 128;
                        int32_t V = static_cast<int32_t>(uvr[x + 1]) - 128;
                        int32_t rCh = (359 * V + 128) >> 8;
                        int32_t gCh = (88 * U + 183 * V + 128) >> 8;
                        int32_t bCh = (454 * U + 128) >> 8;
                        int32_t y0 = static_cast<int32_t>(yr[x + 0]);
                        int32_t y1 = static_cast<int32_t>(yr[x + 1]);
                        if (videoRange) {
                            y0 = ((y0 - 16) * 298 + 128) >> 8;
                            y1 = ((y1 - 16) * 298 + 128) >> 8;
                        }
                        dr[x * 4u + 0] = vcomp_clamp_u8(y0 + rCh);
                        dr[x * 4u + 1] = vcomp_clamp_u8(y0 - gCh);
                        dr[x * 4u + 2] = vcomp_clamp_u8(y0 + bCh);
                        dr[x * 4u + 3] = 255u;
                        dr[(x + 1u) * 4u + 0] = vcomp_clamp_u8(y1 + rCh);
                        dr[(x + 1u) * 4u + 1] = vcomp_clamp_u8(y1 - gCh);
                        dr[(x + 1u) * 4u + 2] = vcomp_clamp_u8(y1 + bCh);
                        dr[(x + 1u) * 4u + 3] = 255u;
                    }
                    if (x < srcW) {
                        size_t uvi = static_cast<size_t>(x & ~1u);
                        int32_t U = static_cast<int32_t>(uvr[uvi + 0]) - 128;
                        int32_t V = static_cast<int32_t>(uvr[uvi + 1]) - 128;
                        int32_t cY = static_cast<int32_t>(yr[x]);
                        if (videoRange) cY = ((cY - 16) * 298 + 128) >> 8;
                        dr[x * 4u + 0] = vcomp_clamp_u8(cY + ((359 * V + 128) >> 8));
                        dr[x * 4u + 1] = vcomp_clamp_u8(cY - ((88 * U + 183 * V + 128) >> 8));
                        dr[x * 4u + 2] = vcomp_clamp_u8(cY + ((454 * U + 128) >> 8));
                        dr[x * 4u + 3] = 255u;
                    }
                }
                bmpInfo = static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast) | kCGBitmapByteOrder32Big;
            }
        } else if (pf == kCVPixelFormatType_32BGRA || pf == 'BGRA') {
            const uint8_t *base = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(pb));
            size_t stride = CVPixelBufferGetBytesPerRow(pb);
            if (base && stride >= rowBytes) {
                for (uint32_t y = 0; y < srcH; ++y) {
                    memcpy(pxBuf + static_cast<size_t>(y) * rowBytes,
                           base + static_cast<size_t>(y) * stride,
                           rowBytes);
                }
                bmpInfo = static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst) | kCGBitmapByteOrder32Little;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

    if (!pxBuf || bmpInfo == 0) {
        free(pxBuf);
        return nullptr;
    }

    CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, pxBuf, bufBytes, vcomp_free_data_cb);
    if (!prov) {
        free(pxBuf);
        return nullptr;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGImageRef cgImg = cs
        ? CGImageCreate(srcW, srcH, 8, 32, rowBytes, cs, bmpInfo, prov, nullptr, false, kCGRenderingIntentDefault)
        : nullptr;
    if (cs) CGColorSpaceRelease(cs);
    CGDataProviderRelease(prov);
    if (!cgImg) return nullptr;

    NSMutableData *jpgData = [NSMutableData dataWithCapacity:static_cast<size_t>(srcW) * srcH / 4u];
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(
        (__bridge CFMutableDataRef)jpgData, CFSTR("public.jpeg"), 1, nullptr);
    bool encoded = false;
    if (dest) {
        NSDictionary *props = @{
            (__bridge NSString *)kCGImageDestinationLossyCompressionQuality : @(0.70),
        };
        CGImageDestinationAddImage(dest, cgImg, (__bridge CFDictionaryRef)props);
        encoded = CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    CGImageRelease(cgImg);

    size_t jpgLen = encoded ? [jpgData length] : 0u;
    if (jpgLen == 0u) return nullptr;

    void *mem = malloc(jpgLen);
    if (!mem) return nullptr;
    memcpy(mem, [jpgData bytes], jpgLen);

    CMBlockBufferRef bb = nullptr;
    OSStatus rc = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, mem, jpgLen, kCFAllocatorMalloc, nullptr, 0, jpgLen, 0, &bb);
    if (rc != noErr || !bb) {
        free(mem);
        if (bb) CFRelease(bb);
        return nullptr;
    }

    CMVideoFormatDescriptionRef vfd = nullptr;
    NSDictionary *vfdExt = @{
        (__bridge NSString *)kCMFormatDescriptionExtension_FormatName : @"Photo - JPEG",
        (__bridge NSString *)kCMFormatDescriptionExtension_Depth : @(24),
    };
    rc = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, kCMVideoCodecType_JPEG,
        static_cast<int32_t>(srcW), static_cast<int32_t>(srcH),
        (__bridge CFDictionaryRef)vfdExt, &vfd);
    if (rc != noErr || !vfd) {
        CFRelease(bb);
        if (vfd) CFRelease(vfd);
        return nullptr;
    }

    CMSampleTimingInfo ti = {};
    ti.duration = CMTimeMake(1, 30);
    ti.presentationTimeStamp = pts;
    ti.decodeTimeStamp = kCMTimeInvalid;

    size_t sampleSize = jpgLen;
    CMSampleBufferRef sb = nullptr;
    rc = CMSampleBufferCreateReady(
        kCFAllocatorDefault, bb, vfd, 1, 1, &ti, 1, &sampleSize, &sb);
    CFRelease(bb);
    CFRelease(vfd);
    if (rc != noErr || !sb) {
        if (sb) CFRelease(sb);
        return nullptr;
    }

    CFArrayRef attArr = CMSampleBufferGetSampleAttachmentsArray(sb, true);
    if (attArr && CFArrayGetCount(attArr) > 0) {
        CFMutableDictionaryRef att = const_cast<CFMutableDictionaryRef>(
            static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attArr, 0)));
        if (att) {
            CFDictionarySetValue(att, kCMSampleAttachmentKey_DependsOnOthers, kCFBooleanFalse);
            CFDictionarySetValue(att, kCMSampleAttachmentKey_NotSync, kCFBooleanFalse);
        }
    }
    return sb;
}

static void tier_codec_spec(int tier, uint32_t *codecOut, NSDictionary **specOut) {
    if (tier == 0) {
        *codecOut = kCMVideoCodecType_H264;
        *specOut = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID : @"com.apple.videotoolbox.videoencoder.h264.rtvc",
        };
    } else if (tier == 1) {
        *codecOut = kCMVideoCodecType_HEVC;
        *specOut = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID : @"com.apple.videotoolbox.videoencoder.hevc.rtvc",
        };
    } else {
        *codecOut = kCMVideoCodecType_JPEG;
        *specOut = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID : @"anon-1",
        };
    }
}

static OSStatus create_and_prepare_vt_session(uint32_t w, uint32_t h, uint32_t codecType,
                                             NSDictionary *encSpec, id outNode,
                                             VTCompressionSessionRef *sessOut, OSStatus *prepOut) {
    VTCompressionSessionRef s = nullptr;
    OSStatus rc = VTCompressionSessionCreate(
        kCFAllocatorDefault, static_cast<int32_t>(w), static_cast<int32_t>(h),
        codecType, (__bridge CFDictionaryRef)encSpec, nullptr, nullptr,
        vcomp_vt_output_cb, (__bridge void *)outNode, &s);
    OSStatus prepRc = -1;
    if (rc == noErr && s) {
        (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        if (codecType == kCMVideoCodecType_JPEG) {
            float q = 0.75f;
            CFNumberRef nQ = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &q);
            if (nQ) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_Quality, nQ); CFRelease(nQ); }
        } else {
            int32_t br = 6000000;
            CFNumberRef nBr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
            if (nBr) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, nBr); CFRelease(nBr); }
            (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
            int32_t kfi = 30;
            int32_t fps = 30;
            CFNumberRef nKfi = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &kfi);
            CFNumberRef nFps = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
            if (nKfi) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, nKfi); CFRelease(nKfi); }
            if (nFps) { (void)VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, nFps); CFRelease(nFps); }
        }
        prepRc = VTCompressionSessionPrepareToEncodeFrames(s);
        if (prepRc != noErr) {
            VTCompressionSessionInvalidate(s);
            CFRelease(s);
            s = nullptr;
        }
    } else if (s) {
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
        s = nullptr;
    }
    *sessOut = s;
    *prepOut = prepRc;
    return rc;
}

static void ensure_vt_session_locked(uint32_t w, uint32_t h, id outObj) {
    if (w == 0 || h == 0 || !outObj) return;
    register_sw_video_codecs();
    if (!gSwRegLogged.exchange(true)) {
        qcam_log("VCP_SW_REG h264=%d/%d hevc=%d/%d",
                 gSwH264Enc.load(), gSwH264Dec.load(),
                 gSwHevcEnc.load(), gSwHevcDec.load());
        log_vt_encoder_list();
    }
    if (gVtSess && gVtFailedGen.load() == gVtSessionGen.load() && gVtSessionGen.load() != 0) {
        VTCompressionSessionRef failed = gVtSess;
        gVtSess = nullptr;
        gVtW = 0;
        gVtH = 0;
        VTCompressionSessionInvalidate(failed);
        CFRelease(failed);
        int nextTier = gVtTier.load() + 1;
        if (nextTier > 3) nextTier = 3;
        gVtTier.store(nextTier);
        gVtFailedGen.store(0);
        qcam_log("VCOMP_SW_FAILOVER nextTier=%d", nextTier);
    }
    if (gVtSess && (gVtW != w || gVtH != h || gVtOutNode != outObj)) {
        VTCompressionSessionRef old = gVtSess;
        gVtSess = nullptr;
        gVtW = 0;
        gVtH = 0;
        VTCompressionSessionCompleteFrames(old, kCMTimeInvalid);
        VTCompressionSessionInvalidate(old);
        CFRelease(old);
    }
    if (!gVtSess) {
        if (gVtOutNode != outObj) {
            [gVtOutNode release];
            gVtOutNode = [outObj retain];
        }
        while (gVtTier.load() < 3 && !gVtSess) {
            int tier = gVtTier.load();
            uint32_t codec = 0;
            NSDictionary *encSpec = nil;
            tier_codec_spec(tier, &codec, &encSpec);
            OSStatus prepRc = -1;
            OSStatus rc = create_and_prepare_vt_session(
                w, h, codec, encSpec, gVtOutNode, &gVtSess, &prepRc);
            if (rc == noErr && prepRc == noErr && gVtSess) {
                uint32_t gen = gVtSessionGen.fetch_add(1) + 1u;
                gVtFailedGen.store(0);
                gVtW = w;
                gVtH = h;
                gForceNextKeyframe.store(true);
                qcam_log("VCOMP_SW_INIT tier=%d gen=%u rc=0 prep=0 codec=0x%08x %ux%u",
                         tier, gen, codec, w, h);
                break;
            }
            qcam_log("VCOMP_SW_TRY_FAIL tier=%d rc=%d prep=%d",
                     tier, static_cast<int>(rc), static_cast<int>(prepRc));
            gVtTier.store(tier + 1);
        }
        if (!gVtSess && gVtTier.load() >= 3 && !gVtTier3Logged.exchange(true)) {
            gVtW = w;
            gVtH = h;
            qcam_log("VCOMP_SW_INIT tier=3 codec=0x6a706567 direct-imageio %ux%u", w, h);
        }
    }
}

static void flush_vt_session(void) {
    pthread_mutex_lock(&gVtLock);
    VTCompressionSessionRef s = gVtSess
        ? const_cast<VTCompressionSessionRef>(static_cast<const OpaqueVTCompressionSession *>(CFRetain(gVtSess)))
        : nullptr;
    pthread_mutex_unlock(&gVtLock);
    if (s) {
        (void)VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
        CFRelease(s);
    }
}

static void hooked_vcomp_render(id self, SEL _cmd, id sbuf, id input) {
    static std::atomic<uint64_t> cnt{0};
    uint64_t n = cnt.fetch_add(1) + 1u;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : nullptr;
    if (n <= 5 || (n % 30) == 0) {
        CMFormatDescriptionRef fd = sb ? CMSampleBufferGetFormatDescription(sb) : nullptr;
        uint32_t mt = fd ? static_cast<uint32_t>(CMFormatDescriptionGetMediaType(fd)) : 0u;
        uint32_t sub = fd ? static_cast<uint32_t>(CMFormatDescriptionGetMediaSubType(fd)) : 0u;
        qcam_log("VCOMP_IN n=%llu mt=0x%08x sub=0x%08x pb=%ux%u",
                 static_cast<unsigned long long>(n), mt, sub,
                 pb ? static_cast<unsigned>(CVPixelBufferGetWidth(pb)) : 0u,
                 pb ? static_cast<unsigned>(CVPixelBufferGetHeight(pb)) : 0u);
    }
    if (!pb) {
        flush_vt_session();
        pthread_mutex_lock(&gVtLock);
        gLastVtEncodeHost = 0.0;
        gLastDirectPts = kCMTimeInvalid;
        pthread_mutex_unlock(&gVtLock);
        gForceNextKeyframe.store(true);
        if (gOrigVcompRender) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigVcompRender)(self, _cmd, sbuf, input);
        }
        return;
    }
    if (!qcam_is_video_recording_active()) {
        return;
    }

    double nowHost = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
    id out = [self respondsToSelector:sel_registerName("output")]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
        : nil;
    if (!out && [self respondsToSelector:sel_registerName("outputs")]) {
        id outs = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("outputs"));
        if ([outs isKindOfClass:[NSArray class]] && [(NSArray *)outs count] > 0) {
            out = [(NSArray *)outs objectAtIndex:0];
        }
    }

    VTCompressionSessionRef sess = nullptr;
    uint32_t sessGen = 0;
    int activeTier = 0;
    bool paceSkip = false;
    CMTime encPts = kCMTimeInvalid;
    double minInterval = (gVtTier.load() >= 3) ? 0.032 : 0.020;
    pthread_mutex_lock(&gVtLock);
    if (gLastVtEncodeHost > 0.0 && (nowHost - gLastVtEncodeHost) < minInterval) {
        paceSkip = true;
    } else {
        gLastVtEncodeHost = nowHost;
        @autoreleasepool {
            ensure_vt_session_locked(
                static_cast<uint32_t>(CVPixelBufferGetWidth(pb)),
                static_cast<uint32_t>(CVPixelBufferGetHeight(pb)),
                out);
        }
        activeTier = gVtTier.load();
        sessGen = gVtSessionGen.load();
        if (gVtSess) {
            sess = const_cast<VTCompressionSessionRef>(
                static_cast<const OpaqueVTCompressionSession *>(CFRetain(gVtSess)));
        }
        if (!sess && activeTier >= 3) {
            encPts = CMSampleBufferGetPresentationTimeStamp(sb);
            if (!CMTIME_IS_NUMERIC(encPts)) {
                encPts = CMClockGetTime(CMClockGetHostTimeClock());
            }
            if (CMTIME_IS_NUMERIC(gLastDirectPts) && CMTimeCompare(encPts, gLastDirectPts) <= 0) {
                encPts = CMTimeAdd(gLastDirectPts, CMTimeMake(1, 30));
            }
            gLastDirectPts = encPts;
        }
    }
    pthread_mutex_unlock(&gVtLock);

    if (paceSkip) {
        return;
    }
    if (sess) {
        @autoreleasepool {
            CMTime pts = CMSampleBufferGetPresentationTimeStamp(sb);
            if (!CMTIME_IS_NUMERIC(pts)) {
                pts = CMClockGetTime(CMClockGetHostTimeClock());
            }
            NSDictionary *fProps = gForceNextKeyframe.exchange(false)
                ? @{ (__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame : @YES }
                : nil;
            (void)VTCompressionSessionEncodeFrame(
                sess, pb, pts, kCMTimeInvalid, (__bridge CFDictionaryRef)fProps,
                reinterpret_cast<void *>(static_cast<uintptr_t>(sessGen)), nullptr);
        }
        CFRelease(sess);
        return;
    }
    if (activeTier >= 3 && out) {
        @autoreleasepool {
            CMSampleBufferRef jpgSb = encode_nv12_to_jpeg_sbuf(pb, encPts);
            if (jpgSb) {
                CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(jpgSb);
                size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
                uint64_t dn = gDirectOutFrames.fetch_add(1) + 1u;
                if (dn == 1 || (dn % 30) == 0) {
                    qcam_log("VCOMP_SW_OUT tier=3 n=%llu bytes=%zu",
                             static_cast<unsigned long long>(dn), len);
                }
                reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                    out, sel_registerName("emitSampleBuffer:"), (__bridge id)jpgSb);
                CFRelease(jpgSb);
            }
        }
        return;
    }
    if (gOrigVcompRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigVcompRender)(self, _cmd, sbuf, input);
    }
}

static void log_dcim_video_dir(const char *dirPath) {
    DIR *d = opendir(dirPath);
    if (!d) {
        qcam_log("DCIM_SCAN tag=VIDEO dir=%s err=open", dirPath);
        return;
    }
    struct EntryInfo {
        char name[96];
        long long size;
        time_t mtime;
        uint8_t hdr[8];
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
            (void)fread(e.hdr, 1, 8, fp);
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
    qcam_log("DCIM_SCAN tag=VIDEO dir=%s total=%d shown=%d now=%lld",
             dirPath, count, limit, static_cast<long long>(nowSec));
    for (int i = 0; i < limit; ++i) {
        long long ageSec = static_cast<long long>(nowSec - items[i].mtime);
        qcam_log("DCIM_SCAN tag=VIDEO file=%s size=%lld mtime=%lld age=%lld hdr=%02x%02x%02x%02x%02x%02x%02x%02x",
                 items[i].name, items[i].size,
                 static_cast<long long>(items[i].mtime), ageSec,
                 items[i].hdr[0], items[i].hdr[1], items[i].hdr[2], items[i].hdr[3],
                 items[i].hdr[4], items[i].hdr[5], items[i].hdr[6], items[i].hdr[7]);
    }
}

static void *video_finish_thread(void *arg) {
    (void)arg;
    flush_vt_session();
    usleep(300000);

    char wpath[256] = {0};
    pthread_mutex_lock(&gMoviePathLock);
    snprintf(wpath, sizeof(wpath), "%s", gLastMoviePath);
    gLastMoviePath[0] = '\0';
    pthread_mutex_unlock(&gMoviePathLock);

    struct stat mst = {};
    int mstat = (wpath[0] ? stat(wpath, &mst) : -1);
    uint8_t mhdr[12] = {};
    if (mstat == 0) {
        FILE *fp = fopen(wpath, "rb");
        if (fp) { (void)fread(mhdr, 1, 12, fp); fclose(fp); }
    }
    usleep(1700000);
    log_dcim_video_dir("/var/mobile/Media/DCIM/100APPLE");
    log_dcim_video_dir("/var/mobile/Media/DCIM/.MISC/Incoming");

    uint64_t frames = gQtVidFrames.load();
    uint64_t totBytes = gQtVidBytes.load();
    double dt = gQtLastHost - gQtFirstHost;
    double fps = (dt > 0.05 && frames > 1) ? (static_cast<double>(frames - 1) / dt) : 0.0;
    qcam_log("MOVIE_SAVED_OK frames=%llu totBytes=%llu dur=%.2f fps=%.1f stat=%d diskSize=%lld hdr=%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x path=%s",
             static_cast<unsigned long long>(frames), static_cast<unsigned long long>(totBytes),
             dt, fps, mstat, static_cast<long long>(mst.st_size),
             mhdr[0], mhdr[1], mhdr[2], mhdr[3], mhdr[4], mhdr[5],
             mhdr[6], mhdr[7], mhdr[8], mhdr[9], mhdr[10], mhdr[11],
             wpath[0] ? wpath : "-");
    gQtVidFrames.store(0);
    gQtVidBytes.store(0);
    gFinishPending.store(false);
    return nullptr;
}

static void hooked_qt_render(id self, SEL _cmd, id sbuf, id input) {
    static std::atomic<uint64_t> allCnt{0};
    uint64_t allN = allCnt.fetch_add(1) + 1u;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    if (sb) {
        CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
        FourCharCode mt = fd ? CMFormatDescriptionGetMediaType(fd) : 0;
        CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
        size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0u;
        if (allN <= 10 || mt == 0) {
            uint32_t sub = fd ? static_cast<uint32_t>(CMFormatDescriptionGetMediaSubType(fd)) : 0u;
            CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
            CFStringRef act = static_cast<CFStringRef>(
                CMGetAttachment(sb, CFSTR("FileWriterAction"), nullptr));
            const char *actStr = (act && CFGetTypeID(act) == CFStringGetTypeID())
                ? CFStringGetCStringPtr(act, kCFStringEncodingUTF8) : nullptr;
            char actBuf[48] = "-";
            if (!actStr && act && CFGetTypeID(act) == CFStringGetTypeID()) {
                CFStringGetCString(act, actBuf, sizeof(actBuf), kCFStringEncodingUTF8);
                actStr = actBuf;
            }
            qcam_log("QT_IN n=%llu mt=0x%08x sub=0x%08x bb=%zu pb=%d act=%s",
                     static_cast<unsigned long long>(allN), static_cast<uint32_t>(mt),
                     sub, len, pb ? 1 : 0, actStr ? actStr : "-");
        }
        if (mt == kCMMediaType_Video && len > 0) {
            uint64_t n = gQtVidFrames.fetch_add(1) + 1u;
            uint64_t tot = gQtVidBytes.fetch_add(len) + len;
            double now = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
            if (n == 1) gQtFirstHost = now;
            gQtLastHost = now;
            if (n == 1 || (n % 30) == 0) {
                double dt = now - gQtFirstHost;
                double fps = (dt > 0.05 && n > 1) ? (static_cast<double>(n - 1) / dt) : 0.0;
                uint32_t sub = fd ? static_cast<uint32_t>(CMFormatDescriptionGetMediaSubType(fd)) : 0u;
                CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
                size_t sz = CMSampleBufferGetSampleSize(sb, 0);
                qcam_log("MOVIE_REC frames=%llu codec=0x%08x %dx%d frameBytes=%zu sz=%zu totBytes=%llu fps=%.1f",
                         static_cast<unsigned long long>(n), sub, static_cast<int>(d.width),
                         static_cast<int>(d.height), len, sz, static_cast<unsigned long long>(tot), fps);
            }
        }
    }
    if (gOrigQtRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigQtRender)(self, _cmd, sbuf, input);
    }
}

static void hooked_qt_finish(id self, SEL _cmd, id settings, int err) {
    qcam_set_video_recording_active(false);
    qcam_log("MOVIE_FINISH err=%d", err);
    qcam_schedule_video_finish();
    if (gOrigQtFinish) {
        reinterpret_cast<void (*)(id, SEL, id, int)>(gOrigQtFinish)(self, _cmd, settings, err);
    }
}

struct AudioSilenceCtx {
    id outputObj;
    uint32_t gen;
    AudioStreamBasicDescription asbd;
};

static void *audio_silence_thread(void *arg) {
    AudioSilenceCtx *ctx = static_cast<AudioSilenceCtx *>(arg);
    const double rate = ctx->asbd.mSampleRate > 0 ? ctx->asbd.mSampleRate : 48000.0;
    const uint32_t channels = ctx->asbd.mChannelsPerFrame > 0 ? ctx->asbd.mChannelsPerFrame : 1u;
    const uint32_t framesPerBuf = 1024u;
    const uint32_t bpf = ctx->asbd.mBytesPerFrame > 0 ? ctx->asbd.mBytesPerFrame : (channels * 2u);
    const size_t bytesPerBuf = static_cast<size_t>(framesPerBuf) * bpf;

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

    CMAudioFormatDescriptionRef fmt = nullptr;
    (void)CMAudioFormatDescriptionCreate(kCFAllocatorDefault, &desc, 0, nullptr, 0, nullptr, nullptr, &fmt);
    CMTime pts = CMClockGetTime(CMClockGetHostTimeClock());

    while (gAudioGen.load() == ctx->gen && fmt) {
        void *pcm = calloc(1, bytesPerBuf);
        if (!pcm) break;
        CMBlockBufferRef bb = nullptr;
        OSStatus rc = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, pcm, bytesPerBuf, kCFAllocatorMalloc, nullptr, 0, bytesPerBuf, 0, &bb);
        if (rc != noErr || !bb) {
            free(pcm);
            if (bb) CFRelease(bb);
            break;
        }
        CMSampleBufferRef sb = nullptr;
        rc = CMAudioSampleBufferCreateWithPacketDescriptions(
            kCFAllocatorDefault, bb, true, nullptr, nullptr, fmt,
            static_cast<CMItemCount>(framesPerBuf), pts, nullptr, &sb);
        CFRelease(bb);
        if (rc == noErr && sb) {
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                ctx->outputObj, sel_registerName("emitSampleBuffer:"), (__bridge id)sb);
            CFRelease(sb);
        }
        pts = CMTimeAdd(pts, CMTimeMake(static_cast<int64_t>(framesPerBuf), static_cast<int32_t>(rate)));
        usleep(static_cast<useconds_t>((1000000.0 * framesPerBuf) / rate));
    }

    if (fmt) CFRelease(fmt);
    if (ctx->outputObj && [ctx->outputObj respondsToSelector:sel_registerName("markEndOfLiveOutput")]) {
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(ctx->outputObj, sel_registerName("markEndOfLiveOutput"));
    }
    if (ctx->outputObj) [ctx->outputObj release];
    free(ctx);
    return nullptr;
}

static BOOL hooked_audio_start(id self, SEL _cmd, NSError **errPtr) {
    BOOL ok = YES;
    if (gOrigAudioStart) {
        ok = reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(gOrigAudioStart)(self, _cmd, errPtr);
    }
    if (ok) {
        gAudioBypassActive.store(false);
        return YES;
    }

    if (errPtr) *errPtr = nil;
    qcam_log("AUDIO_BYPASS_SILENCE");
    id out = [self respondsToSelector:sel_registerName("output")]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, sel_registerName("output"))
        : nil;
    if (!out) return YES;

    uint32_t gen = gAudioGen.fetch_add(1) + 1u;
    AudioSilenceCtx *ctx = static_cast<AudioSilenceCtx *>(calloc(1, sizeof(AudioSilenceCtx)));
    if (!ctx) return YES;
    ctx->outputObj = [out retain];
    ctx->gen = gen;

    id fmt = [out respondsToSelector:sel_registerName("format")]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("format"))
        : nil;
    if (fmt && [fmt respondsToSelector:sel_registerName("audioStreamBasicDescription")]) {
        const AudioStreamBasicDescription *p =
            reinterpret_cast<const AudioStreamBasicDescription *(*)(id, SEL)>(objc_msgSend)(
                fmt, sel_registerName("audioStreamBasicDescription"));
        if (p) ctx->asbd = *p;
    }

    pthread_mutex_lock(&gAudioThreadLock);
    gAudioBypassActive.store(true);
    if (pthread_create(&gAudioThread, nullptr, audio_silence_thread, ctx) == 0) {
        gAudioThreadJoinable = true;
    } else {
        gAudioBypassActive.store(false);
        [ctx->outputObj release];
        free(ctx);
    }
    pthread_mutex_unlock(&gAudioThreadLock);
    return YES;
}

static BOOL hooked_audio_stop(id self, SEL _cmd, NSError **errPtr) {
    gAudioGen.fetch_add(1);
    pthread_mutex_lock(&gAudioThreadLock);
    if (gAudioThreadJoinable) {
        pthread_t th = gAudioThread;
        gAudioThread = nullptr;
        gAudioThreadJoinable = false;
        pthread_mutex_unlock(&gAudioThreadLock);
        pthread_join(th, nullptr);
    } else {
        pthread_mutex_unlock(&gAudioThreadLock);
    }

    if (gAudioBypassActive.exchange(false)) {
        if (errPtr) *errPtr = nil;
        return YES;
    }
    return gOrigAudioStop
        ? reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(gOrigAudioStop)(self, _cmd, errPtr)
        : YES;
}

static void hook_inst(Class cls, const char *selName, IMP imp, IMP *origOut) {
    if (!cls) return;
    Method m = class_getInstanceMethod(cls, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, imp);
}

}  // namespace

extern "C" void qcam_schedule_video_finish(void) {
    if (gFinishPending.exchange(true)) return;
    pthread_t vt;
    if (pthread_create(&vt, nullptr, video_finish_thread, nullptr) == 0) {
        pthread_detach(vt);
    } else {
        gFinishPending.store(false);
    }
}

extern "C" void qcam_install_video_pipeline_hooks(void) {
    register_sw_video_codecs();
    if (Class c = objc_getClass("FigCaptureMovieFileRecordingSettings")) {
        hook_inst(c, "videoSettings", reinterpret_cast<IMP>(&hooked_movie_vid_settings), &gOrigMovieVidSettings);
    }
    if (Class c = objc_getClass("BWFileCoordinatorNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_fcoord_render), &gOrigFcoordRender);
    }
    if (Class c = objc_getClass("BWVideoCompressorNode")) {
        hook_inst(c, "setCompressionSettings:", reinterpret_cast<IMP>(&hooked_vcomp_set_cfg), &gOrigVcompSetCfg);
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_vcomp_render), &gOrigVcompRender);
    }
    if (Class c = objc_getClass("BWQuickTimeMovieFileSinkNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_qt_render), &gOrigQtRender);
        hook_inst(c, "_preprocessingForEndingRecordingWithSettings:error:",
                  reinterpret_cast<IMP>(&hooked_qt_finish), &gOrigQtFinish);
    }
    if (Class c = objc_getClass("BWAudioSourceNode")) {
        hook_inst(c, "start:", reinterpret_cast<IMP>(&hooked_audio_start), &gOrigAudioStart);
        hook_inst(c, "stop:", reinterpret_cast<IMP>(&hooked_audio_stop), &gOrigAudioStop);
    }
}
