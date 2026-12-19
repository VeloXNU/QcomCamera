/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 CMCapture hook descriptor profile, bundle guards, and Metal-backed preview adapters. */

#include "CmCaptureProfile.h"
#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"
#include "QcomCameraIsp.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static pthread_mutex_t gHookLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gVendorLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gBgPoolLock = PTHREAD_MUTEX_INITIALIZER;

static id gVendorInstance = NULL;
static bool gCoreHooksInstalled = false;
static bool gBundleHookInstalled = false;
static bool gNbFcPatched = false;
static bool gSdofBlocked = false;
static bool gCcPortraitBlocked = false;
static bool gNrfBlocked = false;
static bool gSemanticBlocked = false;
static bool gMpsPatched = false;

static CVPixelBufferPoolRef gIqBgraPool = NULL;
static uint32_t gIqBgraW = 0u;
static uint32_t gIqBgraH = 0u;
static CVPixelBufferPoolRef gPtnPool = NULL;
static uint32_t gPtnW = 0u;
static uint32_t gPtnH = 0u;
static OSType gPtnPf = 0u;

static IMP gOrigBackingsInit = NULL;
static IMP gOrigPeSetSoftIsp = NULL;
static IMP gOrigDevRawFmt = NULL;
static IMP gOrigMscsnCfg = NULL;
static IMP gOrigFmtResolve = NULL;
static IMP gOrigFmtResolve2 = NULL;
static IMP gOrigNodeEmit = NULL;
static IMP gOrigIqRender = NULL;
static IMP gOrigPtnSetFmt = NULL;
static IMP gOrigPtnRender = NULL;
static IMP gOrigBundleLoad = NULL;
static IMP gOrigBundleLoadErr = NULL;

uint8_t qcam_detect_ios_major(void) {
    char ver[32] = {0};
    size_t sz = sizeof(ver);
    if (sysctlbyname("kern.osproductversion", ver, &sz, NULL, 0) == 0 && ver[0] >= '0' && ver[0] <= '9') {
        unsigned long v = strtoul(ver, NULL, 10);
        if (v > 0 && v < 255) return (uint8_t)v;
    }
    return 18u;
}

size_t qcam_install_hook_table(const QCamHookDescriptor *table, size_t count, uint8_t iosMajor) {
    if (!table || count == 0u) return 0u;
    size_t installed = 0u;
    size_t skipped = 0u;
    for (size_t i = 0u; i < count; ++i) {
        const QCamHookDescriptor *d = &table[i];
        if (d->minIos != 0u && iosMajor < d->minIos) { ++skipped; continue; }
        if (d->maxIos != 0u && iosMajor > d->maxIos) { ++skipped; continue; }
        Class cls = objc_getClass(d->className);
        if (!cls) {
            if (!d->optional) qcam_klog("HOOK_MISS cls=%s name=%s", d->className, d->name);
            ++skipped;
            continue;
        }
        SEL sel = sel_registerName(d->selName);
        Method m = d->isClassMethod ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel);
        if (!m) {
            if (!d->optional) qcam_klog("HOOK_MISS_SEL %s::%s", d->className, d->selName);
            ++skipped;
            continue;
        }
        if (d->origOut && !*d->origOut) {
            *d->origOut = method_getImplementation(m);
        }
        method_setImplementation(m, d->replacement);
        ++installed;
    }
    (void)skipped;
    return installed;
}

CVPixelBufferPoolRef qcam_create_64b_pool(uint32_t w, uint32_t h, OSType pf) {
    int32_t iw = (int32_t)w;
    int32_t ih = (int32_t)h;
    int32_t ipf = (int32_t)pf;
    int32_t align = 64;
    CFNumberRef nW = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &iw);
    CFNumberRef nH = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ih);
    CFNumberRef nPf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &ipf);
    CFNumberRef nAlign = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &align);
    CFDictionaryRef emptyDict = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CVPixelBufferPoolRef pool = NULL;
    if (nW && nH && nPf && nAlign && emptyDict) {
        const void *keys[5] = {
            kCVPixelBufferWidthKey,
            kCVPixelBufferHeightKey,
            kCVPixelBufferPixelFormatTypeKey,
            kCVPixelBufferBytesPerRowAlignmentKey,
            kCVPixelBufferIOSurfacePropertiesKey,
        };
        const void *vals[5] = {nW, nH, nPf, nAlign, emptyDict};
        CFDictionaryRef attrs = CFDictionaryCreate(
            kCFAllocatorDefault, keys, vals, 5,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (attrs) {
            CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL, attrs, &pool);
            CFRelease(attrs);
        }
    }
    if (nW) CFRelease(nW);
    if (nH) CFRelease(nH);
    if (nPf) CFRelease(nPf);
    if (nAlign) CFRelease(nAlign);
    if (emptyDict) CFRelease(emptyDict);
    return pool;
}

CVPixelBufferRef qcam_acquire_pooled_surface(CVPixelBufferPoolRef *poolPtr,
                                             uint32_t *cachedW,
                                             uint32_t *cachedH,
                                             uint32_t w,
                                             uint32_t h,
                                             OSType pf) {
    if (!poolPtr || w == 0u || h == 0u) return NULL;
    if (!*poolPtr || (cachedW && *cachedW != w) || (cachedH && *cachedH != h)) {
        if (*poolPtr) {
            CVPixelBufferPoolRelease(*poolPtr);
            *poolPtr = NULL;
        }
        *poolPtr = qcam_create_64b_pool(w, h, pf);
        if (cachedW) *cachedW = w;
        if (cachedH) *cachedH = h;
    }
    CVPixelBufferRef pb = NULL;
    if (*poolPtr) {
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, *poolPtr, &pb);
    }
    return pb;
}

/* ---------- Core Vendor & Capability Hooks ---------- */

static id create_vendor_instance(Class cls) {
    pthread_mutex_lock(&gVendorLock);
    if (!gVendorInstance) {
        id inst = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
        SEL s3 = sel_registerName("initWithDefaultDeviceCreateFunction:cmioExtensionDeviceCreateFunction:cmioDiscoverySession:");
        SEL s2 = sel_registerName("initWithDefaultDeviceCreateFunction:");
        SEL s1 = sel_registerName("initWithDeviceCreateFunction:");
        BOOL (*respFn)(id, SEL, SEL) = (BOOL (*)(id, SEL, SEL))objc_msgSend;
        if (respFn(inst, sel_registerName("respondsToSelector:"), s3)) {
            gVendorInstance = ((id (*)(id, SEL, void *, void *, id))objc_msgSend)(
                inst, s3, (void *)&qcam_device_create, NULL, nil);
        } else if (respFn(inst, sel_registerName("respondsToSelector:"), s2)) {
            gVendorInstance = ((id (*)(id, SEL, void *))objc_msgSend)(
                inst, s2, (void *)&qcam_device_create);
        } else if (respFn(inst, sel_registerName("respondsToSelector:"), s1)) {
            gVendorInstance = ((id (*)(id, SEL, void *))objc_msgSend)(
                inst, s1, (void *)&qcam_device_create);
        }
        (void)qcam_iokit_open(5000);
        qcam_klog("VENDOR_READY ok=%d", gVendorInstance ? 1 : 0);
    }
    id out = gVendorInstance;
    pthread_mutex_unlock(&gVendorLock);
    return out;
}

static id hooked_shared_vendor(id self, SEL _cmd) {
    (void)_cmd;
    return create_vendor_instance((Class)self);
}

static id hooked_shared_vendor_with_fn(id self, SEL _cmd, void *fn) {
    (void)_cmd;
    (void)fn;
    return create_vendor_instance((Class)self);
}

static BOOL hooked_return_no(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
    return NO;
}

static int hooked_return_zero(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
    return 0;
}

static id hooked_return_nil(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
    return nil;
}

static void hooked_noop(id self, SEL _cmd, ...) {
    (void)self;
    (void)_cmd;
}

static id hooked_backings_init(id self, SEL _cmd, id dicts, id commonSettings) {
    CFMutableDictionaryRef cs = NULL;
    id useCommon = commonSettings;
    if (commonSettings && CFGetTypeID((CFTypeRef)commonSettings) == CFDictionaryGetTypeID()) {
        CFDictionaryRef src = (CFDictionaryRef)commonSettings;
        cs = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, src);
        if (cs) {
            CFDictionarySetValue(cs, CFSTR("softISPSupported"), kCFBooleanFalse);
            CFIndex cnt = CFDictionaryGetCount(src);
            if (cnt > 0) {
                const void **keys = (const void **)calloc((size_t)cnt, sizeof(void *));
                const void **vals = (const void **)calloc((size_t)cnt, sizeof(void *));
                if (keys && vals) {
                    CFDictionaryGetKeysAndValues(src, keys, vals);
                    for (CFIndex i = 0; i < cnt; ++i) {
                        if (!keys[i] || CFGetTypeID(keys[i]) != CFStringGetTypeID()) continue;
                        if (!vals[i] || CFGetTypeID(vals[i]) != CFNumberGetTypeID()) continue;
                        char kbuf[128] = {0};
                        if (!CFStringGetCString((CFStringRef)keys[i], kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) continue;
                        if (strstr(kbuf, "Style") || strstr(kbuf, "style") || strstr(kbuf, "SDOF") ||
                            strstr(kbuf, "Depth") || strstr(kbuf, "Portrait") || strstr(kbuf, "Fusion") ||
                            strstr(kbuf, "Raw") || strstr(kbuf, "RAW") || strstr(kbuf, "SoftISP")) {
                            CFDictionarySetValue(cs, keys[i], kCFBooleanFalse);
                        }
                    }
                }
                free(keys);
                free(vals);
            }
            useCommon = (id)cs;
        }
    }
    id ret = gOrigBackingsInit
        ? ((id (*)(id, SEL, id, id))gOrigBackingsInit)(self, _cmd, dicts, useCommon)
        : nil;
    if (cs) CFRelease(cs);
    return ret;
}

static void hooked_pe_set_softisp(id self, SEL _cmd, BOOL val) {
    (void)val;
    if (gOrigPeSetSoftIsp) ((void (*)(id, SEL, BOOL))gOrigPeSetSoftIsp)(self, _cmd, NO);
}

static uint32_t hooked_dev_raw_fmt(id self, SEL _cmd) {
    uint32_t fmt = gOrigDevRawFmt ? ((uint32_t (*)(id, SEL))gOrigDevRawFmt)(self, _cmd) : 0u;
    return (fmt == 0u) ? 0x62786338u : fmt;
}

static int cfg_bool_prop(id obj, const char *selName) {
    if (!obj) return -1;
    SEL s = sel_registerName(selName);
    if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"), s)) return -1;
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s) ? 1 : 0;
}

static int hooked_mscsn_cfg(id self, SEL _cmd, id cfg) {
    int rc = gOrigMscsnCfg ? ((int (*)(id, SEL, id))gOrigMscsnCfg)(self, _cmd, cfg) : -12780;
    if (rc != 0 && cfg) {
        static const struct { const char *getSel; const char *setSel; } kFlags[5] = {
            {"sensorRawStillImageOutputEnabled", "setSensorRawStillImageOutputEnabled:"},
            {"geometricDistortionCorrectionOnPreviewOutputEnabled", "setGeometricDistortionCorrectionOnPreviewOutputEnabled:"},
            {"geometricDistortionCorrectionOnVideoCaptureOutputEnabled", "setGeometricDistortionCorrectionOnVideoCaptureOutputEnabled:"},
            {"geometricDistortionCorrectionOnStillImageOutputEnabled", "setGeometricDistortionCorrectionOnStillImageOutputEnabled:"},
            {"geometricDistortionCorrectionSupported", "setGeometricDistortionCorrectionSupported:"},
        };
        bool cleared = false;
        for (size_t i = 0; i < 5u; ++i) {
            if (cfg_bool_prop(cfg, kFlags[i].getSel) == 1) {
                SEL s = sel_registerName(kFlags[i].setSel);
                if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(cfg, sel_registerName("respondsToSelector:"), s)) {
                    ((void (*)(id, SEL, BOOL))objc_msgSend)(cfg, s, NO);
                    cleared = true;
                }
            }
        }
        if (cleared) {
            rc = ((int (*)(id, SEL, id))gOrigMscsnCfg)(self, _cmd, cfg);
        }
    }
    if (rc == 0) qcam_notify_mscsn_node((void *)self);
    return rc;
}

static void strip_lossy_formats_in_reqs(id reqs) {
    if (!reqs || CFGetTypeID((CFTypeRef)reqs) != CFArrayGetTypeID()) return;
    CFArrayRef arr = (CFArrayRef)reqs;
    CFIndex nReqs = CFArrayGetCount(arr);
    SEL getSel = sel_registerName("supportedPixelFormats");
    SEL setSel = sel_registerName("setSupportedPixelFormats:");
    SEL respSel = sel_registerName("respondsToSelector:");

    for (CFIndex i = 0; i < nReqs; ++i) {
        id r = (id)CFArrayGetValueAtIndex(arr, i);
        if (!((BOOL (*)(id, SEL, SEL))objc_msgSend)(r, respSel, getSel) ||
            !((BOOL (*)(id, SEL, SEL))objc_msgSend)(r, respSel, setSel)) {
            continue;
        }
        id fmts = ((id (*)(id, SEL))objc_msgSend)(r, getSel);
        if (!fmts || CFGetTypeID((CFTypeRef)fmts) != CFArrayGetTypeID()) continue;
        CFArrayRef fArr = (CFArrayRef)fmts;
        CFIndex fCnt = CFArrayGetCount(fArr);
        if (fCnt <= 1) continue;

        CFMutableArrayRef clean = CFArrayCreateMutable(kCFAllocatorDefault, fCnt, &kCFTypeArrayCallBacks);
        if (!clean) continue;
        bool stripped = false;
        for (CFIndex j = 0; j < fCnt; ++j) {
            CFTypeRef f = CFArrayGetValueAtIndex(fArr, j);
            if (f && CFGetTypeID(f) == CFNumberGetTypeID()) {
                uint32_t v = 0u;
                CFNumberGetValue((CFNumberRef)f, kCFNumberSInt32Type, &v);
                uint8_t b0 = (uint8_t)(v >> 24);
                if (b0 == '-' || b0 == '&') {
                    stripped = true;
                    continue;
                }
            }
            CFArrayAppendValue(clean, f);
        }
        if (stripped && CFArrayGetCount(clean) > 0) {
            ((void (*)(id, SEL, id))objc_msgSend)(r, setSel, (id)clean);
        }
        CFRelease(clean);
    }
}

static id hooked_fmt_resolve(id self, SEL _cmd, id reqs) {
    strip_lossy_formats_in_reqs(reqs);
    return gOrigFmtResolve ? ((id (*)(id, SEL, id))gOrigFmtResolve)(self, _cmd, reqs) : nil;
}

static id hooked_fmt_resolve2(id self, SEL _cmd, id reqs, BOOL printErrs) {
    strip_lossy_formats_in_reqs(reqs);
    return gOrigFmtResolve2 ? ((id (*)(id, SEL, id, BOOL))gOrigFmtResolve2)(self, _cmd, reqs, printErrs) : nil;
}

static void hooked_node_emit(id self, SEL _cmd, id sbuf) {
    if (!sbuf) return;
    SEL nodeSel = sel_registerName("node");
    SEL nameSel = sel_registerName("name");
    SEL respSel = sel_registerName("respondsToSelector:");
    id node = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, respSel, nodeSel)
        ? ((id (*)(id, SEL))objc_msgSend)(self, nodeSel) : nil;
    const char *cn = node ? class_getName(object_getClass(node)) : NULL;
    if (cn && strcmp(cn, "BWFileCoordinatorNode") == 0) {
        qcam_notify_fcoord_emitted_video();
    } else if (cn && strcmp(cn, "BWMultiStreamCameraSourceNode") == 0) {
        id nmObj = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, respSel, nameSel)
            ? ((id (*)(id, SEL))objc_msgSend)(self, nameSel) : nil;
        if (!nmObj || CFGetTypeID((CFTypeRef)nmObj) != CFStringGetTypeID() ||
            CFStringFind((CFStringRef)nmObj, CFSTR("VideoCapture"), 0).location == kCFNotFound) {
            qcam_notify_still_emitted();
        }
    }
    if (gOrigNodeEmit) ((void (*)(id, SEL, id))gOrigNodeEmit)(self, _cmd, sbuf);
}

/* ---------- GPU Preview ImageQueue & PixelTransfer Adapters ---------- */

static void hooked_iq_render(id self, SEL _cmd, id sbuf, id input) {
    static _Atomic uint64_t cnt = 0u;
    uint64_t n = atomic_fetch_add(&cnt, 1u) + 1u;
    CMSampleBufferRef sb = (CMSampleBufferRef)sbuf;
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : NULL;
    CMSampleBufferRef bgraSb = NULL;

    if (pb) {
        OSType pf = CVPixelBufferGetPixelFormatType(pb);
        if (pf == '420f' || pf == '420v' ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
            uint32_t w = (uint32_t)CVPixelBufferGetWidth(pb);
            uint32_t h = (uint32_t)CVPixelBufferGetHeight(pb);
            pthread_mutex_lock(&gBgPoolLock);
            CVPixelBufferRef bgraPb = qcam_acquire_pooled_surface(
                &gIqBgraPool, &gIqBgraW, &gIqBgraH, w, h, kCVPixelFormatType_32BGRA);
            pthread_mutex_unlock(&gBgPoolLock);
            if (bgraPb && qcom_metal_nv12_to_bgra(pb, bgraPb)) {
                CVBufferSetAttachment(bgraPb, kCVImageBufferColorPrimariesKey,
                                      kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CVBufferSetAttachment(bgraPb, kCVImageBufferTransferFunctionKey,
                                      kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
                CMVideoFormatDescriptionRef fdesc = NULL;
                if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, bgraPb, &fdesc) == 0 && fdesc) {
                    CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                    CMSampleBufferGetSampleTimingInfo(sb, 0, &ti);
                    ti.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
                    CMSampleBufferCreateForImageBuffer(
                        kCFAllocatorDefault, bgraPb, true, NULL, NULL, fdesc, &ti, &bgraSb);
                    CFRelease(fdesc);
                }
                if (bgraSb) {
                    CMPropagateAttachments(sb, bgraSb);
                    sb = bgraSb;
                    pb = CMSampleBufferGetImageBuffer(sb);
                }
            }
            if (bgraPb) CVPixelBufferRelease(bgraPb);
        }
    }

    if (n == 1u || (n % 60u) == 0u) {
        qcam_klog("IQ_RENDER n=%llu %ux%u fmt=0x%08x",
                  (unsigned long long)n,
                  pb ? (unsigned)CVPixelBufferGetWidth(pb) : 0u,
                  pb ? (unsigned)CVPixelBufferGetHeight(pb) : 0u,
                  pb ? (unsigned)CVPixelBufferGetPixelFormatType(pb) : 0u);
    }
    if (gOrigIqRender) {
        ((void (*)(id, SEL, id, id))gOrigIqRender)(self, _cmd, bgraSb ? (id)bgraSb : sbuf, input);
    }
    if (bgraSb) CFRelease(bgraSb);
}

static void hooked_ptn_set_fmt(id self, SEL _cmd, uint32_t fmt) {
    if (fmt != '420f' && fmt != '420v' && fmt != 'BGRA' && fmt != 0u) {
        fmt = '420f';
    }
    if (gOrigPtnSetFmt) ((void (*)(id, SEL, uint32_t))gOrigPtnSetFmt)(self, _cmd, fmt);
}

static void hooked_ptn_render(id self, SEL _cmd, id sbuf, id input) {
    if (!sbuf) {
        if (gOrigPtnRender) ((void (*)(id, SEL, id, id))gOrigPtnRender)(self, _cmd, sbuf, input);
        return;
    }
    SEL outSel = sel_registerName("output");
    SEL vfSel = sel_registerName("videoFormat");
    SEL respSel = sel_registerName("respondsToSelector:");
    id out = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, respSel, outSel)
        ? ((id (*)(id, SEL))objc_msgSend)(self, outSel) : nil;
    CMSampleBufferRef inSb = (CMSampleBufferRef)sbuf;
    CVImageBufferRef inPb = CMSampleBufferGetImageBuffer(inSb);
    OSType inFmt = inPb ? CVPixelBufferGetPixelFormatType(inPb) : 0u;

    if (out && (inFmt == 'BGRA' || inFmt == kCVPixelFormatType_32BGRA)) {
        ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), sbuf);
        return;
    }

    id vf = (out && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, respSel, vfSel))
        ? ((id (*)(id, SEL))objc_msgSend)(out, vfSel) : nil;
    uint32_t outW = vf ? (uint32_t)((unsigned long (*)(id, SEL))objc_msgSend)(vf, sel_registerName("width")) : 0u;
    uint32_t outH = vf ? (uint32_t)((unsigned long (*)(id, SEL))objc_msgSend)(vf, sel_registerName("height")) : 0u;
    uint32_t outFmt = vf ? ((uint32_t (*)(id, SEL))objc_msgSend)(vf, sel_registerName("pixelFormat")) : 0u;

    if (out && inPb && outW > 0u && outH > 0u &&
        (inFmt == '420f' || inFmt == '420v') &&
        (outFmt == '420f' || outFmt == '420v' || outFmt == 0u)) {
        id pool = ((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, respSel, sel_registerName("livePixelBufferPool"))
            ? ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("livePixelBufferPool")) : nil;
        CVPixelBufferRef outPb = NULL;
        if (pool && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(pool, respSel, sel_registerName("newPixelBuffer"))) {
            outPb = ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(pool, sel_registerName("newPixelBuffer"));
            if (outPb) {
                OSType pf = CVPixelBufferGetPixelFormatType(outPb);
                if (pf != '420f' && pf != '420v') {
                    CVPixelBufferRelease(outPb);
                    outPb = NULL;
                }
            }
        }
        if (!outPb) {
            OSType wantPf = outFmt ? outFmt : '420f';
            pthread_mutex_lock(&gBgPoolLock);
            if (gPtnPf != wantPf && gPtnPool) {
                CVPixelBufferPoolRelease(gPtnPool);
                gPtnPool = NULL;
            }
            gPtnPf = wantPf;
            outPb = qcam_acquire_pooled_surface(&gPtnPool, &gPtnW, &gPtnH, outW, outH, wantPf);
            pthread_mutex_unlock(&gBgPoolLock);
        }
        if (outPb) {
            uint32_t sw = (uint32_t)CVPixelBufferGetWidth(inPb);
            uint32_t sh = (uint32_t)CVPixelBufferGetHeight(inPb);
            bool rot90 = (sw > sh && outH > outW);
            bool ok = qcom_metal_scale_rotate_nv12(inPb, outPb, rot90);
            if (ok) {
                CVBufferPropagateAttachments(inPb, outPb);
                CMVideoFormatDescriptionRef fdesc = NULL;
                CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, outPb, &fdesc);
                CMSampleTimingInfo timing = kCMTimingInfoInvalid;
                CMSampleBufferGetSampleTimingInfo(inSb, 0, &timing);
                if (CMTIME_IS_INVALID(timing.presentationTimeStamp)) {
                    timing.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
                }
                CMSampleBufferRef emitSb = NULL;
                if (fdesc) {
                    CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, outPb, fdesc, &timing, &emitSb);
                    CFRelease(fdesc);
                }
                CVPixelBufferRelease(outPb);
                if (emitSb) {
                    CMPropagateAttachments(inSb, emitSb);
                    ((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName("emitSampleBuffer:"), (id)emitSb);
                    CFRelease(emitSb);
                    return;
                }
            } else {
                CVPixelBufferRelease(outPb);
            }
        }
    }

    if (gOrigPtnRender) ((void (*)(id, SEL, id, id))gOrigPtnRender)(self, _cmd, sbuf, input);
}

/* ---------- Bundle Blocker (SDOF / CCPortrait / NRFV3) ---------- */

static bool is_blocked_bundle(id self) {
    if (!self) return false;
    CFStringRef path = (CFStringRef)((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("bundlePath"));
    if (!path || CFGetTypeID(path) != CFStringGetTypeID()) return false;
    static CFStringRef const kBlocked[] = {
        CFSTR("SDOFRendering"),
        CFSTR("CCPortrait"),
        CFSTR("NRFV3"),
        CFSTR("SemanticStyleV1"),
        CFSTR("DepthProcessorV2"),
        CFSTR("STF.bundle"),
        CFSTR("VideoStabilizationV2"),
        CFSTR("IntelligentDistortionCorrection"),
    };
    for (size_t i = 0; i < sizeof(kBlocked) / sizeof(kBlocked[0]); ++i) {
        if (CFStringFind(path, kBlocked[i], 0).location != kCFNotFound) return true;
    }
    return false;
}

static BOOL hooked_bundle_load(id self, SEL _cmd) {
    if (is_blocked_bundle(self)) {
        qcam_log("BLOCKED_BUNDLE load");
        return NO;
    }
    return gOrigBundleLoad ? ((BOOL (*)(id, SEL))gOrigBundleLoad)(self, _cmd) : NO;
}

static BOOL hooked_bundle_load_err(id self, SEL _cmd, id *errOut) {
    if (is_blocked_bundle(self)) {
        qcam_log("BLOCKED_BUNDLE loadErr");
        if (errOut) {
            Class errCls = objc_getClass("NSError");
            if (errCls) {
                *errOut = ((id (*)(id, SEL, CFStringRef, long, id))objc_msgSend)(
                    (id)errCls, sel_registerName("errorWithDomain:code:userInfo:"),
                    CFSTR("org.veloxnu.qcom.camera"), -1L, nil);
            }
        }
        return NO;
    }
    return gOrigBundleLoadErr ? ((BOOL (*)(id, SEL, id *))gOrigBundleLoadErr)(self, _cmd, errOut) : NO;
}

static void patch_mps_image_if_loaded(void) {
    if (gMpsPatched || !objc_getClass("MPSKernel")) return;
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    int hooked = 0;
    for (unsigned int ci = 0; ci < ncls; ++ci) {
        const char *img = class_getImageName(clsList[ci]);
        if (!img || !strstr(img, "MPSImage")) continue;
        unsigned int mcnt = 0;
        Method *ms = class_copyMethodList(clsList[ci], &mcnt);
        if (ms) {
            for (unsigned int i = 0; i < mcnt; ++i) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (nm && strncmp(nm, "encodeToCommandBuffer:", 22) == 0) {
                    method_setImplementation(ms[i], (IMP)&hooked_noop);
                    ++hooked;
                }
            }
            free(ms);
        }
    }
    free(clsList);
    if (hooked > 0) gMpsPatched = true;
}

static void patch_blocked_image_inits(const char *substr) {
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    for (unsigned int ci = 0; ci < ncls; ++ci) {
        const char *img = class_getImageName(clsList[ci]);
        if (!img || !strstr(img, substr)) continue;
        unsigned int mcnt = 0;
        Method *ms = class_copyMethodList(clsList[ci], &mcnt);
        if (ms) {
            for (unsigned int i = 0; i < mcnt; ++i) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (!nm) continue;
                if (strncmp(nm, "init", 4) == 0) {
                    method_setImplementation(ms[i], (IMP)&hooked_return_nil);
                } else if (strncmp(nm, "prewarm", 7) == 0 || strncmp(nm, "allocate", 8) == 0 ||
                           strncmp(nm, "prepare", 7) == 0 || strncmp(nm, "setup", 5) == 0) {
                    method_setImplementation(ms[i], (IMP)&hooked_return_zero);
                }
            }
            free(ms);
        }
    }
    free(clsList);
}

static const QCamHookDescriptor kBundleHooks[] = {
    {"bundle_load", "NSBundle", "load", false, 18u, 99u, false, (IMP)&hooked_bundle_load, &gOrigBundleLoad},
    {"bundle_load_err", "NSBundle", "loadAndReturnError:", false, 18u, 99u, false, (IMP)&hooked_bundle_load_err, &gOrigBundleLoadErr},
};

static const QCamHookDescriptor kCoreHooks[] = {
    {"vendor_shared", "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendor", true, 18u, 99u, false, (IMP)&hooked_shared_vendor, NULL},
    {"vendor_shared_fn", "BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:", true, 18u, 99u, true, (IMP)&hooked_shared_vendor_with_fn, NULL},
    {"backings_init", "FigCaptureSourceBackingsProvider", "initWithSourceInfoDictionaries:commonSettings:", false, 18u, 99u, true, (IMP)&hooked_backings_init, &gOrigBackingsInit},
    {"pe_softisp", "FigCapturePhotonicEngineSinkPipelineConfiguration", "setSoftISPSupported:", false, 18u, 99u, true, (IMP)&hooked_pe_set_softisp, &gOrigPeSetSoftIsp},
    {"dev_raw_fmt", "BWFigVideoCaptureDevice", "sensorRawPixelFormat", false, 18u, 99u, true, (IMP)&hooked_dev_raw_fmt, &gOrigDevRawFmt},
    {"vis_method", "FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", false, 18u, 99u, true, (IMP)&hooked_return_zero, NULL},
    {"active_vis_method", "FigVideoCaptureConnectionConfiguration", "activeVideoStabilizationMethod", false, 18u, 99u, true, (IMP)&hooked_return_zero, NULL},
    {"mscsn_cfg", "BWMultiStreamCameraSourceNode", "configure:", false, 18u, 99u, false, (IMP)&hooked_mscsn_cfg, &gOrigMscsnCfg},
    {"fmt_resolve1", "BWVideoFormat", "formatByResolvingRequirements:", true, 18u, 99u, false, (IMP)&hooked_fmt_resolve, &gOrigFmtResolve},
    {"fmt_resolve2", "BWVideoFormat", "formatByResolvingRequirements:printErrors:", true, 18u, 99u, true, (IMP)&hooked_fmt_resolve2, &gOrigFmtResolve2},
    {"node_emit", "BWNodeOutput", "emitSampleBuffer:", false, 18u, 99u, false, (IMP)&hooked_node_emit, &gOrigNodeEmit},
    {"iq_render", "BWImageQueueSinkNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_iq_render, &gOrigIqRender},
    {"ptn_set_fmt", "BWPixelTransferNode", "setOutputPixelFormat:", false, 18u, 99u, true, (IMP)&hooked_ptn_set_fmt, &gOrigPtnSetFmt},
    {"ptn_render", "BWPixelTransferNode", "renderSampleBuffer:forInput:", false, 18u, 99u, false, (IMP)&hooked_ptn_render, &gOrigPtnRender},
    {"ci_sdof_prewarm", "BWCoreImageFilterRenderer", "prewarmCoreImageSDOFRenderingFilter", true, 18u, 99u, true, (IMP)&hooked_return_no, NULL},
    {"ci_p1_prewarm", "BWCoreImageFilterRenderer", "_prewarmCoreImagePortraitFilterV1", true, 18u, 99u, true, (IMP)&hooked_return_no, NULL},
    {"ci_p2_prewarm", "BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", true, 18u, 99u, true, (IMP)&hooked_return_no, NULL},
    {"src_fmt_softisp", "FigCaptureSourceVideoFormat", "configureForSoftISPSupport", false, 18u, 99u, true, (IMP)&hooked_return_no, NULL},
    {"cam_pipe_softisp", "FigCaptureCameraSourcePipelineConfiguration", "softISPEnabled", false, 18u, 99u, true, (IMP)&hooked_return_no, NULL},
};

static void install_all_hooks_if_ready(void) {
    pthread_mutex_lock(&gHookLock);
    uint8_t iosVer = qcam_detect_ios_major();
    if (!gBundleHookInstalled && objc_getClass("NSBundle")) {
        (void)qcam_install_hook_table(kBundleHooks, sizeof(kBundleHooks) / sizeof(kBundleHooks[0]), iosVer);
        gBundleHookInstalled = true;
    }
    if (!gCoreHooksInstalled && objc_getClass("BWFigCaptureDeviceVendor")) {
        size_t nCore = qcam_install_hook_table(kCoreHooks, sizeof(kCoreHooks) / sizeof(kCoreHooks[0]), iosVer);
        size_t pCnt = 0u, vCnt = 0u;
        const QCamHookDescriptor *pTbl = qcam_photo_hook_descriptors(&pCnt);
        const QCamHookDescriptor *vTbl = qcam_video_hook_descriptors(&vCnt);
        size_t nPhoto = qcam_install_hook_table(pTbl, pCnt, iosVer);
        size_t nVideo = qcam_install_hook_table(vTbl, vCnt, iosVer);
        gCoreHooksInstalled = true;
        qcam_klog("HOOK_TABLE ios=%u core=%zu photo=%zu video=%zu",
                  iosVer, nCore, nPhoto, nVideo);
    }
    if (!gNbFcPatched) {
        Class fc = objc_getClass("NBFunctionConstant");
        if (fc) {
            SEL reqSel = sel_registerName("required");
            if (!class_getInstanceMethod(fc, reqSel)) {
                class_addMethod(fc, reqSel, (IMP)&hooked_return_no, "B@:");
            }
            gNbFcPatched = true;
        }
    }
    patch_mps_image_if_loaded();
    if (!gSdofBlocked || !gCcPortraitBlocked || !gNrfBlocked || !gSemanticBlocked) {
        uint32_t cnt = _dyld_image_count();
        for (uint32_t i = 0; i < cnt; ++i) {
            const char *name = _dyld_get_image_name(i);
            if (!name) continue;
            if (!gSdofBlocked && strstr(name, "SDOFRendering")) {
                gSdofBlocked = true;
                patch_blocked_image_inits("SDOFRendering");
            } else if (!gCcPortraitBlocked && strstr(name, "CCPortrait")) {
                gCcPortraitBlocked = true;
                patch_blocked_image_inits("CCPortrait");
            } else if (!gNrfBlocked && strstr(name, "NRFV3")) {
                gNrfBlocked = true;
                patch_blocked_image_inits("NRFV3");
            } else if (!gSemanticBlocked && strstr(name, "SemanticStyleV1")) {
                gSemanticBlocked = true;
                patch_blocked_image_inits("SemanticStyleV1");
            }
        }
    }
    pthread_mutex_unlock(&gHookLock);
}

static void on_dyld_image_added(const struct mach_header *mh, intptr_t slide) {
    (void)mh;
    (void)slide;
    install_all_hooks_if_ready();
}

static void wipe_volatile_and_shader_prewarm_prefs(void) {
    CFStringRef dom = CFSTR("com.apple.cameracapture.volatile");
    CFStringRef users[2] = {kCFPreferencesCurrentUser, kCFPreferencesAnyUser};
    CFStringRef hosts[2] = {kCFPreferencesAnyHost, kCFPreferencesCurrentHost};
    for (int u = 0; u < 2; ++u) {
        for (int h = 0; h < 2; ++h) {
            CFArrayRef keys = CFPreferencesCopyKeyList(dom, users[u], hosts[h]);
            if (keys && CFArrayGetCount(keys) > 0) {
                CFPreferencesSetMultiple(NULL, keys, dom, users[u], hosts[h]);
                CFPreferencesSynchronize(dom, users[u], hosts[h]);
            }
            if (keys) CFRelease(keys);
        }
    }
    (void)unlink("/private/var/mobile/Library/Preferences/com.apple.cameracapture.volatile.plist");
    (void)unlink("/private/var/root/Library/Preferences/com.apple.cameracapture.volatile.plist");

    int32_t zeroVal = 0;
    CFNumberRef zeroNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zeroVal);
    if (zeroNum) {
        CFPreferencesSetValue(
            CFSTR("preload_shaders_mask"), zeroNum, CFSTR("com.apple.coremedia"),
            kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFPreferencesSynchronize(
            CFSTR("com.apple.coremedia"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFRelease(zeroNum);
    }
}

static void *startup_codec_probe_thread(void *arg) {
    (void)arg;
    usleep(300000u);
    qcam_register_sw_video_encoders();
    return NULL;
}

__attribute__((constructor))
static void qcam_bridge_init(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "cameracaptured") != 0) return;

    (void)qcam_iokit_open(2000);
    wipe_volatile_and_shader_prewarm_prefs();
    install_all_hooks_if_ready();
    _dyld_register_func_for_add_image(on_dyld_image_added);

    pthread_t th = NULL;
    if (pthread_create(&th, NULL, startup_codec_probe_thread, NULL) == 0) {
        pthread_detach(th);
    }
}
