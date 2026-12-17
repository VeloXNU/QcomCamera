/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Constructor entrypoint installing CMCapture hooks, SDOF/Style guards, BGRA preview conversion, and crash diagnostics. */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <ptrauth.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include <initializer_list>

#include "CmCaptureVtables.h"
#include "QCamIokitClient.h"

namespace {

static pthread_mutex_t gVendorLock = PTHREAD_MUTEX_INITIALIZER;
static id gVendorInstance = nil;
static pthread_mutex_t gHookLock = PTHREAD_MUTEX_INITIALIZER;
static bool gHooked = false;
static bool gNbFcPatched = false;
static bool gMpsPatched = false;
static bool gSdofPatched = false;
static bool gCcPortraitPatched = false;
static std::atomic<bool> gMscsnCfgSeen{false};
static std::atomic<bool> gBwgraphCommitOk{false};

static void log_backtrace_raw(const char *tag);

static IMP gOrigBackingsInit = nullptr;
static IMP gOrigMscsnCfg = nullptr;
static IMP gOrigFmtResolve = nullptr;
static IMP gOrigFmtResolve2 = nullptr;
static IMP gOrigConnResolve = nullptr;
static IMP gOrigBwgraphAddNode = nullptr;
static IMP gOrigBwgraphConnect = nullptr;
static IMP gOrigBwgraphCommit = nullptr;
static IMP gOrigBwgraphStart = nullptr;
static IMP gOrigSinkPipeInit = nullptr;
static IMP gOrigNserrInit = nullptr;
static IMP gOrigPeSetSoftIsp = nullptr;
static IMP gOrigDevRawFmt = nullptr;
static IMP gOrigNodeEmit = nullptr;
static IMP gOrigIqRender = nullptr;
static IMP gOrigPtnSetFmt = nullptr;
static IMP gOrigPtnRender = nullptr;
static IMP gOrigBundleLoad = nullptr;
static IMP gOrigBundleLoadErr = nullptr;

static pthread_mutex_t gBgPoolLock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef gIqBgraPool = nullptr;
static uint32_t gIqBgraW = 0;
static uint32_t gIqBgraH = 0;

static void hook_inst(Class cls, const char *selName, IMP imp, IMP *origOut) {
    if (!cls) return;
    Method m = class_getInstanceMethod(cls, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, imp);
}

static void hook_cls(Class cls, const char *selName, IMP imp, IMP *origOut) {
    if (!cls) return;
    Method m = class_getClassMethod(cls, sel_registerName(selName));
    if (!m) return;
    if (origOut) *origOut = method_getImplementation(m);
    method_setImplementation(m, imp);
}

/* ---------- Vendor & Format/Pipeline Hooks ---------- */

static id create_vendor_instance(Class cls) {
    pthread_mutex_lock(&gVendorLock);
    if (!gVendorInstance) {
        id inst = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
            reinterpret_cast<id>(cls), sel_registerName("alloc"));
        SEL s3 = sel_registerName("initWithDefaultDeviceCreateFunction:cmioExtensionDeviceCreateFunction:cmioDiscoverySession:");
        SEL s2 = sel_registerName("initWithDefaultDeviceCreateFunction:");
        SEL s1 = sel_registerName("initWithDeviceCreateFunction:");
        if ([inst respondsToSelector:s3]) {
            gVendorInstance = reinterpret_cast<id (*)(id, SEL, void *, void *, id)>(objc_msgSend)(
                inst, s3, reinterpret_cast<void *>(&qcam_device_create), nullptr, nil);
        } else if ([inst respondsToSelector:s2]) {
            gVendorInstance = reinterpret_cast<id (*)(id, SEL, void *)>(objc_msgSend)(
                inst, s2, reinterpret_cast<void *>(&qcam_device_create));
        } else if ([inst respondsToSelector:s1]) {
            gVendorInstance = reinterpret_cast<id (*)(id, SEL, void *)>(objc_msgSend)(
                inst, s1, reinterpret_cast<void *>(&qcam_device_create));
        }
        (void)qcam_iokit_open(5000);
        qcam_log("VENDOR_READY ok=%d", gVendorInstance ? 1 : 0);
    }
    id out = gVendorInstance;
    pthread_mutex_unlock(&gVendorLock);
    return out;
}

static id hooked_shared_vendor(id self, SEL _cmd) {
    (void)_cmd;
    return create_vendor_instance(reinterpret_cast<Class>(self));
}

static id hooked_shared_vendor_with_fn(id self, SEL _cmd, void *fn) {
    (void)_cmd;
    (void)fn;
    return create_vendor_instance(reinterpret_cast<Class>(self));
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
    NSMutableDictionary *cs = nil;
    id useCommon = commonSettings;
    if ([commonSettings isKindOfClass:[NSDictionary class]]) {
        cs = [(NSDictionary *)commonSettings mutableCopy];
        [cs setObject:@NO forKey:@"softISPSupported"];
        for (id k in [(NSDictionary *)commonSettings allKeys]) {
            if (![k isKindOfClass:[NSString class]]) continue;
            const char *ks = [(NSString *)k UTF8String];
            if (!ks) continue;
            if (strstr(ks, "Style") || strstr(ks, "style") || strstr(ks, "SDOF") ||
                strstr(ks, "Depth") || strstr(ks, "Portrait") || strstr(ks, "Fusion") ||
                strstr(ks, "Raw") || strstr(ks, "RAW") || strstr(ks, "SoftISP")) {
                id val = [(NSDictionary *)commonSettings objectForKey:k];
                if ([val isKindOfClass:[NSNumber class]]) {
                    [cs setObject:@NO forKey:k];
                }
            }
        }
        useCommon = cs;
    }
    id ret = gOrigBackingsInit
        ? reinterpret_cast<id (*)(id, SEL, id, id)>(gOrigBackingsInit)(self, _cmd, dicts, useCommon)
        : nil;
    if (cs) [cs release];
    return ret;
}

static void hooked_pe_set_softisp(id self, SEL _cmd, BOOL val) {
    (void)val;
    if (gOrigPeSetSoftIsp) {
        reinterpret_cast<void (*)(id, SEL, BOOL)>(gOrigPeSetSoftIsp)(self, _cmd, NO);
    }
}

static uint32_t hooked_dev_raw_fmt(id self, SEL _cmd) {
    uint32_t fmt = gOrigDevRawFmt
        ? reinterpret_cast<uint32_t (*)(id, SEL)>(gOrigDevRawFmt)(self, _cmd)
        : 0u;
    return (fmt == 0u) ? 0x62786338u : fmt; /* 'bxc8' */
}

static int cfg_bool_prop(id obj, const char *selName) {
    if (!obj) return -1;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return -1;
    return reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(obj, s) ? 1 : 0;
}

static uint32_t cfg_u32_prop(id obj, const char *selName) {
    if (!obj) return 0u;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return 0u;
    return reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(obj, s);
}

static const char *ivar_cstr(id obj, const char *name) {
    if (!obj) return "-";
    Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
    if (!iv) return "?";
    id v = object_getIvar(obj, iv);
    if ([v isKindOfClass:[NSString class]]) {
        const char *s = [(NSString *)v UTF8String];
        return s ? s : "-";
    }
    return v ? "obj" : "nil";
}

static int hooked_mscsn_cfg(id self, SEL _cmd, id cfg) {
    static std::atomic<int> cfgInLogCnt{0};
    if (cfgInLogCnt.fetch_add(1) < 10) {
        qcam_log("MSCSN_CFG_IN fmt=%u prev=%d vid=%d fwStill=%d raw=%d sraw=%d soft=%d gdc=%d/%d/%d",
                 cfg_u32_prop(cfg, "formatIndex"),
                 cfg_bool_prop(cfg, "previewOutputEnabled"),
                 cfg_bool_prop(cfg, "videoCaptureOutputEnabled"),
                 cfg_bool_prop(cfg, "usesFirmwareStillImageOutput"),
                 cfg_bool_prop(cfg, "sensorRawOutputEnabled"),
                 cfg_bool_prop(cfg, "sensorRawStillImageOutputEnabled"),
                 cfg_bool_prop(cfg, "configureForSoftISPSupport"),
                 cfg_bool_prop(cfg, "geometricDistortionCorrectionOnPreviewOutputEnabled"),
                 cfg_bool_prop(cfg, "geometricDistortionCorrectionOnVideoCaptureOutputEnabled"),
                 cfg_bool_prop(cfg, "geometricDistortionCorrectionOnStillImageOutputEnabled"));
    }
    static std::atomic<int> cfgLogCnt{0};
    int rc = gOrigMscsnCfg
        ? reinterpret_cast<int (*)(id, SEL, id)>(gOrigMscsnCfg)(self, _cmd, cfg)
        : -12780;
    if (rc != 0 && cfg) {
        struct FlagSetter {
            const char *getter;
            const char *setter;
        };
        static const FlagSetter kCleanFlags[] = {
            {"sensorRawStillImageOutputEnabled", "setSensorRawStillImageOutputEnabled:"},
            {"geometricDistortionCorrectionOnPreviewOutputEnabled", "setGeometricDistortionCorrectionOnPreviewOutputEnabled:"},
            {"geometricDistortionCorrectionOnVideoCaptureOutputEnabled", "setGeometricDistortionCorrectionOnVideoCaptureOutputEnabled:"},
            {"geometricDistortionCorrectionOnStillImageOutputEnabled", "setGeometricDistortionCorrectionOnStillImageOutputEnabled:"},
            {"geometricDistortionCorrectionSupported", "setGeometricDistortionCorrectionSupported:"},
        };
        bool cleared = false;
        for (const auto &fs : kCleanFlags) {
            if (cfg_bool_prop(cfg, fs.getter) == 1) {
                SEL s = sel_registerName(fs.setter);
                if ([cfg respondsToSelector:s]) {
                    reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(cfg, s, NO);
                    cleared = true;
                }
            }
        }
        if (cleared) {
            rc = gOrigMscsnCfg
                ? reinterpret_cast<int (*)(id, SEL, id)>(gOrigMscsnCfg)(self, _cmd, cfg)
                : -12780;
            static std::atomic<int> retryCnt{0};
            if (retryCnt.fetch_add(1) < 8) {
                qcam_log("MSCSN_CFG_RETRY_CLEAN rc=%d", rc);
            }
        }
    }
    if (rc != 0) {
        static std::atomic<int> idsCnt{0};
        if (idsCnt.fetch_add(1) < 3) {
            qcam_log("MSCSN_CFG_IDS prev=%s vid=%s still=%s sraw=%s raw=%s",
                     ivar_cstr(self, "_previewStreamOutputID"),
                     ivar_cstr(self, "_videoCaptureStreamOutputID"),
                     ivar_cstr(self, "_stillImageStreamOutputID"),
                     ivar_cstr(self, "_stillImageSensorRawStreamOutputID"),
                     ivar_cstr(self, "_sensorRawStreamOutputID"));
        }
    }
    if (rc == 0) {
        gMscsnCfgSeen.store(true);
        qcam_notify_mscsn_node((__bridge void *)self);
    }
    int n = cfgLogCnt.fetch_add(1);
    if ((n < 12 || rc != 0) && n < 24) {
        qcam_log("MSCSN_CFG rc=%d", rc);
    }
    return rc;
}

static BOOL hooked_bwgraph_add_node(id self, SEL _cmd, id node, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = gOrigBwgraphAddNode
        ? reinterpret_cast<BOOL (*)(id, SEL, id, NSError **)>(gOrigBwgraphAddNode)(self, _cmd, node, ep)
        : NO;
    if (gMscsnCfgSeen.load() && !gBwgraphCommitOk.load()) {
        static std::atomic<int> cnt{0};
        int n = cnt.fetch_add(1);
        if (n < 20 || !ok) {
            const char *cls = node ? class_getName(object_getClass(node)) : "nil";
            qcam_log("BWGRAPH_ADD[%d] cls=%s ok=%d err=%ld",
                     n, cls ? cls : "?", ok ? 1 : 0, *ep ? static_cast<long>([*ep code]) : 0L);
        }
    }
    return ok;
}

static BOOL hooked_bwgraph_connect(id self, SEL _cmd, id out, id in, id stage) {
    BOOL ok = gOrigBwgraphConnect
        ? reinterpret_cast<BOOL (*)(id, SEL, id, id, id)>(gOrigBwgraphConnect)(self, _cmd, out, in, stage)
        : NO;
    if (!ok && gMscsnCfgSeen.load() && !gBwgraphCommitOk.load()) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 12) {
            id on = (out && [out respondsToSelector:@selector(node)])
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, @selector(node)) : nil;
            id inn = (in && [in respondsToSelector:@selector(node)])
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(in, @selector(node)) : nil;
            qcam_log("BWGRAPH_CONN_FAIL %s -> %s",
                     on ? class_getName(object_getClass(on)) : "nil",
                     inn ? class_getName(object_getClass(inn)) : "nil");
        }
    }
    return ok;
}

static id hooked_sink_pipe_init(id self, SEL _cmd, id graph, id name, id sinkID) {
    id ret = gOrigSinkPipeInit
        ? reinterpret_cast<id (*)(id, SEL, id, id, id)>(gOrigSinkPipeInit)(self, _cmd, graph, name, sinkID)
        : nil;
    if (gMscsnCfgSeen.load() && !gBwgraphCommitOk.load()) {
        static std::atomic<int> cnt{0};
        int n = cnt.fetch_add(1);
        if (n < 12 || !ret) {
            const char *cls = self ? class_getName(object_getClass(self)) : "nil";
            const char *ns = [name isKindOfClass:[NSString class]] ? [(NSString *)name UTF8String] : "-";
            const char *sid = [sinkID isKindOfClass:[NSString class]] ? [(NSString *)sinkID UTF8String] : "-";
            qcam_log("SINK_PIPE[%d] cls=%s name=%s sid=%s ok=%d",
                     n, cls ? cls : "?", ns ? ns : "-", sid ? sid : "-", ret ? 1 : 0);
        }
    }
    return ret;
}

static id hooked_nserr_init(id self, SEL _cmd, id domain, long code, id userInfo) {
    id ret = gOrigNserrInit
        ? reinterpret_cast<id (*)(id, SEL, id, long, id)>(gOrigNserrInit)(self, _cmd, domain, code, userInfo)
        : nil;
    (void)userInfo;
    if (gMscsnCfgSeen.load() && !gBwgraphCommitOk.load()) {
        const char *ds = [domain isKindOfClass:[NSString class]] ? [(NSString *)domain UTF8String] : "-";
        if (ds && strncmp(ds, "com.metal2adreno", 16) != 0) {
            static std::atomic<int> cnt{0};
            int n = cnt.fetch_add(1);
            if (n < 12) {
                qcam_log("NSERR[%d] dom=%s code=%ld", n, ds, code);
            }
            if (n == 0) {
                log_backtrace_raw("NSERR_BT");
            }
        }
    }
    return ret;
}

static BOOL hooked_conn_resolve(id self, SEL _cmd) {
    BOOL ok = gOrigConnResolve
        ? reinterpret_cast<BOOL (*)(id, SEL)>(gOrigConnResolve)(self, _cmd)
        : NO;
    if (!ok) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 6) {
            id out = [self respondsToSelector:@selector(output)]
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(output)) : nil;
            id in = [self respondsToSelector:@selector(input)]
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(input)) : nil;
            id on = (out && [out respondsToSelector:@selector(node)])
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, @selector(node)) : nil;
            id inn = (in && [in respondsToSelector:@selector(node)])
                ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(in, @selector(node)) : nil;
            qcam_log("CONN_FMT_FAIL %s -> %s",
                     on ? class_getName(object_getClass(on)) : "nil",
                     inn ? class_getName(object_getClass(inn)) : "nil");
        }
    }
    return ok;
}

static BOOL hooked_bwgraph_commit(id self, SEL _cmd, int64_t cfgId, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = gOrigBwgraphCommit
        ? reinterpret_cast<BOOL (*)(id, SEL, int64_t, NSError **)>(gOrigBwgraphCommit)(self, _cmd, cfgId, ep)
        : NO;
    if (ok) {
        gBwgraphCommitOk.store(true);
    }
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 12 || !ok) {
        qcam_log("BWGRAPH_COMMIT id=%lld ok=%d err=%ld",
                 static_cast<long long>(cfgId), ok ? 1 : 0, *ep ? static_cast<long>([*ep code]) : 0L);
    }
    return ok;
}

static BOOL hooked_bwgraph_start(id self, SEL _cmd, NSError **errOut) {
    NSError *err = nil;
    NSError **ep = errOut ? errOut : &err;
    BOOL ok = gOrigBwgraphStart
        ? reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(gOrigBwgraphStart)(self, _cmd, ep)
        : NO;
    static std::atomic<int> cnt{0};
    if (cnt.fetch_add(1) < 12 || !ok) {
        qcam_log("BWGRAPH_START ok=%d err=%ld", ok ? 1 : 0, *ep ? static_cast<long>([*ep code]) : 0L);
    }
    return ok;
}

static void strip_lossy_formats_in_reqs(id reqs) {
    if (![reqs isKindOfClass:[NSArray class]]) return;
    SEL getSel = sel_registerName("supportedPixelFormats");
    SEL setSel = sel_registerName("setSupportedPixelFormats:");
    for (id r in (NSArray *)reqs) {
        if (![r respondsToSelector:getSel] || ![r respondsToSelector:setSel]) continue;
        id fmts = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(r, getSel);
        if (![fmts isKindOfClass:[NSArray class]] || [(NSArray *)fmts count] <= 1) continue;
        NSMutableArray *clean = [NSMutableArray array];
        bool stripped = false;
        for (id f in (NSArray *)fmts) {
            if ([f isKindOfClass:[NSNumber class]]) {
                uint8_t b0 = static_cast<uint8_t>([(NSNumber *)f unsignedIntValue] >> 24);
                if (b0 == '-' || b0 == '&') {
                    stripped = true;
                    continue;
                }
            }
            [clean addObject:f];
        }
        if (stripped && [clean count] > 0) {
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(r, setSel, clean);
        }
    }
}

static id hooked_fmt_resolve(id self, SEL _cmd, id reqs) {
    strip_lossy_formats_in_reqs(reqs);
    return gOrigFmtResolve
        ? reinterpret_cast<id (*)(id, SEL, id)>(gOrigFmtResolve)(self, _cmd, reqs)
        : nil;
}

static id hooked_fmt_resolve2(id self, SEL _cmd, id reqs, BOOL printErrs) {
    strip_lossy_formats_in_reqs(reqs);
    return gOrigFmtResolve2
        ? reinterpret_cast<id (*)(id, SEL, id, BOOL)>(gOrigFmtResolve2)(self, _cmd, reqs, printErrs)
        : nil;
}

static void hooked_node_emit(id self, SEL _cmd, id sbuf) {
    if (!sbuf) return;
    id node = [self respondsToSelector:@selector(node)]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(node))
        : nil;
    const char *cn = node ? class_getName(object_getClass(node)) : nullptr;
    if (cn && strcmp(cn, "BWFileCoordinatorNode") == 0) {
        qcam_notify_fcoord_emitted_video();
    } else if (cn && strcmp(cn, "BWMultiStreamCameraSourceNode") == 0) {
        id nmObj = [self respondsToSelector:@selector(name)]
            ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(name))
            : nil;
        const char *onm = [nmObj isKindOfClass:[NSString class]] ? [(NSString *)nmObj UTF8String] : nullptr;
        if (!onm || strstr(onm, "VideoCapture") == nullptr) {
            qcam_notify_still_emitted();
        }
    }
    if (gOrigNodeEmit) {
        reinterpret_cast<void (*)(id, SEL, id)>(gOrigNodeEmit)(self, _cmd, sbuf);
    }
}

/* ---------- ImageQueue NV12 -> BGRA Preview Conversion ---------- */

static CVPixelBufferRef nv12_to_bgra_surface(CVPixelBufferRef srcPb) {
    if (!srcPb) return nullptr;
    OSType pf = CVPixelBufferGetPixelFormatType(srcPb);
    if (pf != '420f' && pf != '420v' &&
        pf != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
        pf != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        return nullptr;
    }
    uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPb));
    uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPb));
    if (w < 16u || h < 16u || w > 4096u) return nullptr;

    pthread_mutex_lock(&gBgPoolLock);
    if (!gIqBgraPool || gIqBgraW != w || gIqBgraH != h) {
        if (gIqBgraPool) {
            CVPixelBufferPoolRelease(gIqBgraPool);
            gIqBgraPool = nullptr;
        }
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferWidthKey : @(w),
            (__bridge NSString *)kCVPixelBufferHeightKey : @(h),
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{},
        };
        CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, (__bridge CFDictionaryRef)attrs, &gIqBgraPool);
        gIqBgraW = w;
        gIqBgraH = h;
    }
    CVPixelBufferRef dstPb = nullptr;
    if (gIqBgraPool) {
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, gIqBgraPool, &dstPb);
    }
    pthread_mutex_unlock(&gBgPoolLock);
    if (!dstPb) return nullptr;

    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
        if (CVPixelBufferLockBaseAddress(dstPb, 0) == kCVReturnSuccess) {
            const uint8_t *yBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 0));
            const uint8_t *uvBase = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 1));
            size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0);
            size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1);
            uint8_t *bgraBase = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(dstPb));
            size_t bgraStride = CVPixelBufferGetBytesPerRow(dstPb);
            if (yBase && uvBase && bgraBase) {
                uint8_t *yRow0 = static_cast<uint8_t *>(malloc(w));
                uint8_t *yRow1 = static_cast<uint8_t *>(malloc(w));
                uint8_t *uvRow = static_cast<uint8_t *>(malloc(w));
                if (yRow0 && yRow1 && uvRow) {
                    for (uint32_t y = 0; y + 1u < h; y += 2u) {
                        memcpy(yRow0, yBase + static_cast<size_t>(y) * yStride, w);
                        memcpy(yRow1, yBase + static_cast<size_t>(y + 1u) * yStride, w);
                        memcpy(uvRow, uvBase + static_cast<size_t>(y >> 1) * uvStride, w);
                        uint8_t *d0 = bgraBase + static_cast<size_t>(y) * bgraStride;
                        uint8_t *d1 = bgraBase + static_cast<size_t>(y + 1u) * bgraStride;
                        for (uint32_t x = 0; x + 1u < w; x += 2u) {
                            int U = static_cast<int>(uvRow[x]) - 128;
                            int V = static_cast<int>(uvRow[x + 1u]) - 128;
                            int rv = (359 * V) >> 8;
                            int guv = (88 * U + 183 * V) >> 8;
                            int bu = (454 * U) >> 8;
                            auto write_px = [&](uint8_t *p, int Y) {
                                int B = Y + bu;
                                int G = Y - guv;
                                int R = Y + rv;
                                p[0] = static_cast<uint8_t>(B < 0 ? 0 : (B > 255 ? 255 : B));
                                p[1] = static_cast<uint8_t>(G < 0 ? 0 : (G > 255 ? 255 : G));
                                p[2] = static_cast<uint8_t>(R < 0 ? 0 : (R > 255 ? 255 : R));
                                p[3] = 255u;
                            };
                            write_px(d0 + x * 4u, static_cast<int>(yRow0[x]));
                            write_px(d0 + (x + 1u) * 4u, static_cast<int>(yRow0[x + 1u]));
                            write_px(d1 + x * 4u, static_cast<int>(yRow1[x]));
                            write_px(d1 + (x + 1u) * 4u, static_cast<int>(yRow1[x + 1u]));
                        }
                    }
                }
                free(uvRow);
                free(yRow1);
                free(yRow0);
            }
            CVPixelBufferUnlockBaseAddress(dstPb, 0);
        }
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
    }
    CVBufferSetAttachment(dstPb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(dstPb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    return dstPb;
}

static void hooked_iq_render(id self, SEL _cmd, id sbuf, id input) {
    static std::atomic<uint64_t> cnt{0};
    uint64_t n = cnt.fetch_add(1) + 1u;
    CMSampleBufferRef sb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef pb = sb ? CMSampleBufferGetImageBuffer(sb) : nullptr;
    CMSampleBufferRef bgraSb = nullptr;

    if (pb) {
        CVPixelBufferRef bgraPb = nv12_to_bgra_surface(pb);
        if (bgraPb) {
            CMVideoFormatDescriptionRef fdesc = nullptr;
            if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, bgraPb, &fdesc) == 0 && fdesc) {
                CMSampleTimingInfo ti = kCMTimingInfoInvalid;
                CMSampleBufferGetSampleTimingInfo(sb, 0, &ti);
                ti.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
                CMSampleBufferCreateForImageBuffer(
                    kCFAllocatorDefault, bgraPb, true, nullptr, nullptr, fdesc, &ti, &bgraSb);
                CFRelease(fdesc);
            }
            CVPixelBufferRelease(bgraPb);
            if (bgraSb) {
                CMPropagateAttachments(sb, bgraSb);
                sb = bgraSb;
                pb = CMSampleBufferGetImageBuffer(sb);
            }
        }
    }

    if (n == 1 || (n % 60) == 0) {
        uint32_t pbY = 0;
        if (pb && CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            uint32_t w = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
            uint32_t h = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
            const uint8_t *yp = static_cast<const uint8_t *>(
                CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBaseAddressOfPlane(pb, 0)
                                          : CVPixelBufferGetBaseAddress(pb));
            size_t ys = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
                                                  : CVPixelBufferGetBytesPerRow(pb);
            if (yp && w > 0 && h > 0) {
                const uint8_t *row = yp + (h / 2u) * ys;
                uint64_t sum = 0, samples = 0;
                uint32_t step = CVPixelBufferIsPlanar(pb) ? 4u : 16u;
                uint32_t bpp = CVPixelBufferIsPlanar(pb) ? 1u : 4u;
                for (uint32_t x = 0; x < w * bpp; x += step) {
                    sum += row[x];
                    ++samples;
                }
                pbY = samples ? static_cast<uint32_t>(sum / samples) : 0u;
            }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        qcam_log("IQ_RENDER count=%llu %ux%u fmt=0x%08x pbY=%u",
                 static_cast<unsigned long long>(n),
                 pb ? static_cast<unsigned>(CVPixelBufferGetWidth(pb)) : 0u,
                 pb ? static_cast<unsigned>(CVPixelBufferGetHeight(pb)) : 0u,
                 pb ? static_cast<unsigned>(CVPixelBufferGetPixelFormatType(pb)) : 0u,
                 pbY);
    }
    if (gOrigIqRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigIqRender)(
            self, _cmd, bgraSb ? (__bridge id)bgraSb : sbuf, input);
    }
    if (bgraSb) CFRelease(bgraSb);
}

/* ---------- BWPixelTransferNode CPU NV12 Scale / Rotate ---------- */

static void scale_or_rotate_nv12(CVPixelBufferRef srcPb, CVPixelBufferRef dstPb) {
    if (!srcPb || !dstPb) return;
    if (CVPixelBufferLockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;
    if (CVPixelBufferLockBaseAddress(dstPb, 0) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
        return;
    }

    uint32_t sw = static_cast<uint32_t>(CVPixelBufferGetWidth(srcPb));
    uint32_t sh = static_cast<uint32_t>(CVPixelBufferGetHeight(srcPb));
    uint32_t dw = static_cast<uint32_t>(CVPixelBufferGetWidth(dstPb));
    uint32_t dh = static_cast<uint32_t>(CVPixelBufferGetHeight(dstPb));
    const uint8_t *sy = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 0));
    const uint8_t *suv = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(srcPb, 1));
    uint32_t syS = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(srcPb, 0));
    uint32_t suvS = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(srcPb, 1));
    uint8_t *dy = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPb, 0));
    uint8_t *duv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(dstPb, 1));
    uint32_t dyS = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(dstPb, 0));
    uint32_t duvS = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(dstPb, 1));

    if (sy && suv && dy && duv && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
        bool rot90 = (sw > sh && dh > dw);
        if (rot90) {
            uint32_t xStep = (sh << 16) / dw;
            uint32_t yStep = (sw << 16) / dh;
            for (uint32_t y = 0; y < dh; ++y) {
                uint32_t sx = (y * yStep) >> 16;
                if (sx >= sw) sx = sw - 1u;
                uint8_t *drow = dy + static_cast<size_t>(y) * dyS;
                uint32_t acc = 0;
                for (uint32_t x = 0; x < dw; ++x, acc += xStep) {
                    uint32_t syOff = acc >> 16;
                    uint32_t syIdx = (syOff < sh) ? (sh - 1u - syOff) : 0u;
                    drow[x] = sy[static_cast<size_t>(syIdx) * syS + sx];
                }
            }
            uint32_t cw = dw >> 1, ch = dh >> 1;
            uint32_t scw = sw >> 1, sch = sh >> 1;
            uint32_t cxStep = (sch << 16) / (cw ? cw : 1u);
            uint32_t cyStep = (scw << 16) / (ch ? ch : 1u);
            for (uint32_t y = 0; y < ch; ++y) {
                uint32_t sx = (y * cyStep) >> 16;
                if (sx >= scw) sx = scw - 1u;
                uint16_t *drow = reinterpret_cast<uint16_t *>(duv + static_cast<size_t>(y) * duvS);
                uint32_t acc = 0;
                for (uint32_t x = 0; x < cw; ++x, acc += cxStep) {
                    uint32_t syOff = acc >> 16;
                    uint32_t syIdx = (syOff < sch) ? (sch - 1u - syOff) : 0u;
                    const uint16_t *srow = reinterpret_cast<const uint16_t *>(
                        suv + static_cast<size_t>(syIdx) * suvS);
                    drow[x] = srow[sx];
                }
            }
        } else {
            uint32_t xStep = (sw << 16) / dw;
            uint32_t yStep = (sh << 16) / dh;
            for (uint32_t y = 0; y < dh; ++y) {
                uint32_t syIdx = (y * yStep) >> 16;
                if (syIdx >= sh) syIdx = sh - 1u;
                const uint8_t *srow = sy + static_cast<size_t>(syIdx) * syS;
                uint8_t *drow = dy + static_cast<size_t>(y) * dyS;
                uint32_t sx = 0;
                for (uint32_t x = 0; x < dw; ++x, sx += xStep) {
                    drow[x] = srow[sx >> 16];
                }
            }
            uint32_t cw = dw >> 1, ch = dh >> 1;
            uint32_t scw = sw >> 1, sch = sh >> 1;
            uint32_t cxStep = (scw << 16) / (cw ? cw : 1u);
            uint32_t cyStep = (sch << 16) / (ch ? ch : 1u);
            for (uint32_t y = 0; y < ch; ++y) {
                uint32_t syIdx = (y * cyStep) >> 16;
                if (syIdx >= sch) syIdx = sch - 1u;
                const uint16_t *srow = reinterpret_cast<const uint16_t *>(
                    suv + static_cast<size_t>(syIdx) * suvS);
                uint16_t *drow = reinterpret_cast<uint16_t *>(duv + static_cast<size_t>(y) * duvS);
                uint32_t sx = 0;
                for (uint32_t x = 0; x < cw; ++x, sx += cxStep) {
                    drow[x] = srow[sx >> 16];
                }
            }
        }
    }

    CVPixelBufferUnlockBaseAddress(dstPb, 0);
    CVPixelBufferUnlockBaseAddress(srcPb, kCVPixelBufferLock_ReadOnly);
}

static void hooked_ptn_set_fmt(id self, SEL _cmd, uint32_t fmt) {
    if (fmt != '420f' && fmt != '420v' && fmt != 'BGRA' && fmt != 0) {
        static std::atomic<int> cnt{0};
        if (cnt.fetch_add(1) < 6) {
            qcam_log("PTN_FMT_CLAMP 0x%08x -> 0x34323066", static_cast<unsigned>(fmt));
        }
        fmt = '420f';
    }
    if (gOrigPtnSetFmt) {
        reinterpret_cast<void (*)(id, SEL, uint32_t)>(gOrigPtnSetFmt)(self, _cmd, fmt);
    }
}

static void hooked_ptn_render(id self, SEL _cmd, id sbuf, id input) {
    if (!sbuf) {
        if (gOrigPtnRender) {
            reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPtnRender)(self, _cmd, sbuf, input);
        }
        return;
    }

    id out = [self respondsToSelector:@selector(output)]
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(self, @selector(output))
        : nil;
    CMSampleBufferRef inSb = reinterpret_cast<CMSampleBufferRef>(sbuf);
    CVImageBufferRef inPb = CMSampleBufferGetImageBuffer(inSb);
    OSType inFmt = inPb ? CVPixelBufferGetPixelFormatType(inPb) : 0;
    id vf = (out && [out respondsToSelector:sel_registerName("videoFormat")])
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(out, sel_registerName("videoFormat"))
        : nil;
    uint32_t outW = (vf && [vf respondsToSelector:sel_registerName("width")])
        ? static_cast<uint32_t>(reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(
              vf, sel_registerName("width")))
        : 0u;
    uint32_t outH = (vf && [vf respondsToSelector:sel_registerName("height")])
        ? static_cast<uint32_t>(reinterpret_cast<unsigned long (*)(id, SEL)>(objc_msgSend)(
              vf, sel_registerName("height")))
        : 0u;
    uint32_t outFmt = (vf && [vf respondsToSelector:sel_registerName("pixelFormat")])
        ? reinterpret_cast<uint32_t (*)(id, SEL)>(objc_msgSend)(
              vf, sel_registerName("pixelFormat"))
        : 0u;

    if (out && inPb && outW > 0u && outH > 0u &&
        (inFmt == '420f' || inFmt == '420v') &&
        (outFmt == '420f' || outFmt == '420v' || outFmt == 0u)) {
        id pool = [out respondsToSelector:sel_registerName("livePixelBufferPool")]
            ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
                  out, sel_registerName("livePixelBufferPool"))
            : nil;
        static std::atomic<int> bpCnt{0};
        int n = bpCnt.fetch_add(1);
        if (n < 8) {
            qcam_log("PTN_SW[%d] in=%ux%u(0x%08x) out=%ux%u(0x%08x) pool=%d", n,
                     static_cast<unsigned>(CVPixelBufferGetWidth(inPb)),
                     static_cast<unsigned>(CVPixelBufferGetHeight(inPb)),
                     static_cast<unsigned>(inFmt), outW, outH,
                     static_cast<unsigned>(outFmt), pool ? 1 : 0);
        }

        CVPixelBufferRef outPb = nullptr;
        if (pool && [pool respondsToSelector:sel_registerName("newPixelBuffer")]) {
            outPb = reinterpret_cast<CVPixelBufferRef (*)(id, SEL)>(objc_msgSend)(
                pool, sel_registerName("newPixelBuffer"));
            if (outPb) {
                OSType pf = CVPixelBufferGetPixelFormatType(outPb);
                if (pf != '420f' && pf != '420v') {
                    CVPixelBufferRelease(outPb);
                    outPb = nullptr;
                }
            }
        }
        if (!outPb) {
            CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks,
                &kCFTypeDictionaryValueCallBacks);
            CFDictionaryRef emptyIo = CFDictionaryCreate(
                kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                &kCFTypeDictionaryValueCallBacks);
            if (attrs && emptyIo) {
                CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, emptyIo);
                CVPixelBufferCreate(kCFAllocatorDefault, outW, outH, outFmt ? outFmt : '420f',
                                    attrs, &outPb);
            }
            if (emptyIo) CFRelease(emptyIo);
            if (attrs) CFRelease(attrs);
        }

        if (outPb) {
            scale_or_rotate_nv12(inPb, outPb);
            CVBufferPropagateAttachments(inPb, outPb);
            CMVideoFormatDescriptionRef fdesc = nullptr;
            CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, outPb, &fdesc);
            CMSampleTimingInfo timing = kCMTimingInfoInvalid;
            CMSampleBufferGetSampleTimingInfo(inSb, 0, &timing);
            if (CMTIME_IS_INVALID(timing.presentationTimeStamp)) {
                timing.presentationTimeStamp = CMClockGetTime(CMClockGetHostTimeClock());
            }
            CMSampleBufferRef emitSb = nullptr;
            if (fdesc) {
                CMSampleBufferCreateReadyWithImageBuffer(
                    kCFAllocatorDefault, outPb, fdesc, &timing, &emitSb);
                CFRelease(fdesc);
            }
            CVPixelBufferRelease(outPb);
            if (emitSb) {
                CMPropagateAttachments(inSb, emitSb);
                reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                    out, sel_registerName("emitSampleBuffer:"), (__bridge id)emitSb);
                CFRelease(emitSb);
                return;
            }
        }
    }

    if (gOrigPtnRender) {
        reinterpret_cast<void (*)(id, SEL, id, id)>(gOrigPtnRender)(self, _cmd, sbuf, input);
    }
}

/* ---------- SDOF / Portrait / MPS / Metal Shader Guards ---------- */

static void try_hook_cmcapture(void) {
    pthread_mutex_lock(&gHookLock);
    if (gHooked) {
        pthread_mutex_unlock(&gHookLock);
        return;
    }
    Class vendorCls = objc_getClass("BWFigCaptureDeviceVendor");
    if (!vendorCls) {
        pthread_mutex_unlock(&gHookLock);
        return;
    }

    hook_cls(vendorCls, "sharedCaptureDeviceVendor", reinterpret_cast<IMP>(&hooked_shared_vendor), nullptr);
    hook_cls(vendorCls, "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
             reinterpret_cast<IMP>(&hooked_shared_vendor_with_fn), nullptr);

    if (Class c = objc_getClass("FigCaptureSourceBackingsProvider")) {
        hook_inst(c, "initWithSourceInfoDictionaries:commonSettings:",
                  reinterpret_cast<IMP>(&hooked_backings_init), &gOrigBackingsInit);
    }
    if (Class c = objc_getClass("FigCapturePhotonicEngineSinkPipelineConfiguration")) {
        hook_inst(c, "setSoftISPSupported:", reinterpret_cast<IMP>(&hooked_pe_set_softisp), &gOrigPeSetSoftIsp);
    }
    if (Class c = objc_getClass("BWFigVideoCaptureDevice")) {
        hook_inst(c, "sensorRawPixelFormat", reinterpret_cast<IMP>(&hooked_dev_raw_fmt), &gOrigDevRawFmt);
    }
    if (Class c = objc_getClass("FigVideoCaptureConnectionConfiguration")) {
        hook_inst(c, "videoStabilizationMethod", reinterpret_cast<IMP>(&hooked_return_zero), nullptr);
        hook_inst(c, "activeVideoStabilizationMethod", reinterpret_cast<IMP>(&hooked_return_zero), nullptr);
    }
    if (Class c = objc_getClass("BWMultiStreamCameraSourceNode")) {
        hook_inst(c, "configure:", reinterpret_cast<IMP>(&hooked_mscsn_cfg), &gOrigMscsnCfg);
    }
    if (Class c = objc_getClass("BWVideoFormat")) {
        hook_cls(c, "formatByResolvingRequirements:",
                 reinterpret_cast<IMP>(&hooked_fmt_resolve), &gOrigFmtResolve);
        hook_cls(c, "formatByResolvingRequirements:printErrors:",
                 reinterpret_cast<IMP>(&hooked_fmt_resolve2), &gOrigFmtResolve2);
    }
    if (Class c = objc_getClass("BWNodeConnection")) {
        hook_inst(c, "resolveCommonBufferFormat",
                  reinterpret_cast<IMP>(&hooked_conn_resolve), &gOrigConnResolve);
    }
    if (Class c = objc_getClass("BWGraph")) {
        hook_inst(c, "addNode:error:",
                  reinterpret_cast<IMP>(&hooked_bwgraph_add_node), &gOrigBwgraphAddNode);
        hook_inst(c, "connectOutput:toInput:pipelineStage:",
                  reinterpret_cast<IMP>(&hooked_bwgraph_connect), &gOrigBwgraphConnect);
        hook_inst(c, "commitConfigurationWithID:error:",
                  reinterpret_cast<IMP>(&hooked_bwgraph_commit), &gOrigBwgraphCommit);
        hook_inst(c, "start:",
                  reinterpret_cast<IMP>(&hooked_bwgraph_start), &gOrigBwgraphStart);
    }
    if (Class c = objc_getClass("FigCaptureSinkPipeline")) {
        hook_inst(c, "initWithGraph:name:sinkID:",
                  reinterpret_cast<IMP>(&hooked_sink_pipe_init), &gOrigSinkPipeInit);
    }
    if (Class c = objc_getClass("NSError")) {
        hook_inst(c, "initWithDomain:code:userInfo:",
                  reinterpret_cast<IMP>(&hooked_nserr_init), &gOrigNserrInit);
    }
    if (Class c = objc_getClass("BWNodeOutput")) {
        hook_inst(c, "emitSampleBuffer:", reinterpret_cast<IMP>(&hooked_node_emit), &gOrigNodeEmit);
    }
    if (Class c = objc_getClass("BWImageQueueSinkNode")) {
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_iq_render), &gOrigIqRender);
    }
    if (Class c = objc_getClass("BWPixelTransferNode")) {
        hook_inst(c, "setOutputPixelFormat:", reinterpret_cast<IMP>(&hooked_ptn_set_fmt), &gOrigPtnSetFmt);
        hook_inst(c, "renderSampleBuffer:forInput:", reinterpret_cast<IMP>(&hooked_ptn_render), &gOrigPtnRender);
    }
    if (Class c = objc_getClass("BWCoreImageFilterRenderer")) {
        for (const char *s : {"prewarmCoreImageSDOFRenderingFilter",
                              "_prewarmCoreImagePortraitFilterV1",
                              "prewarmPortraitFilterVersion:semanticStyleFilters:"}) {
            hook_cls(c, s, reinterpret_cast<IMP>(&hooked_return_no), nullptr);
        }
    }
    if (Class c = objc_getClass("FigCaptureSourceVideoFormat")) {
        hook_inst(c, "configureForSoftISPSupport", reinterpret_cast<IMP>(&hooked_return_no), nullptr);
    }
    if (Class c = objc_getClass("FigCaptureCameraSourcePipelineConfiguration")) {
        hook_inst(c, "softISPEnabled", reinterpret_cast<IMP>(&hooked_return_no), nullptr);
    }

    qcam_install_photo_encoder_hooks();
    qcam_install_video_pipeline_hooks();
    gHooked = true;
    pthread_mutex_unlock(&gHookLock);
    qcam_log("CMCAPTURE_HOOKS_INSTALLED");
}

static void try_patch_nb_metal_compat(void) {
    pthread_mutex_lock(&gHookLock);
    if (gNbFcPatched) {
        pthread_mutex_unlock(&gHookLock);
        return;
    }
    Class fc = objc_getClass("NBFunctionConstant");
    if (!fc) {
        pthread_mutex_unlock(&gHookLock);
        return;
    }
    SEL reqSel = sel_registerName("required");
    if (!class_getInstanceMethod(fc, reqSel)) {
        class_addMethod(fc, reqSel, reinterpret_cast<IMP>(&hooked_return_no), "B@:");
    }
    gNbFcPatched = true;
    pthread_mutex_unlock(&gHookLock);
}

static void try_patch_mps_image(void) {
    if (gMpsPatched || !objc_getClass("MPSKernel")) return;
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    int hooked = 0;
    for (unsigned int ci = 0; ci < ncls; ++ci) {
        const char *img = class_getImageName(clsList[ci]);
        if (!img || !strstr(img, "MPSImage")) continue;
        unsigned int mcnt = 0;
        if (Method *ms = class_copyMethodList(clsList[ci], &mcnt)) {
            for (unsigned int i = 0; i < mcnt; ++i) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (nm && strncmp(nm, "encodeToCommandBuffer:", 22) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_noop));
                    ++hooked;
                }
            }
            free(ms);
        }
    }
    free(clsList);
    if (hooked > 0) gMpsPatched = true;
}

static void patch_image_classes_no_init(const char *substr) {
    unsigned int ncls = 0;
    Class *clsList = objc_copyClassList(&ncls);
    if (!clsList) return;
    for (unsigned int ci = 0; ci < ncls; ++ci) {
        Class cls = clsList[ci];
        const char *img = class_getImageName(cls);
        if (!img || !strstr(img, substr)) continue;
        unsigned int mcnt = 0;
        if (Method *ms = class_copyMethodList(cls, &mcnt)) {
            for (unsigned int i = 0; i < mcnt; ++i) {
                const char *nm = sel_getName(method_getName(ms[i]));
                if (!nm) continue;
                if (strncmp(nm, "init", 4) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_return_nil));
                } else if (strncmp(nm, "prewarm", 7) == 0 || strncmp(nm, "allocate", 8) == 0 ||
                           strncmp(nm, "prepare", 7) == 0 || strncmp(nm, "setup", 5) == 0 ||
                           strncmp(nm, "enableFGBlur", 12) == 0) {
                    method_setImplementation(ms[i], reinterpret_cast<IMP>(&hooked_return_zero));
                }
            }
            free(ms);
        }
        if (Class meta = object_getClass(cls)) {
            unsigned int ccnt = 0;
            if (Method *cms = class_copyMethodList(meta, &ccnt)) {
                for (unsigned int i = 0; i < ccnt; ++i) {
                    const char *nm = sel_getName(method_getName(cms[i]));
                    if (nm && strncmp(nm, "prewarm", 7) == 0) {
                        method_setImplementation(cms[i], reinterpret_cast<IMP>(&hooked_return_zero));
                    }
                }
                free(cms);
            }
        }
    }
    free(clsList);
}

static void scan_dyld_images_for_sdof(void) {
    if (gSdofPatched && gCcPortraitPatched) return;
    uint32_t cnt = _dyld_image_count();
    for (uint32_t i = 0; i < cnt; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (!gSdofPatched && strstr(name, "SDOFRendering")) {
            gSdofPatched = true;
            patch_image_classes_no_init("SDOFRendering");
        } else if (!gCcPortraitPatched && strstr(name, "CCPortrait")) {
            gCcPortraitPatched = true;
            patch_image_classes_no_init("CCPortrait");
        }
    }
}

static bool is_blocked_bundle(id self) {
    if (!self) return false;
    NSString *path = [(NSBundle *)self bundlePath];
    const char *p = path ? [path UTF8String] : nullptr;
    return p && (strstr(p, "SDOFRendering") != nullptr || strstr(p, "CCPortrait") != nullptr);
}

static BOOL hooked_bundle_load(id self, SEL _cmd) {
    if (is_blocked_bundle(self)) {
        qcam_log("BLOCKED_BUNDLE load");
        return NO;
    }
    return gOrigBundleLoad ? reinterpret_cast<BOOL (*)(id, SEL)>(gOrigBundleLoad)(self, _cmd) : NO;
}

static BOOL hooked_bundle_load_err(id self, SEL _cmd, NSError **errOut) {
    if (is_blocked_bundle(self)) {
        qcam_log("BLOCKED_BUNDLE loadErr");
        if (errOut) *errOut = [NSError errorWithDomain:@"org.veloxnu.qcom.camera" code:-1 userInfo:nil];
        return NO;
    }
    return gOrigBundleLoadErr
        ? reinterpret_cast<BOOL (*)(id, SEL, NSError **)>(gOrigBundleLoadErr)(self, _cmd, errOut)
        : NO;
}

static void wipe_volatile_and_shader_prewarm_prefs(void) {
    CFStringRef dom = CFSTR("com.apple.cameracapture.volatile");
    CFStringRef users[2] = {kCFPreferencesCurrentUser, kCFPreferencesAnyUser};
    CFStringRef hosts[2] = {kCFPreferencesAnyHost, kCFPreferencesCurrentHost};
    for (int u = 0; u < 2; ++u) {
        for (int h = 0; h < 2; ++h) {
            CFArrayRef keys = CFPreferencesCopyKeyList(dom, users[u], hosts[h]);
            if (keys && CFArrayGetCount(keys) > 0) {
                CFPreferencesSetMultiple(nullptr, keys, dom, users[u], hosts[h]);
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

static void on_dyld_image_added(const struct mach_header *mh, intptr_t slide) {
    (void)mh;
    (void)slide;
    if (!gHooked && objc_getClass("BWFigCaptureDeviceVendor")) try_hook_cmcapture();
    if (!gNbFcPatched) try_patch_nb_metal_compat();
    if (!gMpsPatched) try_patch_mps_image();
    if (!gSdofPatched || !gCcPortraitPatched) scan_dyld_images_for_sdof();
}

/* ---------- Symbolicated Crash & NSException Diagnostics ---------- */

static void log_backtrace_raw(const char *tag) {
    void *frames[16];
    int cnt = backtrace(frames, 16);
    char line[236];
    snprintf(line, sizeof(line), "%s frames=%d", tag, cnt);
    qcam_iokit_log_raw(line);
    for (int i = 0; i < cnt; ++i) {
        Dl_info info{};
        if (dladdr(frames[i], &info)) {
            const char *fn = info.dli_fname ? strrchr(info.dli_fname, '/') : nullptr;
            const char *img = fn ? (fn + 1) : (info.dli_fname ? info.dli_fname : "?");
            const char *sym = info.dli_sname ? info.dli_sname : "?";
            long off = static_cast<const char *>(frames[i]) - static_cast<const char *>(info.dli_fbase);
            long soff = info.dli_saddr
                ? (static_cast<const char *>(frames[i]) - static_cast<const char *>(info.dli_saddr))
                : 0;
            snprintf(line, sizeof(line), "ABRT_BT[%d] %s+0x%lx %s+0x%lx", i, img, off, sym, soff);
        } else {
            snprintf(line, sizeof(line), "ABRT_BT[%d] %p", i, frames[i]);
        }
        qcam_iokit_log_raw(line);
    }
}

static void on_uncaught_exception(NSException *exc) {
    const char *nm = [[exc name] UTF8String];
    const char *rs = [[exc reason] UTF8String];
    char line[236];
    snprintf(line, sizeof(line), "ABRT_EXC name=%s reason=%s", nm ? nm : "?", rs ? rs : "?");
    qcam_iokit_log_raw(line);
    log_backtrace_raw("ABRT_EXC_BT");
}

static std::atomic<int> gCrashEntered{0};
static void on_crash_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    if (gCrashEntered.exchange(1) == 0) {
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "CRASH_SIG sig=%d code=%d addr=%p",
                 sig, si ? si->si_code : 0, si ? si->si_addr : nullptr);
        qcam_iokit_log_raw(hdr);
        log_backtrace_raw("SIG_CAUGHT");
    }
    signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, nullptr);
    raise(sig);
    _exit(128 + sig);
}

static void install_crash_diagnostics(void) {
    NSSetUncaughtExceptionHandler(&on_uncaught_exception);
    struct sigaction sa{};
    sa.sa_sigaction = on_crash_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    for (int sig : {SIGABRT, SIGTRAP, SIGILL, SIGSEGV, SIGBUS}) {
        (void)sigaction(sig, &sa, nullptr);
    }
}

}  // namespace

__attribute__((constructor))
static void qcam_bridge_init(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "cameracaptured") != 0) return;

    (void)qcam_iokit_open(2000);
    install_crash_diagnostics();

    if (Class bCls = objc_getClass("NSBundle")) {
        hook_inst(bCls, "load", reinterpret_cast<IMP>(&hooked_bundle_load), &gOrigBundleLoad);
        hook_inst(bCls, "loadAndReturnError:",
                  reinterpret_cast<IMP>(&hooked_bundle_load_err), &gOrigBundleLoadErr);
    }
    wipe_volatile_and_shader_prewarm_prefs();
    try_hook_cmcapture();
    try_patch_nb_metal_compat();
    _dyld_register_func_for_add_image(on_dyld_image_added);
}
