/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* FigCaptureDevice & FigCaptureStream implementation with table-driven CFDictionary property dispatch. */

#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOReturn.h>
#include <Block.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>

#include "CameraSession.h"
#include "CmCaptureVtables.h"
#include "FormatCatalog.h"
#include "QCamIokitClient.h"
#include "QcomCameraAbi.h"
#include "QcomCameraIsp.h"
#include "SensorRegistry.h"
#include "models/qvanise.h"

namespace {

struct MetaKeys {
    CFStringRef attMeta;
    CFStringRef attOrigPts;
    CFStringRef portType;
    CFStringRef expTime;
    CFStringRef agc;
    CFStringRef ispDGain;
    CFStringRef sensorDGain;
    CFStringRef isoBase;
    CFStringRef curFps;
    CFStringRef lux;
    CFStringRef snr;
    CFStringRef afStatus;
    CFStringRef focusMethod;
    CFStringRef aeStable;
    CFStringRef aeLocked;
    CFStringRef awbStable;
    CFStringRef awbLocked;
    CFStringRef afLocked;
    CFStringRef zoomFactor;
    CFStringRef rawW;
    CFStringRef rawH;
};

static QCamCMCaptureSymbols gSyms{};
static MetaKeys gMeta{};
static pthread_once_t gSymsOnce = PTHREAD_ONCE_INIT;

static std::atomic<bool> gVideoRecActive{false};
static std::atomic<bool> gFcoordEmittedVideo{false};
static std::atomic<uint32_t> gTargetFpsOverrideMilli{0u};
static std::atomic<bool> gStillEmitted{false};
static std::atomic<void *> gMscsnNode{nullptr};

static CFStringRef load_cfstr_sym(const char *sym, CFStringRef fallback) {
    void *p = dlsym(RTLD_DEFAULT, sym);
    if (p) {
        CFStringRef v = *reinterpret_cast<CFStringRef *>(p);
        if (v) return v;
    }
    return fallback;
}

static void load_symbols_once(void) {
    gSyms.CMDerivedObjectCreate = reinterpret_cast<decltype(gSyms.CMDerivedObjectCreate)>(
        dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate"));
    gSyms.CMBaseObjectGetDerivedStorage = reinterpret_cast<decltype(gSyms.CMBaseObjectGetDerivedStorage)>(
        dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage"));
    gSyms.FigCaptureDeviceGetClassID = reinterpret_cast<decltype(gSyms.FigCaptureDeviceGetClassID)>(
        dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID"));
    gSyms.FigCaptureStreamGetClassID = reinterpret_cast<decltype(gSyms.FigCaptureStreamGetClassID)>(
        dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID"));
    gSyms.CMNotificationCenterGetDefaultLocalCenter =
        reinterpret_cast<decltype(gSyms.CMNotificationCenterGetDefaultLocalCenter)>(
            dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter"));
    gSyms.CMNotificationCenterPostNotification =
        reinterpret_cast<decltype(gSyms.CMNotificationCenterPostNotification)>(
            dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification"));

    gSyms.portBack = load_cfstr_sym("kFigCapturePortType_BackFacingCamera", CFSTR("PortTypeBack"));
    gSyms.portFront = load_cfstr_sym("kFigCapturePortType_FrontFacingSuperWideCamera", nullptr);
    if (!gSyms.portFront) {
        gSyms.portFront = load_cfstr_sym(
            "kFigCapturePortType_FrontFacingCamera", CFSTR("PortTypeFrontSuperWide"));
    }
    gSyms.notifStreamStarted = load_cfstr_sym(
        "kFigCaptureStreamNotification_StreamStarted", CFSTR("StreamStarted"));
    gSyms.notifStreamStopped = load_cfstr_sym(
        "kFigCaptureStreamNotification_StreamStopped", CFSTR("StreamStopped"));

    gMeta.attMeta = load_cfstr_sym(
        "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", CFSTR("MetadataDictionary"));
    gMeta.attOrigPts = load_cfstr_sym(
        "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp", CFSTR("OriginalPresentationTimeStamp"));
    gMeta.portType = load_cfstr_sym("kFigCaptureStreamMetadata_PortType", CFSTR("PortType"));
    gMeta.expTime = load_cfstr_sym("kFigCaptureStreamMetadata_ExposureTime", CFSTR("ExposureTime"));
    gMeta.agc = load_cfstr_sym("kFigCaptureStreamMetadata_AGC", CFSTR("AGC"));
    gMeta.ispDGain = load_cfstr_sym("kFigCaptureStreamMetadata_ispDGain", CFSTR("ispDGain"));
    gMeta.sensorDGain = load_cfstr_sym("kFigCaptureStreamMetadata_sensorDGain", CFSTR("sensorDGain"));
    gMeta.isoBase = load_cfstr_sym("kFigCaptureStreamMetadata_ISOBase", CFSTR("ISOBase"));
    gMeta.curFps = load_cfstr_sym("kFigCaptureStreamMetadata_CurrentFrameRate", CFSTR("CurrentFrameRate"));
    gMeta.lux = load_cfstr_sym("kFigCaptureStreamMetadata_LuxLevel", CFSTR("LuxLevel"));
    gMeta.snr = load_cfstr_sym("kFigCaptureStreamMetadata_NormalizedSNR", CFSTR("NormalizedSNR"));
    gMeta.afStatus = load_cfstr_sym("kFigCaptureStreamMetadata_AFStatus", CFSTR("AFStatus"));
    gMeta.focusMethod = load_cfstr_sym("kFigCaptureStreamMetadata_FocusingMethod", CFSTR("FocusingMethod"));
    gMeta.aeStable = load_cfstr_sym("kFigCaptureStreamMetadata_AEStable", CFSTR("AEStable"));
    gMeta.aeLocked = load_cfstr_sym("kFigCaptureStreamMetadata_AELocked", CFSTR("AELocked"));
    gMeta.awbStable = load_cfstr_sym("kFigCaptureStreamMetadata_AWBStable", CFSTR("AWBStable"));
    gMeta.awbLocked = load_cfstr_sym("kFigCaptureStreamMetadata_AWBLocked", CFSTR("AWBLocked"));
    gMeta.afLocked = load_cfstr_sym("kFigCaptureStreamMetadata_AFLocked", CFSTR("AFLocked"));
    gMeta.zoomFactor = load_cfstr_sym("kFigCaptureStreamMetadata_ZoomFactor", CFSTR("ZoomFactor"));
    gMeta.rawW = load_cfstr_sym("kFigCaptureStreamMetadata_RawSensorWidth", CFSTR("RawSensorWidth"));
    gMeta.rawH = load_cfstr_sym("kFigCaptureStreamMetadata_RawSensorHeight", CFSTR("RawSensorHeight"));

    gSyms.loaded = gSyms.CMDerivedObjectCreate && gSyms.CMBaseObjectGetDerivedStorage &&
                   gSyms.FigCaptureDeviceGetClassID && gSyms.FigCaptureStreamGetClassID;
}

static void post_stream_notification(void *streamObj, CFStringRef name) {
    if (!streamObj || !name || !gSyms.CMNotificationCenterGetDefaultLocalCenter ||
        !gSyms.CMNotificationCenterPostNotification) {
        return;
    }
    void *center = gSyms.CMNotificationCenterGetDefaultLocalCenter();
    if (center) {
        gSyms.CMNotificationCenterPostNotification(center, name, streamObj, nullptr);
    }
}

/* ---------- Unified Table-Driven Property Metadata & Dispatch ---------- */

enum class StreamProp : intptr_t {
    SupportedPropertiesDictionary = 1,
    PortType,
    UniqueID,
    ModelID,
    NonLocalizedName,
    LocalizedName,
    Manufacturer,
    SupportedFormatsArray,
    FocalLength,
    LensFNumber,
    PixelSize,
    MaxZoomFactor,
    SupportedColorSpaces,
    HasAutoFocusPositionSensor,
    Clock,
    FormatIndex,
    MinimumFrameRate,
    MaximumFrameRate,
    MaximumAllowedFrameRate,
    VideoOutputConfigurations,
    VideoOutputsEnabled,
    VideoOutputHandlers,
    DeferAdditionOfAttachments,
    TorchLevel,
    HighCurrentTorchEnabled,
    ColorSpace,
    ZoomFactor,
    ExposureBias,
    DeviceOrientation,
    FlashMode,
    StillImageCaptureNow,
    LockAENow,
    UnlockAENow,
    LockAWBNow,
    UnlockAWBNow,
    MaxIntegrationTime,
    AEMaxGain,
    AEMinGain,
    FaceDetectionEnabled,
    VideoRecordingInProgress,
    MemoryPoolID,
    ChromaNoiseReductionEnabled,
    TemporalNoiseReductionEnabled,
    MultipleOutputSupportEnabled,
    VideoOutputsColorInfo,
    RegionOfInterestForCameraControls,
    AEMeteringMode,
    MaxFrameCoalescingDuration,
    LimitAERange,
    TimeMachineSuspendNow,
    TimeMachineResumeNow,
    AutoFocusNow,
    ContinuousAutoFocusNow,
    FocusNow,
    PeakTrackingFocusNow,
    LockAFNow,
    ManualFocusNow,
    AFWindowParams,
    AutoFocusMode,
};

enum class DeviceProp : intptr_t {
    SupportedPropertiesDictionary = 1,
    StreamArray,
    Clock,
    ClientIsActive,
    SupportedSynchronizedStreamsGroups,
    MemoryPoolID,
};

struct PropDesc {
    intptr_t id;
    const char *key;
    const char *type;
    const char *access;
};

static const PropDesc kStreamProps[] = {
    {static_cast<intptr_t>(StreamProp::SupportedPropertiesDictionary), "SupportedPropertiesDictionary", nullptr, nullptr},
    {static_cast<intptr_t>(StreamProp::PortType), "PortType", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::UniqueID), "UniqueID", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::ModelID), "ModelID", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::NonLocalizedName), "NonLocalizedName", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::LocalizedName), "LocalizedName", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::Manufacturer), "Manufacturer", "String", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::SupportedFormatsArray), "SupportedFormatsArray", "Collection", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::FocalLength), "FocalLength", "Number", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::LensFNumber), "LensFNumber", "Number", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::PixelSize), "PixelSize", "Number", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::MaxZoomFactor), "MaxZoomFactor", "Number", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::SupportedColorSpaces), "SupportedColorSpaces", "Collection", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::HasAutoFocusPositionSensor), "HasAutoFocusPositionSensor", "Boolean", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::Clock), "Clock", "Clock", "ReadOnly"},
    {static_cast<intptr_t>(StreamProp::FormatIndex), "FormatIndex", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MinimumFrameRate), "MinimumFrameRate", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MaximumFrameRate), "MaximumFrameRate", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MaximumAllowedFrameRate), "MaximumAllowedFrameRate", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::VideoOutputConfigurations), "VideoOutputConfigurations", "Collection", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::VideoOutputsEnabled), "VideoOutputsEnabled", "Collection", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::VideoOutputHandlers), "VideoOutputHandlers", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::DeferAdditionOfAttachments), "DeferAdditionOfAttachments", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::TorchLevel), "TorchLevel", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::HighCurrentTorchEnabled), "HighCurrentTorchEnabled", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::ColorSpace), "ColorSpace", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::ZoomFactor), "ZoomFactor", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::ExposureBias), "ExposureBias", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::DeviceOrientation), "DeviceOrientation", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::FlashMode), "FlashMode", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::StillImageCaptureNow), "StillImageCaptureNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::LockAENow), "LockAENow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::UnlockAENow), "UnlockAENow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::LockAWBNow), "LockAWBNow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::UnlockAWBNow), "UnlockAWBNow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::MaxIntegrationTime), "MaxIntegrationTime", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::AEMaxGain), "AEMaxGain", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::AEMinGain), "AEMinGain", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::FaceDetectionEnabled), "FaceDetectionEnabled", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::VideoRecordingInProgress), "VideoRecordingInProgress", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MemoryPoolID), "MemoryPoolID", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::ChromaNoiseReductionEnabled), "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::TemporalNoiseReductionEnabled), "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MultipleOutputSupportEnabled), "MultipleOutputSupportEnabled", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::VideoOutputsColorInfo), "VideoOutputsColorInfo", "Collection", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::RegionOfInterestForCameraControls), "RegionOfInterestForCameraControls", "Collection", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::AEMeteringMode), "AEMeteringMode", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::MaxFrameCoalescingDuration), "MaxFrameCoalescingDuration", "Number", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::LimitAERange), "LimitAERange", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::TimeMachineSuspendNow), "TimeMachineSuspendNow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::TimeMachineResumeNow), "TimeMachineResumeNow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::AutoFocusNow), "AutoFocusNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::ContinuousAutoFocusNow), "ContinuousAutoFocusNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::FocusNow), "FocusNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::PeakTrackingFocusNow), "PeakTrackingFocusNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::LockAFNow), "LockAFNow", "Boolean", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::ManualFocusNow), "ManualFocusNow", "Collection", "WriteOnly"},
    {static_cast<intptr_t>(StreamProp::AFWindowParams), "AFWindowParams", "Collection", "ReadWrite"},
    {static_cast<intptr_t>(StreamProp::AutoFocusMode), "AutoFocusMode", "Number", "ReadWrite"},
};

static const PropDesc kDeviceProps[] = {
    {static_cast<intptr_t>(DeviceProp::SupportedPropertiesDictionary), "SupportedPropertiesDictionary", nullptr, nullptr},
    {static_cast<intptr_t>(DeviceProp::StreamArray), "StreamArray", "Collection", "ReadOnly"},
    {static_cast<intptr_t>(DeviceProp::Clock), "Clock", "Clock", "ReadOnly"},
    {static_cast<intptr_t>(DeviceProp::ClientIsActive), "ClientIsActive", "Boolean", "ReadWrite"},
    {static_cast<intptr_t>(DeviceProp::SupportedSynchronizedStreamsGroups), "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly"},
    {static_cast<intptr_t>(DeviceProp::MemoryPoolID), "MemoryPoolID", "Number", "ReadWrite"},
    {0, "kFigCaptureStreamMetadata_PortType", "Collection", "ReadOnly"},
    {0, "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_ExposureTime", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AGC", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_ispDGain", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_sensorDGain", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_ISOBase", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_CurrentFrameRate", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_LuxLevel", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_NormalizedSNR", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AFStatus", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_FocusingMethod", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AEStable", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AELocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AWBStable", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AWBLocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AFLocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_ZoomFactor", "Collection", "ReadOnly"},
};

static const PropDesc kOutputSlots[] = {
    {1, "PrimaryScaler", nullptr, nullptr},
    {2, "SecondaryScaler", nullptr, nullptr},
    {3, "StillImage", nullptr, nullptr},
    {4, "StillImageRaw", nullptr, nullptr},
};

static CFDictionaryRef gStreamPropMap = nullptr;
static CFDictionaryRef gDevicePropMap = nullptr;
static CFDictionaryRef gOutputSlotMap = nullptr;
static pthread_once_t gMapsOnce = PTHREAD_ONCE_INIT;

static CFDictionaryRef build_id_map(const PropDesc *specs, size_t count) {
    CFMutableDictionaryRef m = CFDictionaryCreateMutable(
        kCFAllocatorDefault, static_cast<CFIndex>(count), &kCFTypeDictionaryKeyCallBacks, nullptr);
    for (size_t i = 0; i < count; ++i) {
        if (specs[i].id == 0) continue;
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].key, kCFStringEncodingUTF8);
        if (k) {
            CFDictionarySetValue(m, k, reinterpret_cast<const void *>(specs[i].id));
            CFRelease(k);
        }
    }
    return m;
}

static void init_prop_maps_once(void) {
    gStreamPropMap = build_id_map(kStreamProps, sizeof(kStreamProps) / sizeof(kStreamProps[0]));
    gDevicePropMap = build_id_map(kDeviceProps, sizeof(kDeviceProps) / sizeof(kDeviceProps[0]));
    gOutputSlotMap = build_id_map(kOutputSlots, sizeof(kOutputSlots) / sizeof(kOutputSlots[0]));
}

static CFDictionaryRef build_supported_props_dict(const PropDesc *specs, size_t count) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, static_cast<CFIndex>(count),
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (size_t i = 0; i < count; ++i) {
        if (!specs[i].type || !specs[i].access) continue;
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].key, kCFStringEncodingUTF8);
        CFStringRef t = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].type, kCFStringEncodingUTF8);
        CFStringRef a = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].access, kCFStringEncodingUTF8);
        CFMutableDictionaryRef meta = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (meta && t && a && k) {
            CFDictionarySetValue(meta, CFSTR("PropertyType"), t);
            CFDictionarySetValue(meta, CFSTR("ReadWriteStatus"), a);
            CFDictionarySetValue(d, k, meta);
        }
        if (meta) CFRelease(meta);
        if (k) CFRelease(k);
        if (t) CFRelease(t);
        if (a) CFRelease(a);
    }
    return d;
}

static int find_output_slot(CFTypeRef key) {
    if (!key || CFGetTypeID(key) != CFStringGetTypeID()) return -1;
    pthread_once(&gMapsOnce, init_prop_maps_once);
    intptr_t id = reinterpret_cast<intptr_t>(CFDictionaryGetValue(gOutputSlotMap, key));
    return (id >= 1 && id <= 4) ? static_cast<int>(id - 1) : -1;
}

static void dict_set_int(CFMutableDictionaryRef d, CFStringRef k, int32_t v) {
    if (!k) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    if (n) {
        CFDictionarySetValue(d, k, n);
        CFRelease(n);
    }
}

static void dict_set_double(CFMutableDictionaryRef d, CFStringRef k, double v) {
    if (!k) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
    if (n) {
        CFDictionarySetValue(d, k, n);
        CFRelease(n);
    }
}

static void dict_set_bool(CFMutableDictionaryRef d, CFStringRef k, bool v) {
    if (!k) return;
    CFDictionarySetValue(d, k, v ? kCFBooleanTrue : kCFBooleanFalse);
}

static CFMutableSetRef gUnhandledProps = nullptr;
static pthread_mutex_t gUnhandledLock = PTHREAD_MUTEX_INITIALIZER;

static void log_unhandled_prop_once(const char *kind, uint32_t sensorIdx, CFStringRef key) {
    if (!key) return;
    pthread_mutex_lock(&gUnhandledLock);
    if (!gUnhandledProps) {
        gUnhandledProps = CFSetCreateMutable(kCFAllocatorDefault, 32, &kCFTypeSetCallBacks);
    }
    bool shouldLog = false;
    if (gUnhandledProps && !CFSetContainsValue(gUnhandledProps, key) && CFSetGetCount(gUnhandledProps) < 32) {
        CFSetAddValue(gUnhandledProps, key);
        shouldLog = true;
    }
    pthread_mutex_unlock(&gUnhandledLock);
    if (shouldLog) {
        char kbuf[128]{};
        CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8);
        qcam_log("%s sensor=%u key=%s", kind, sensorIdx, kbuf);
    }
}

static CFDictionaryRef build_output_info_dict(uint32_t w, uint32_t h) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t fmts[7] = {'420f', '420v', 'BGRA', 'bxc8', 'bvc8', 'rgg4', 'bgg4'};
    CFTypeRef arrVals[7];
    for (int i = 0; i < 7; ++i) {
        arrVals[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmts[i]);
    }
    CFArrayRef pfArr = CFArrayCreate(kCFAllocatorDefault, arrVals, 7, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 7; ++i) CFRelease(arrVals[i]);
    CFDictionarySetValue(d, CFSTR("SupportedPixelFormats"), pfArr);
    CFRelease(pfArr);

    dict_set_int(d, CFSTR("NativeWidth"), static_cast<int32_t>(w));
    dict_set_int(d, CFSTR("NativeHeight"), static_cast<int32_t>(h));
    dict_set_double(d, CFSTR("MaxDownscaleFactor"), 16.0);
    dict_set_double(d, CFSTR("MaxScaleFactor"), 1.0);
    dict_set_double(d, CFSTR("MinScaleFactor"), 0.0625);
    dict_set_int(d, CFSTR("OutputWidthAlignmentRequirement"), 16);
    return d;
}

static CFDictionaryRef build_format_dict_from_spec(const QcomCamSensorProfile *p,
                                                   const QcomCamFormatSpec *fs) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CMVideoFormatDescriptionRef fmtDesc = nullptr;
    CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, '420f',
        static_cast<int32_t>(fs->outW), static_cast<int32_t>(fs->outH),
        nullptr, &fmtDesc);
    if (fmtDesc) {
        CFDictionarySetValue(d, CFSTR("FormatDescription"), fmtDesc);
        CFRelease(fmtDesc);
    }
    dict_set_double(d, CFSTR("VideoMinFrameRate"), static_cast<double>(fs->minFps));
    dict_set_double(d, CFSTR("VideoMaxFrameRate"), static_cast<double>(fs->maxFps));
    dict_set_bool(d, CFSTR("VideoIsBinned"), fs->binned);
    dict_set_int(d, CFSTR("VideoBinningFactorHorizontal"), fs->binned ? 2 : 1);
    dict_set_int(d, CFSTR("VideoBinningFactorVertical"), fs->binned ? 2 : 1);
    dict_set_double(d, CFSTR("VideoFieldOfView"), p->position == QCOM_CAM_POS_FRONT ? 102.0 : 76.0);
    dict_set_int(d, CFSTR("VideoMinIntegrationTime"), 100);
    dict_set_int(d, CFSTR("VideoMaxIntegrationTime"), 66666);
    dict_set_int(d, CFSTR("VideoRawBitDepth"), 10);
    dict_set_int(d, CFSTR("VideoMaxWidth"), static_cast<int32_t>(fs->outW));
    dict_set_int(d, CFSTR("VideoMaxHeight"), static_cast<int32_t>(fs->outH));
    dict_set_bool(d, CFSTR("Experimental"), false);
    dict_set_int(d, CFSTR("SensorWidth"), static_cast<int32_t>(fs->sensorW));
    dict_set_int(d, CFSTR("SensorHeight"), static_cast<int32_t>(fs->sensorH));
    dict_set_double(d, CFSTR("ISOBase"), 50.0);
    dict_set_double(d, CFSTR("DefaultAEMaxGain"), 16.0);
    dict_set_int(d, CFSTR("SensorCropWidth"), static_cast<int32_t>(fs->cropW));
    dict_set_int(d, CFSTR("SensorCropHeight"), static_cast<int32_t>(fs->cropH));
    dict_set_int(d, CFSTR("PreGDCSensorCropWidth"), static_cast<int32_t>(fs->preGdcW));
    dict_set_int(d, CFSTR("PreGDCSensorCropHeight"), static_cast<int32_t>(fs->preGdcH));
    dict_set_int(d, CFSTR("PostGDCCropWidth"), static_cast<int32_t>(fs->postGdcW));
    dict_set_int(d, CFSTR("PostGDCCropHeight"), static_cast<int32_t>(fs->postGdcH));
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeWidth"), static_cast<int32_t>(fs->postGdcW));
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeHeight"), static_cast<int32_t>(fs->postGdcH));
    if (fs->sifr) {
        dict_set_bool(d, CFSTR("SIFREnabled"), true);
    }
    if (fs->hqW > 0 && fs->hqH > 0) {
        dict_set_int(d, CFSTR("HighQualitySensorWidth"), static_cast<int32_t>(fs->hqW));
        dict_set_int(d, CFSTR("HighQualitySensorHeight"), static_cast<int32_t>(fs->hqH));
    }
    if (fs->afSystem > 0) {
        dict_set_int(d, CFSTR("AutoFocusSystem"), fs->afSystem);
    }
    if (fs->centerOffsetY != 0) {
        dict_set_int(d, CFSTR("SensorCenterOffsetY"), fs->centerOffsetY);
        dict_set_bool(d, CFSTR("SensorCenterOffsetSupported"), true);
    }

    CFMutableDictionaryRef outs = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef oi = build_output_info_dict(fs->outW, fs->outH);
    CFDictionarySetValue(outs, CFSTR("PrimaryScaler"), oi);
    CFDictionarySetValue(outs, CFSTR("SecondaryScaler"), oi);
    CFDictionarySetValue(outs, CFSTR("StillImage"), oi);
    CFDictionarySetValue(outs, CFSTR("StillImageRaw"), oi);
    CFRelease(oi);
    CFDictionarySetValue(d, CFSTR("SupportedOutputs"), outs);
    CFRelease(outs);
    return d;
}

struct OutputSlot {
    const char *name;
    CFDictionaryRef config;
    bool enabled;
    void *handlerBlock;
    CVPixelBufferRef held[3];
    uint32_t heldPos;
};

static void release_output_held_locked(OutputSlot *slot) {
    for (int i = 0; i < 3; ++i) {
        if (slot->held[i]) {
            CVPixelBufferRelease(slot->held[i]);
            slot->held[i] = nullptr;
        }
    }
    slot->heldPos = 0;
}

struct StreamStorage {
    void *selfObj;
    uint32_t sensorIdx;
    const QcomCamSensorProfile *profile;
    CFArrayRef supportedFormats;
    CFDictionaryRef supportedProps;
    pthread_mutex_t lock;
    bool active;
    bool threadRunning;
    bool stopRequested;
    bool modeReconfigRequested;
    pthread_t thread;

    int32_t formatIndex;
    double minFps;
    double maxFps;
    double maxAllowedFps;
    double zoomFactor;
    double exposureBias;
    int32_t colorSpace;
    int32_t orientation;
    int32_t flashMode;
    float torchLevel;
    bool deferAttachments;
    bool videoRecordingInProgress;
    int32_t memoryPoolId;
    uint32_t stillPending;
    uint64_t framesGiven;
    uint64_t photosGiven;
    uint32_t lastYAvg;
    CFDictionaryRef outputsColorInfo;

    OutputSlot outputs[4];
};

struct DeviceStorage {
    CFArrayRef streams;
    CFDictionaryRef supportedProps;
    void *streamObjs[2];
    int32_t memoryPoolId;
    bool clientActive;
};

static pthread_mutex_t gActiveLock = PTHREAD_MUTEX_INITIALIZER;
static StreamStorage *gActiveStream = nullptr;
static void *gActiveStreamObj = nullptr;

static OSStatus stop_stream_internal(void *streamObj);

static uint32_t select_hw_mode_for_stream(const StreamStorage *st, uint32_t maxSlotBytes,
                                          bool forStill, uint32_t *outTargetFpsMilli) {
    const QcomCamSensorSpec *spec = qcom_cam_sensor_by_index(st->sensorIdx);
    const QcomCamFormatSpec *fs = (st->sensorIdx == 0u)
        ? &kQcomRearFormats[static_cast<size_t>(st->formatIndex) % qcom_cam_rear_format_count()]
        : &kQcomFrontFormats[static_cast<size_t>(st->formatIndex) % qcom_cam_front_format_count()];

    double reqFps = st->maxFps > 1.0 ? st->maxFps : static_cast<double>(fs->maxFps);
    if (st->maxAllowedFps > 1.0 && st->maxAllowedFps < reqFps) {
        reqFps = st->maxAllowedFps;
    }
    uint32_t fpsMilli = static_cast<uint32_t>(reqFps * 1000.0 + 0.5);
    uint32_t extFps = gTargetFpsOverrideMilli.load();
    if (extFps >= 15000u && extFps <= 240000u) fpsMilli = extFps;
    if (outTargetFpsMilli) *outTargetFpsMilli = fpsMilli;

    if (!spec) return 0u;
    uint32_t reqW = forStill ? fs->sensorW : fs->outW;
    uint32_t reqH = forStill ? fs->sensorH : fs->outH;
    return qcom_cam_select_mode(spec, reqW, reqH, fpsMilli, forStill, maxSlotBytes);
}

static CVPixelBufferRef acquire_output_pixelbuffer(const StreamStorage *st, CFDictionaryRef cfg,
                                                   uint32_t srcW, uint32_t srcH, bool isStill) {
    CFTypeRef poolObj = CFDictionaryGetValue(cfg, CFSTR("BufferPool"));
    CVPixelBufferRef pb = nullptr;
    if (poolObj && CFGetTypeID(poolObj) == CVPixelBufferPoolGetTypeID()) {
        CVPixelBufferPoolRef pool = reinterpret_cast<CVPixelBufferPoolRef>(const_cast<void *>(poolObj));
        CVReturn cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
        if (cvr != kCVReturnSuccess || !pb) return nullptr;
        return pb;
    }
    if (!isStill) return nullptr;

    int32_t w = static_cast<int32_t>(srcW);
    int32_t h = static_cast<int32_t>(srcH);
    int32_t pf = '420f';
    CFTypeRef v = nullptr;
    if ((v = CFDictionaryGetValue(cfg, CFSTR("Width"))) && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt32Type, &w);
    }
    if ((v = CFDictionaryGetValue(cfg, CFSTR("Height"))) && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt32Type, &h);
    }
    if ((v = CFDictionaryGetValue(cfg, CFSTR("PixelFormat"))) && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt32Type, &pf);
    }
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    if (CVPixelBufferCreate(kCFAllocatorDefault, static_cast<size_t>(w), static_cast<size_t>(h),
                            static_cast<OSType>(pf), (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess) {
        return nullptr;
    }
    qcam_log("STILL_ALLOC sensor=%u %dx%d pf=0x%08x", st->sensorIdx, w, h, static_cast<unsigned>(pf));
    return pb;
}

static void render_into_pixelbuffer(const StreamStorage *st, const uint8_t *raw10, size_t rawBytes,
                                    uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint8_t bayer,
                                    CVPixelBufferRef pb, QcomIspState *isp, bool highQuality,
                                    uint32_t *outYAvg, bool *outMetalUsed) {
    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    uint32_t dstW = static_cast<uint32_t>(CVPixelBufferGetWidth(pb));
    uint32_t dstH = static_cast<uint32_t>(CVPixelBufferGetHeight(pb));
    if (outMetalUsed) *outMetalUsed = false;

    static std::atomic<int> metalOkLogCnt{0};
    static std::atomic<int> metalFbLogCnt{0};
    const char *metalEnv = getenv("QCAM_METAL_ISP");
    if ((qcom_active_camera_profile()->metalIspEnabled || (metalEnv && metalEnv[0] == '1')) &&
        (pf == '420f' || pf == '420v' || pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA)) {
        if (qcom_metal_isp_process_pixelbuffer(
                raw10, rawBytes, srcW, srcH, srcStride, bayer, st->profile->blackLevel, pb, isp)) {
            if (outYAvg) *outYAvg = isp->avgY;
            if (outMetalUsed) *outMetalUsed = true;
            if (metalOkLogCnt.fetch_add(1) < 2) {
                uint32_t y0 = 0, u0 = 0, v0 = 0;
                if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
                    if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
                        const uint8_t *b = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddress(pb));
                        if (b) { y0 = b[2]; u0 = b[1]; v0 = b[0]; }
                    } else {
                        const uint8_t *yp = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
                        const uint8_t *uvp = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
                        if (yp) y0 = yp[0];
                        if (uvp) { u0 = uvp[0]; v0 = uvp[1]; }
                    }
                    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                }
                qcam_log("METAL_ISP_OK %ux%u fmt=0x%08x p0=%u,%u,%u",
                         dstW, dstH, static_cast<unsigned>(pf), y0, u0, v0);
            }
            return;
        }
        if (metalFbLogCnt.fetch_add(1) < 2) {
            qcam_log("METAL_ISP_FALLBACK %ux%u fmt=0x%08x", dstW, dstH, static_cast<unsigned>(pf));
        }
    }

    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) return;
    if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
        uint8_t *bgra = static_cast<uint8_t *>(CVPixelBufferGetBaseAddress(pb));
        uint32_t bStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRow(pb));
        qcom_isp_process_bgra(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                              bgra, bStride, dstW, dstH, isp);
    } else if (pf == 'xf20' || pf == 'x420' ||
               pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
               pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
        uint8_t *yTmp = static_cast<uint8_t *>(malloc(static_cast<size_t>(dstW) * dstH));
        uint8_t *uvTmp = static_cast<uint8_t *>(malloc(static_cast<size_t>(dstW) * ((dstH + 1u) / 2u)));
        if (yTmp && uvTmp) {
            qcom_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                  yTmp, dstW, uvTmp, dstW, dstW, dstH, isp, highQuality);
            uint8_t *yDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            size_t yDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            uint8_t *uvDst = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
            size_t uvDstStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            if (yDst && uvDst) {
                for (uint32_t y = 0; y < dstH; ++y) {
                    const uint8_t *sr = yTmp + static_cast<size_t>(y) * dstW;
                    uint16_t *dr = reinterpret_cast<uint16_t *>(yDst + static_cast<size_t>(y) * yDstStride);
                    for (uint32_t x = 0; x < dstW; ++x) dr[x] = static_cast<uint16_t>(sr[x]) << 8;
                }
                uint32_t uvH = dstH / 2u;
                for (uint32_t y = 0; y < uvH; ++y) {
                    const uint8_t *sr = uvTmp + static_cast<size_t>(y) * dstW;
                    uint16_t *dr = reinterpret_cast<uint16_t *>(uvDst + static_cast<size_t>(y) * uvDstStride);
                    for (uint32_t x = 0; x < dstW; ++x) dr[x] = static_cast<uint16_t>(sr[x]) << 8;
                }
            }
        }
        free(uvTmp);
        free(yTmp);
    } else {
        uint8_t *yPlane = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
        uint8_t *uvPlane = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
        uint32_t yStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 0));
        uint32_t uvStride = static_cast<uint32_t>(CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
        qcom_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                              yPlane, yStride, uvPlane, uvStride, dstW, dstH, isp, highQuality);
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    if (outYAvg) *outYAvg = isp->avgY;
}

static CMTime attach_frame_metadata(CVPixelBufferRef pb, const StreamStorage *st,
                                    uint32_t srcW, uint32_t srcH,
                                    uint32_t expLines, uint32_t gain, uint32_t lineNs,
                                    uint32_t gainUnity, double fpsVal, uint64_t tsMach) {
    CMTime hostNow = CMClockGetTime(CMClockGetHostTimeClock());
    CMTime pts = tsMach ? CMClockMakeHostTimeFromSystemUnits(tsMach) : hostNow;
    double dt = CMTimeGetSeconds(pts) - CMTimeGetSeconds(hostNow);
    if (dt < -2.0 || dt > 2.0) pts = hostNow;
    if (!pb) return pts;

    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                          kCVAttachmentMode_ShouldPropagate);

    double expSec = (static_cast<double>(expLines) * static_cast<double>(lineNs ? lineNs : 10000u)) / 1e9;
    double agc = gainUnity ? (static_cast<double>(gain) / static_cast<double>(gainUnity)) : 1.0;

    CFMutableDictionaryRef meta = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 20, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (meta) {
        CFStringRef port = (st->sensorIdx == 0u) ? gSyms.portBack : gSyms.portFront;
        if (gMeta.portType && port) CFDictionarySetValue(meta, gMeta.portType, port);
        dict_set_double(meta, gMeta.expTime, expSec);
        dict_set_double(meta, gMeta.agc, agc);
        dict_set_double(meta, gMeta.ispDGain, 1.0);
        dict_set_double(meta, gMeta.sensorDGain, 1.0);
        dict_set_int(meta, gMeta.isoBase, static_cast<int32_t>(50.0 * agc));
        dict_set_double(meta, gMeta.curFps, fpsVal);
        dict_set_int(meta, gMeta.lux, 300);
        dict_set_int(meta, gMeta.snr, 25);
        dict_set_int(meta, gMeta.afStatus, 4);
        dict_set_int(meta, gMeta.focusMethod, 0);
        dict_set_bool(meta, gMeta.aeStable, true);
        dict_set_bool(meta, gMeta.aeLocked, false);
        dict_set_bool(meta, gMeta.awbStable, true);
        dict_set_bool(meta, gMeta.awbLocked, false);
        dict_set_bool(meta, gMeta.afLocked, false);
        dict_set_double(meta, gMeta.zoomFactor, st->zoomFactor > 0.0 ? st->zoomFactor : 1.0);
        dict_set_int(meta, gMeta.rawW, static_cast<int32_t>(srcW));
        dict_set_int(meta, gMeta.rawH, static_cast<int32_t>(srcH));

        CFDictionaryRef ptsDict = CMTimeCopyAsDictionary(pts, kCFAllocatorDefault);
        if (ptsDict) {
            if (gMeta.attOrigPts) {
                CVBufferSetAttachment(pb, gMeta.attOrigPts, ptsDict, kCVAttachmentMode_ShouldPropagate);
                CFDictionarySetValue(meta, gMeta.attOrigPts, ptsDict);
            }
            CFRelease(ptsDict);
        }
        if (gMeta.attMeta) {
            CVBufferSetAttachment(pb, gMeta.attMeta, meta, kCVAttachmentMode_ShouldPropagate);
        }
        CFRelease(meta);
    }
    return pts;
}

static void emit_still_direct_fallback(CVPixelBufferRef pb, CMTime pts) {
    id mscsn = (__bridge id)gMscsnNode.load();
    id stillOut = (mscsn && [mscsn respondsToSelector:sel_registerName("stillImageOutput")])
        ? reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(mscsn, sel_registerName("stillImageOutput"))
        : nil;
    if (!stillOut) return;

    CMVideoFormatDescriptionRef fdesc = nullptr;
    CMSampleBufferRef sbuf = nullptr;
    if (CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fdesc) == 0 && fdesc) {
        CMSampleTimingInfo ti = {kCMTimeInvalid, pts, kCMTimeInvalid};
        if (CMSampleBufferCreateForImageBuffer(
                kCFAllocatorDefault, pb, true, nullptr, nullptr, fdesc, &ti, &sbuf) == 0 && sbuf) {
            if (gMeta.attMeta) {
                if (CFTypeRef mv = CVBufferCopyAttachment(pb, gMeta.attMeta, nullptr)) {
                    CFMutableDictionaryRef mc = (CFGetTypeID(mv) == CFDictionaryGetTypeID())
                        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, static_cast<CFDictionaryRef>(mv))
                        : nullptr;
                    CMSetAttachment(sbuf, gMeta.attMeta, mc ? static_cast<CFTypeRef>(mc) : mv,
                                    kCMAttachmentMode_ShouldPropagate);
                    if (mc) CFRelease(mc);
                    CFRelease(mv);
                }
            }
            if (gMeta.attOrigPts) {
                if (CFTypeRef pv = CVBufferCopyAttachment(pb, gMeta.attOrigPts, nullptr)) {
                    CMSetAttachment(sbuf, gMeta.attOrigPts, pv, kCMAttachmentMode_ShouldPropagate);
                    CFRelease(pv);
                }
            }
            qcam_log("STILL_DIRECT_EMIT %ux%u",
                     static_cast<unsigned>(CVPixelBufferGetWidth(pb)),
                     static_cast<unsigned>(CVPixelBufferGetHeight(pb)));
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                stillOut, sel_registerName("emitSampleBuffer:"), (__bridge id)sbuf);
            CFRelease(sbuf);
        }
        CFRelease(fdesc);
    }
}

static inline uint32_t sample_raw10_at(const uint8_t *raw10, uint32_t srcStride, uint32_t x, uint32_t y) {
    const uint8_t *g = raw10 + static_cast<size_t>(y) * srcStride + (x >> 2) * 5u;
    const uint32_t r = x & 3u;
    return (static_cast<uint32_t>(g[r]) << 2) | ((static_cast<uint32_t>(g[4]) >> (r * 2u)) & 3u);
}

static bool deliver_to_output(StreamStorage *st, int slotIdx, const uint8_t *raw10, size_t rawBytes,
                              uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint8_t bayer,
                              uint64_t tsMach, uint32_t expLines, uint32_t gain, uint32_t lineNs,
                              uint32_t gainUnity, double fpsVal, QcomIspState *isp, bool isStill) {
    pthread_mutex_lock(&st->lock);
    OutputSlot *slot = &st->outputs[slotIdx];
    bool enabled = slot->enabled;
    CFDictionaryRef cfg = slot->config ? static_cast<CFDictionaryRef>(CFRetain(slot->config)) : nullptr;
    void *rawBlock = slot->handlerBlock ? Block_copy(slot->handlerBlock) : nullptr;
    pthread_mutex_unlock(&st->lock);

    if (!enabled || !cfg || !rawBlock) {
        if (isStill) {
            qcam_log("STILL_SKIP sensor=%u slot=%d en=%d cfg=%d h=%d",
                     st->sensorIdx, slotIdx, enabled ? 1 : 0, cfg ? 1 : 0, rawBlock ? 1 : 0);
        }
        if (cfg) CFRelease(cfg);
        if (rawBlock) Block_release(rawBlock);
        return false;
    }

    CVPixelBufferRef pb = acquire_output_pixelbuffer(st, cfg, srcW, srcH, isStill);
    CFRelease(cfg);
    if (!pb) {
        Block_release(rawBlock);
        return false;
    }

    uint32_t yAvg = 0;
    bool metalUsed = false;
    render_into_pixelbuffer(st, raw10, rawBytes, srcW, srcH, srcStride, bayer, pb, isp, isStill, &yAvg, &metalUsed);

    static std::atomic<uint32_t> loggedMask{0};
    uint32_t bit = 1u << ((st->sensorIdx & 1u) * 4u + (static_cast<uint32_t>(slotIdx) & 3u));
    if ((loggedMask.fetch_or(bit) & bit) == 0u) {
        qcam_log("OUT_DELIVER sensor=%u slot=%d %ux%u fmt=0x%08x yAvg=%u metal=%d",
                 st->sensorIdx, slotIdx,
                 static_cast<unsigned>(CVPixelBufferGetWidth(pb)),
                 static_cast<unsigned>(CVPixelBufferGetHeight(pb)),
                 static_cast<unsigned>(CVPixelBufferGetPixelFormatType(pb)), yAvg, metalUsed ? 1 : 0);
    }

    CMTime pts = attach_frame_metadata(pb, st, srcW, srcH, expLines, gain, lineNs, gainUnity, fpsVal, tsMach);
    if (isStill) {
        gStillEmitted.store(false);
    }

    typedef void (^PBHandler)(CVPixelBufferRef, CMTime, OSStatus);
    PBHandler blk = reinterpret_cast<PBHandler>(rawBlock);
    blk(pb, pts, 0);
    Block_release(rawBlock);

    if (isStill && !gStillEmitted.load()) {
        emit_still_direct_fallback(pb, pts);
    }

    pthread_mutex_lock(&st->lock);
    st->lastYAvg = yAvg;
    if (isStill) {
        ++st->photosGiven;
    } else {
        uint32_t hpos = st->outputs[slotIdx].heldPos % 3u;
        if (st->outputs[slotIdx].held[hpos]) {
            CVPixelBufferRelease(st->outputs[slotIdx].held[hpos]);
        }
        st->outputs[slotIdx].held[hpos] = CVPixelBufferRetain(pb);
        st->outputs[slotIdx].heldPos = (hpos + 1u) % 3u;
        ++st->framesGiven;
    }
    pthread_mutex_unlock(&st->lock);
    CVPixelBufferRelease(pb);
    return metalUsed;
}

static void *stream_worker(void *arg) {
    StreamStorage *st = static_cast<StreamStorage *>(arg);
    QcomIspState isp{};
    qcom_isp_init(&isp);

    uint64_t statusOut[8]{};
    uint32_t maxSlotBytes = kQcomCamSlotBytesMax;
    if (qcam_iokit_get_status(statusOut) && statusOut[7] >= kQcomCamSlotBytesFallback) {
        maxSlotBytes = static_cast<uint32_t>(statusOut[7]);
    }

    uint32_t targetFpsMilli = 30000u;
    uint32_t activeMode = select_hw_mode_for_stream(st, maxSlotBytes, false, &targetFpsMilli);
    const QcomCamSensorSpec *spec = qcom_cam_sensor_by_index(st->sensorIdx);

    uint64_t geom[9]{};
    if (!qcam_iokit_start(st->sensorIdx, activeMode, geom)) {
        qcam_log("STREAM_START_FAIL sensor=%u mode=%u", st->sensorIdx, activeMode);
        return nullptr;
    }
    uint32_t srcW = static_cast<uint32_t>(geom[0]);
    uint32_t srcH = static_cast<uint32_t>(geom[1]);
    uint32_t srcStride = static_cast<uint32_t>(geom[2]);
    uint8_t bayer = static_cast<uint8_t>(geom[3]);
    uint32_t minVts = static_cast<uint32_t>(geom[4]);
    uint32_t lineNs = static_cast<uint32_t>(geom[5]);
    uint32_t gainUnity = static_cast<uint32_t>(geom[6]);
    uint32_t gainMax = static_cast<uint32_t>(geom[7]);

    uint32_t initVts = spec && activeMode < spec->mode_count
        ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli)
        : minVts;
    (void)qcam_iokit_set_exposure(800u, 1024u, initVts);

    post_stream_notification(st->selfObj, gSyms.notifStreamStarted);
    qcam_log("STREAM_START sensor=%u mode=%u %ux%u fps=%.1f",
             st->sensorIdx, activeMode, srcW, srcH, targetFpsMilli / 1000.0);

    uint64_t loopFrames = 0;
    while (true) {
        pthread_mutex_lock(&st->lock);
        bool stop = st->stopRequested;
        bool wantStill = (st->stillPending > 0);
        uint32_t desiredFpsMilli = 30000u;
        uint32_t desiredMode = select_hw_mode_for_stream(st, maxSlotBytes, false, &desiredFpsMilli);
        bool reconfig = st->modeReconfigRequested && (desiredMode != activeMode);
        st->modeReconfigRequested = false;
        pthread_mutex_unlock(&st->lock);

        if (stop) break;

        if (reconfig) {
            if (qcam_iokit_start(st->sensorIdx, desiredMode, geom)) {
                activeMode = desiredMode;
                srcW = static_cast<uint32_t>(geom[0]);
                srcH = static_cast<uint32_t>(geom[1]);
                srcStride = static_cast<uint32_t>(geom[2]);
                bayer = static_cast<uint8_t>(geom[3]);
                minVts = static_cast<uint32_t>(geom[4]);
                lineNs = static_cast<uint32_t>(geom[5]);
                gainUnity = static_cast<uint32_t>(geom[6]);
                gainMax = static_cast<uint32_t>(geom[7]);
                targetFpsMilli = desiredFpsMilli;
                uint32_t newVts = spec && activeMode < spec->mode_count
                    ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli)
                    : minVts;
                (void)qcam_iokit_set_exposure(800u, 1024u, newVts);
                qcam_log("STREAM_RECONFIG sensor=%u mode=%u %ux%u fps=%.1f",
                         st->sensorIdx, activeMode, srcW, srcH, targetFpsMilli / 1000.0);
            }
        } else if (desiredFpsMilli != targetFpsMilli) {
            targetFpsMilli = desiredFpsMilli;
        }

        uint64_t frameOut[8]{};
        int arc = qcam_iokit_acquire(250u, frameOut);
        if (arc == 1) continue;
        if (arc != 0) break;

        uint32_t ringSlot = static_cast<uint32_t>(frameOut[0]);
        uint64_t tsMach = frameOut[2];
        uint32_t expLines = static_cast<uint32_t>(frameOut[3]);
        uint32_t gain = static_cast<uint32_t>(frameOut[4]);
        size_t slotSz = 0;
        const uint8_t *raw10 = qcam_iokit_slot_ptr(ringSlot, &slotSz);
        size_t frameBytes = static_cast<size_t>(frameOut[7]);

        if (raw10 && frameBytes <= slotSz) {
            if ((loopFrames % 4u) == 0u) {
                qcom_isp_update_stats_raw10(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel, &isp);
            }
            double fpsVal = static_cast<double>(targetFpsMilli) / 1000.0;
            bool m0 = deliver_to_output(st, 0, raw10, frameBytes, srcW, srcH, srcStride, bayer,
                                        tsMach, expLines, gain, lineNs, gainUnity, fpsVal, &isp, false);
            bool m1 = deliver_to_output(st, 1, raw10, frameBytes, srcW, srcH, srcStride, bayer,
                                        tsMach, expLines, gain, lineNs, gainUnity, fpsVal, &isp, false);
            bool metalUsed = m0 || m1;

            bool consumeStill = false;
            if (wantStill) {
                pthread_mutex_lock(&st->lock);
                if (st->stillPending > 0) {
                    --st->stillPending;
                    consumeStill = true;
                }
                pthread_mutex_unlock(&st->lock);
            }
            if (consumeStill) {
                (void)deliver_to_output(st, 2, raw10, frameBytes, srcW, srcH, srcStride, bayer,
                                        tsMach, expLines, gain, lineNs, gainUnity, fpsVal, &isp, true);
            }

            ++loopFrames;
            if (loopFrames == 1u || loopFrames == 10u || (loopFrames % 30u) == 0u) {
                const uint32_t pts[5][2] = {
                    {srcW / 4u, srcH / 4u},
                    {(srcW * 3u) / 4u, srcH / 4u},
                    {srcW / 2u, srcH / 2u},
                    {srcW / 4u, (srcH * 3u) / 4u},
                    {(srcW * 3u) / 4u, (srcH * 3u) / 4u},
                };
                uint32_t rawMin = 1023u, rawMax = 0u, rawMid = 0u;
                for (int pi = 0; pi < 5; ++pi) {
                    uint32_t rv = sample_raw10_at(raw10, srcStride, pts[pi][0], pts[pi][1]);
                    if (rv < rawMin) rawMin = rv;
                    if (rv > rawMax) rawMax = rv;
                    if (pi == 2) rawMid = rv;
                }
                qcam_log("PREVIEW_HB sensor=%u mode=%u f=%llu p=%llu yAvg=%u raw=%u/%u/%u exp=%u gain=%u metal=%d",
                         st->sensorIdx, activeMode,
                         (unsigned long long)loopFrames, (unsigned long long)st->photosGiven,
                         st->lastYAvg, rawMin, rawMid, rawMax, expLines, gain, metalUsed ? 1 : 0);
            }
            if ((loopFrames % 4u) == 0u) {
                uint32_t targetVts = spec && activeMode < spec->mode_count
                    ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli)
                    : minVts;
                uint32_t newExp = expLines, newGain = gain, newVts = targetVts;
                if (qcom_isp_ae_update(&isp, expLines, gain, minVts, targetVts, gainUnity, gainMax,
                                       &newExp, &newGain, &newVts)) {
                    (void)qcam_iokit_set_exposure(newExp, newGain, newVts);
                }
            }
        }
        (void)qcam_iokit_release(ringSlot);
    }

    (void)qcam_iokit_stop();
    qcam_log("STREAM_STOP sensor=%u frames=%llu photos=%llu",
             st->sensorIdx, (unsigned long long)loopFrames, (unsigned long long)st->photosGiven);
    return nullptr;
}

static OSStatus start_stream_internal(void *streamObj) {
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(streamObj));
    if (!st) return kIOReturnBadArgument;

    pthread_mutex_lock(&gActiveLock);
    if (gActiveStreamObj && gActiveStreamObj != streamObj) {
        stop_stream_internal(gActiveStreamObj);
    }
    pthread_mutex_lock(&st->lock);
    if (st->threadRunning) {
        pthread_mutex_unlock(&st->lock);
        pthread_mutex_unlock(&gActiveLock);
        return 0;
    }
    st->active = true;
    st->stopRequested = false;
    int rc = pthread_create(&st->thread, nullptr, stream_worker, st);
    if (rc == 0) {
        st->threadRunning = true;
        gActiveStream = st;
        gActiveStreamObj = streamObj;
    } else {
        st->active = false;
    }
    pthread_mutex_unlock(&st->lock);
    pthread_mutex_unlock(&gActiveLock);
    return rc == 0 ? 0 : -12780;
}

static OSStatus stop_stream_internal(void *streamObj) {
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(streamObj));
    if (!st) return 0;

    pthread_t th = nullptr;
    bool join = false;
    pthread_mutex_lock(&st->lock);
    if (st->threadRunning) {
        st->stopRequested = true;
        th = st->thread;
        st->threadRunning = false;
        st->active = false;
        join = true;
    }
    pthread_mutex_unlock(&st->lock);

    if (join) {
        pthread_join(th, nullptr);
        post_stream_notification(streamObj, gSyms.notifStreamStopped);
    }

    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; ++i) {
        release_output_held_locked(&st->outputs[i]);
    }
    pthread_mutex_unlock(&st->lock);

    if (gActiveStreamObj == streamObj) {
        gActiveStream = nullptr;
        gActiveStreamObj = nullptr;
    }
    return 0;
}

static void stream_invalidate(void *obj) { (void)stop_stream_internal(obj); }

static void stream_finalize(void *obj) {
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!st) return;
    (void)stop_stream_internal(obj);
    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; ++i) {
        release_output_held_locked(&st->outputs[i]);
        if (st->outputs[i].config) {
            CFRelease(st->outputs[i].config);
            st->outputs[i].config = nullptr;
        }
        if (st->outputs[i].handlerBlock) {
            Block_release(st->outputs[i].handlerBlock);
            st->outputs[i].handlerBlock = nullptr;
        }
    }
    pthread_mutex_unlock(&st->lock);
    if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
    if (st->supportedFormats) CFRelease(st->supportedFormats);
    if (st->supportedProps) CFRelease(st->supportedProps);
    pthread_mutex_destroy(&st->lock);
}

static CFStringRef stream_description(void *obj) {
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    return CFStringCreateWithFormat(kCFAllocatorDefault, nullptr,
                                    CFSTR("<QCamCaptureStream: %s>"),
                                    st && st->profile ? st->profile->name : "unknown");
}

static OSStatus stream_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    (void)alloc;
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!st || !key || !valOut) return -12780;

    CFTypeRef *out = static_cast<CFTypeRef *>(valOut);
    *out = nullptr;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    StreamProp prop = static_cast<StreamProp>(reinterpret_cast<intptr_t>(CFDictionaryGetValue(gStreamPropMap, key)));
    switch (prop) {
    case StreamProp::SupportedPropertiesDictionary:
        *out = CFRetain(st->supportedProps);
        return 0;
    case StreamProp::PortType:
        *out = CFRetain(st->sensorIdx == 0u ? gSyms.portBack : gSyms.portFront);
        return 0;
    case StreamProp::UniqueID:
        *out = CFStringCreateWithFormat(
            kCFAllocatorDefault, nullptr, CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:%u"),
            st->sensorIdx);
        return 0;
    case StreamProp::ModelID:
        *out = CFStringCreateWithCString(kCFAllocatorDefault, st->profile->name, kCFStringEncodingUTF8);
        return 0;
    case StreamProp::NonLocalizedName:
    case StreamProp::LocalizedName:
        *out = CFStringCreateWithCString(
            kCFAllocatorDefault,
            st->sensorIdx == 0u ? "Back Camera" : "Front Ultra Wide Camera",
            kCFStringEncodingUTF8);
        return 0;
    case StreamProp::Manufacturer:
        *out = CFRetain(CFSTR("Apple Inc."));
        return 0;
    case StreamProp::SupportedFormatsArray:
        *out = CFRetain(st->supportedFormats);
        return 0;
    case StreamProp::FocalLength: {
        double v = st->profile->focalLengthMm;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case StreamProp::LensFNumber: {
        double v = st->profile->fNumber;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case StreamProp::PixelSize: {
        double v = st->profile->pixelSizeUm;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case StreamProp::MaxZoomFactor: {
        double v = 8.0;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case StreamProp::SupportedColorSpaces: {
        int32_t cs = 0;
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &cs);
        CFTypeRef arr[1] = {n};
        *out = CFArrayCreate(kCFAllocatorDefault, arr, 1, &kCFTypeArrayCallBacks);
        if (n) CFRelease(n);
        return 0;
    }
    case StreamProp::HasAutoFocusPositionSensor:
        *out = kCFBooleanFalse;
        return 0;
    case StreamProp::Clock:
        *out = CFRetain(CMClockGetHostTimeClock());
        return 0;
    case StreamProp::FormatIndex:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->formatIndex);
        return 0;
    case StreamProp::MinimumFrameRate:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->minFps);
        return 0;
    case StreamProp::MaximumFrameRate:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->maxFps);
        return 0;
    case StreamProp::MaximumAllowedFrameRate: {
        double v = st->maxAllowedFps > 0.0 ? st->maxAllowedFps : st->maxFps;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case StreamProp::ZoomFactor:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->zoomFactor);
        return 0;
    case StreamProp::ExposureBias:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->exposureBias);
        return 0;
    case StreamProp::ColorSpace:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->colorSpace);
        return 0;
    case StreamProp::DeviceOrientation:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->orientation);
        return 0;
    case StreamProp::FlashMode:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->flashMode);
        return 0;
    case StreamProp::TorchLevel:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &st->torchLevel);
        return 0;
    case StreamProp::DeferAdditionOfAttachments:
        *out = st->deferAttachments ? kCFBooleanTrue : kCFBooleanFalse;
        return 0;
    case StreamProp::HighCurrentTorchEnabled:
    case StreamProp::FaceDetectionEnabled:
    case StreamProp::ChromaNoiseReductionEnabled:
    case StreamProp::TemporalNoiseReductionEnabled:
    case StreamProp::MultipleOutputSupportEnabled:
    case StreamProp::LimitAERange:
        *out = CFRetain(kCFBooleanFalse);
        return 0;
    case StreamProp::MemoryPoolID:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->memoryPoolId);
        return 0;
    case StreamProp::VideoRecordingInProgress:
        *out = st->videoRecordingInProgress ? kCFBooleanTrue : kCFBooleanFalse;
        return 0;
    case StreamProp::VideoOutputsEnabled:
    case StreamProp::VideoOutputConfigurations: {
        const bool isEnabledQuery = (prop == StreamProp::VideoOutputsEnabled);
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        pthread_mutex_lock(&st->lock);
        for (int i = 0; i < 4; ++i) {
            CFStringRef ok = CFStringCreateWithCString(kCFAllocatorDefault, st->outputs[i].name, kCFStringEncodingUTF8);
            if (ok) {
                if (isEnabledQuery) {
                    CFDictionarySetValue(d, ok, st->outputs[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
                } else if (st->outputs[i].config) {
                    CFDictionarySetValue(d, ok, st->outputs[i].config);
                }
                CFRelease(ok);
            }
        }
        pthread_mutex_unlock(&st->lock);
        *out = d;
        return 0;
    }
    case StreamProp::VideoOutputsColorInfo: {
        if (st->outputsColorInfo) {
            *out = CFRetain(st->outputsColorInfo);
            return 0;
        }
        CFDictionaryRef ci = nullptr;
        Class vfCls = objc_getClass("BWVideoFormat");
        SEL pbaSel = sel_registerName("pixelBufferAttachmentsForColorSpaceProperties:");
        if (vfCls && class_getClassMethod(vfCls, pbaSel)) {
            id d1 = reinterpret_cast<id (*)(id, SEL, int)>(objc_msgSend)(vfCls, pbaSel, 1);
            if (d1) ci = static_cast<CFDictionaryRef>(CFRetain((__bridge CFTypeRef)d1));
        }
        if (!ci) {
            CFMutableDictionaryRef mci = CFDictionaryCreateMutable(
                kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(mci, CFSTR("CVImageBufferColorPrimaries"), CFSTR("ITU_R_709_2"));
            CFDictionarySetValue(mci, CFSTR("CVImageBufferTransferFunction"), CFSTR("ITU_R_709_2"));
            CFDictionarySetValue(mci, CFSTR("CVImageBufferYCbCrMatrix"), CFSTR("ITU_R_601_4"));
            ci = mci;
        }
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (size_t i = 0; i < sizeof(kOutputSlots) / sizeof(kOutputSlots[0]); ++i) {
            CFStringRef ok = CFStringCreateWithCString(kCFAllocatorDefault, kOutputSlots[i].key, kCFStringEncodingUTF8);
            if (ok) {
                CFDictionarySetValue(d, ok, ci);
                CFRelease(ok);
            }
        }
        CFRelease(ci);
        *out = d;
        return 0;
    }
    default:
        log_unhandled_prop_once("STR_UNHANDLED_PROP", st->sensorIdx, key);
        return -12783;
    }
}

static void merge_output_config_locked(OutputSlot *slot, CFDictionaryRef incoming) {
    CFMutableDictionaryRef merged = slot->config
        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, slot->config)
        : CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                      &kCFTypeDictionaryKeyCallBacks,
                                      &kCFTypeDictionaryValueCallBacks);
    if (!merged) return;
    CFIndex icnt = CFDictionaryGetCount(incoming);
    if (icnt > 0) {
        const void **ik = static_cast<const void **>(calloc(static_cast<size_t>(icnt), sizeof(void *)));
        const void **iv = static_cast<const void **>(calloc(static_cast<size_t>(icnt), sizeof(void *)));
        if (ik && iv) {
            CFDictionaryGetKeysAndValues(incoming, ik, iv);
            for (CFIndex j = 0; j < icnt; ++j) {
                if (ik[j] && iv[j]) {
                    CFDictionarySetValue(merged, ik[j], iv[j]);
                }
            }
        }
        free(ik);
        free(iv);
    }
    if (slot->config) CFRelease(slot->config);
    slot->config = merged;
}

static void apply_output_dict_setting(StreamStorage *st, StreamProp prop, CFDictionaryRef d) {
    CFIndex cnt = CFDictionaryGetCount(d);
    if (cnt <= 0) return;
    const void **keys = static_cast<const void **>(calloc(static_cast<size_t>(cnt), sizeof(void *)));
    const void **vals = static_cast<const void **>(calloc(static_cast<size_t>(cnt), sizeof(void *)));
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return;
    }
    static std::atomic<int> cfgLogCnt{0};
    CFDictionaryGetKeysAndValues(d, keys, vals);
    pthread_mutex_lock(&st->lock);
    for (CFIndex i = 0; i < cnt; ++i) {
        int sidx = find_output_slot(keys[i]);
        if (sidx < 0 || !vals[i]) continue;
        if (prop == StreamProp::VideoOutputConfigurations && CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
            merge_output_config_locked(&st->outputs[sidx], static_cast<CFDictionaryRef>(vals[i]));
        } else if (prop == StreamProp::VideoOutputsEnabled && CFGetTypeID(vals[i]) == CFBooleanGetTypeID()) {
            bool prevEn = st->outputs[sidx].enabled;
            bool newEn = CFBooleanGetValue(static_cast<CFBooleanRef>(vals[i]));
            st->outputs[sidx].enabled = newEn;
            if (newEn != prevEn || cfgLogCnt.fetch_add(1) < 16) {
                qcam_log("OUT_CFG sensor=%u slot=%d en=%d handler=%d",
                         st->sensorIdx, sidx,
                         st->outputs[sidx].enabled ? 1 : 0,
                         st->outputs[sidx].handlerBlock ? 1 : 0);
            }
        } else if (prop == StreamProp::VideoOutputHandlers && CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
            CFTypeRef blk = CFDictionaryGetValue(static_cast<CFDictionaryRef>(vals[i]), CFSTR("PixelBufferHandler"));
            if (st->outputs[sidx].handlerBlock) {
                Block_release(st->outputs[sidx].handlerBlock);
                st->outputs[sidx].handlerBlock = nullptr;
            }
            Class nsBlockCls = objc_getClass("NSBlock");
            if (blk && blk != kCFNull && CFGetTypeID(blk) != CFNullGetTypeID() &&
                (!nsBlockCls || [(__bridge id)blk isKindOfClass:nsBlockCls])) {
                st->outputs[sidx].handlerBlock = Block_copy(const_cast<void *>(blk));
            }
            if (cfgLogCnt.fetch_add(1) < 16) {
                qcam_log("OUT_CFG sensor=%u slot=%d en=%d handler=%d",
                         st->sensorIdx, sidx,
                         st->outputs[sidx].enabled ? 1 : 0,
                         st->outputs[sidx].handlerBlock ? 1 : 0);
            }
        }
    }
    pthread_mutex_unlock(&st->lock);
    free(keys);
    free(vals);
}

static OSStatus stream_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!st || !key) return -12780;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    StreamProp prop = static_cast<StreamProp>(reinterpret_cast<intptr_t>(CFDictionaryGetValue(gStreamPropMap, key)));
    const CFTypeID numType = CFNumberGetTypeID();
    const CFTypeID boolType = CFBooleanGetTypeID();
    const CFTypeID dictType = CFDictionaryGetTypeID();

    switch (prop) {
    case StreamProp::FormatIndex:
        if (val && CFGetTypeID(val) == numType) {
            int32_t idx = 0;
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &idx);
            CFIndex cnt = CFArrayGetCount(st->supportedFormats);
            if (idx < 0 || idx >= cnt) idx = 0;
            pthread_mutex_lock(&st->lock);
            st->formatIndex = idx;
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case StreamProp::MinimumFrameRate:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &st->minFps);
        }
        return 0;
    case StreamProp::MaximumFrameRate:
        if (val && CFGetTypeID(val) == numType) {
            pthread_mutex_lock(&st->lock);
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &st->maxFps);
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case StreamProp::MaximumAllowedFrameRate:
        if (val && CFGetTypeID(val) == numType) {
            pthread_mutex_lock(&st->lock);
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &st->maxAllowedFps);
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case StreamProp::VideoRecordingInProgress:
        if (val && CFGetTypeID(val) == boolType) {
            bool prev = st->videoRecordingInProgress;
            st->videoRecordingInProgress = CFBooleanGetValue(static_cast<CFBooleanRef>(val));
            gVideoRecActive.store(st->videoRecordingInProgress);
            qcam_log("VIDEO_REC_STATE sensor=%u rec=%d", st->sensorIdx, st->videoRecordingInProgress ? 1 : 0);
            if (prev && !st->videoRecordingInProgress) {
                qcam_schedule_video_finish();
            }
        }
        return 0;
    case StreamProp::StillImageCaptureNow: {
        pthread_mutex_lock(&st->lock);
        uint32_t pend = ++st->stillPending;
        pthread_mutex_unlock(&st->lock);
        qcam_log("STILL_REQUESTED sensor=%u pending=%u", st->sensorIdx, pend);
        return 0;
    }
    case StreamProp::ZoomFactor:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &st->zoomFactor);
        }
        return 0;
    case StreamProp::ExposureBias:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat64Type, &st->exposureBias);
        }
        return 0;
    case StreamProp::ColorSpace:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &st->colorSpace);
        }
        return 0;
    case StreamProp::DeviceOrientation:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &st->orientation);
        }
        return 0;
    case StreamProp::FlashMode:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &st->flashMode);
        }
        return 0;
    case StreamProp::MemoryPoolID:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &st->memoryPoolId);
        }
        return 0;
    case StreamProp::TorchLevel:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberFloat32Type, &st->torchLevel);
        }
        return 0;
    case StreamProp::DeferAdditionOfAttachments:
        if (val && CFGetTypeID(val) == boolType) {
            st->deferAttachments = CFBooleanGetValue(static_cast<CFBooleanRef>(val));
        }
        return 0;
    case StreamProp::VideoOutputsColorInfo:
        if (val && CFGetTypeID(val) == dictType) {
            if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
            st->outputsColorInfo = static_cast<CFDictionaryRef>(CFRetain(val));
        }
        return 0;
    case StreamProp::VideoOutputConfigurations:
    case StreamProp::VideoOutputsEnabled:
    case StreamProp::VideoOutputHandlers:
        if (val && CFGetTypeID(val) == dictType) {
            apply_output_dict_setting(st, prop, static_cast<CFDictionaryRef>(val));
        }
        return 0;
    default:
        return 0;
    }
}

static OSStatus stream_add_attachments(void *obj, CMSampleBufferRef sbuf, CFDictionaryRef options) {
    (void)obj;
    (void)options;
    CVImageBufferRef pb = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : nullptr;
    if (pb && sbuf) {
        if (gMeta.attMeta) {
            if (CFTypeRef meta = CVBufferCopyAttachment(pb, gMeta.attMeta, nullptr)) {
                CMSetAttachment(sbuf, gMeta.attMeta, meta, kCMAttachmentMode_ShouldPropagate);
                CFRelease(meta);
            }
        }
        if (gMeta.attOrigPts) {
            if (CFTypeRef opts = CVBufferCopyAttachment(pb, gMeta.attOrigPts, nullptr)) {
                CMSetAttachment(sbuf, gMeta.attOrigPts, opts, kCMAttachmentMode_ShouldPropagate);
                CFRelease(opts);
            }
        }
    }
    return 0;
}

static const QCamCMBaseVTable kStreamBaseVTable = {
    1,
    sizeof(StreamStorage),
    nullptr,
    stream_invalidate,
    stream_finalize,
    stream_description,
    stream_copy_property,
    stream_set_property,
    nullptr,
    nullptr,
};

static const QCamStreamDerivedVTable kStreamDerivedVTable = {
    2,
    start_stream_internal,
    stop_stream_internal,
    stream_add_attachments,
};

static const QCamStreamObjectVTable kStreamVTable = {
    0,
    &kStreamBaseVTable,
    &kStreamDerivedVTable,
};

static void *create_stream(CFAllocatorRef alloc, uint32_t sensorIdx) {
    void *obj = nullptr;
    if (gSyms.CMDerivedObjectCreate(alloc, &kStreamVTable, gSyms.FigCaptureStreamGetClassID(), &obj) != 0 || !obj) {
        return nullptr;
    }
    StreamStorage *st = static_cast<StreamStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    memset(st, 0, sizeof(*st));
    st->selfObj = obj;
    st->sensorIdx = sensorIdx;
    st->profile = &qcom_active_camera_profile()->sensors[sensorIdx];
    pthread_mutex_init(&st->lock, nullptr);
    st->minFps = 2.0;
    st->maxFps = 30.0;
    st->maxAllowedFps = 30.0;
    st->zoomFactor = 1.0;

    const QcomCamFormatSpec *specs = (sensorIdx == 0u) ? kQcomRearFormats : kQcomFrontFormats;
    uint32_t specCnt = (sensorIdx == 0u) ? qcom_cam_rear_format_count() : qcom_cam_front_format_count();
    CFMutableArrayRef fmts = CFArrayCreateMutable(alloc, static_cast<CFIndex>(specCnt), &kCFTypeArrayCallBacks);
    for (uint32_t i = 0; i < specCnt; ++i) {
        CFDictionaryRef fd = build_format_dict_from_spec(st->profile, &specs[i]);
        if (fd) {
            CFArrayAppendValue(fmts, fd);
            CFRelease(fd);
        }
    }
    st->supportedFormats = fmts;
    st->supportedProps = build_supported_props_dict(
        kStreamProps, sizeof(kStreamProps) / sizeof(kStreamProps[0]));
    st->outputs[0].name = "PrimaryScaler";
    st->outputs[1].name = "SecondaryScaler";
    st->outputs[2].name = "StillImage";
    st->outputs[3].name = "StillImageRaw";
    return obj;
}

static void device_invalidate(void *obj) {
    DeviceStorage *d = static_cast<DeviceStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!d) return;
    if (d->streams) {
        CFIndex n = CFArrayGetCount(d->streams);
        for (CFIndex i = 0; i < n; ++i) {
            (void)stop_stream_internal(const_cast<void *>(CFArrayGetValueAtIndex(d->streams, i)));
        }
    }
}

static void device_finalize(void *obj) {
    DeviceStorage *d = static_cast<DeviceStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!d) return;
    device_invalidate(obj);
    if (d->streams) CFRelease(d->streams);
    if (d->supportedProps) CFRelease(d->supportedProps);
}

static CFStringRef device_description(void *obj) {
    (void)obj;
    return static_cast<CFStringRef>(CFRetain(CFSTR("<QCamCaptureDevice: SM8650 Dual Camera>")));
}

static OSStatus device_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    (void)alloc;
    DeviceStorage *d = static_cast<DeviceStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!d || !key || !valOut) return -12780;

    CFTypeRef *out = static_cast<CFTypeRef *>(valOut);
    *out = nullptr;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    DeviceProp prop = static_cast<DeviceProp>(reinterpret_cast<intptr_t>(CFDictionaryGetValue(gDevicePropMap, key)));
    switch (prop) {
    case DeviceProp::SupportedPropertiesDictionary:
        *out = CFRetain(d->supportedProps);
        return 0;
    case DeviceProp::StreamArray:
        *out = CFRetain(d->streams);
        return 0;
    case DeviceProp::Clock:
        *out = CFRetain(CMClockGetHostTimeClock());
        return 0;
    case DeviceProp::SupportedSynchronizedStreamsGroups:
        *out = CFArrayCreate(kCFAllocatorDefault, nullptr, 0, &kCFTypeArrayCallBacks);
        return 0;
    case DeviceProp::MemoryPoolID:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &d->memoryPoolId);
        return 0;
    case DeviceProp::ClientIsActive:
        *out = d->clientActive ? kCFBooleanTrue : kCFBooleanFalse;
        return 0;
    default:
        log_unhandled_prop_once("DEV_UNHANDLED_PROP", 0u, key);
        return -12783;
    }
}

static OSStatus device_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    DeviceStorage *d = static_cast<DeviceStorage *>(gSyms.CMBaseObjectGetDerivedStorage(obj));
    if (!d || !key) return -12780;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    DeviceProp prop = static_cast<DeviceProp>(reinterpret_cast<intptr_t>(CFDictionaryGetValue(gDevicePropMap, key)));
    switch (prop) {
    case DeviceProp::MemoryPoolID:
        if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
            CFNumberGetValue(static_cast<CFNumberRef>(val), kCFNumberSInt32Type, &d->memoryPoolId);
        }
        return 0;
    case DeviceProp::ClientIsActive:
        if (val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
            d->clientActive = CFBooleanGetValue(static_cast<CFBooleanRef>(val));
        }
        return 0;
    default:
        return 0;
    }
}

static OSStatus device_request_streams(void *dev, CFArrayRef streams, CFDictionaryRef options) {
    (void)dev;
    (void)streams;
    (void)options;
    return 0;
}

static OSStatus device_relinquish_streams(void *dev, CFArrayRef streams) {
    (void)dev;
    if (streams) {
        CFIndex n = CFArrayGetCount(streams);
        for (CFIndex i = 0; i < n; ++i) {
            (void)stop_stream_internal(const_cast<void *>(CFArrayGetValueAtIndex(streams, i)));
        }
    }
    return 0;
}

static const QCamCMBaseVTable kDeviceBaseVTable = {
    1,
    sizeof(DeviceStorage),
    nullptr,
    device_invalidate,
    device_finalize,
    device_description,
    device_copy_property,
    device_set_property,
    nullptr,
    nullptr,
};

static const QCamDeviceDerivedVTable kDeviceDerivedVTable = {
    3,
    nullptr,
    device_request_streams,
    device_relinquish_streams,
};

static const QCamDeviceObjectVTable kDeviceVTable = {
    0,
    &kDeviceBaseVTable,
    &kDeviceDerivedVTable,
};

}  // namespace

extern "C" const QCamCMCaptureSymbols *qcam_cmcapture_symbols(void) {
    pthread_once(&gSymsOnce, load_symbols_once);
    return &gSyms;
}

extern "C" void qcam_set_video_recording_active(bool active) {
    gVideoRecActive.store(active);
}

extern "C" bool qcam_is_video_recording_active(void) {
    return gVideoRecActive.load();
}

extern "C" void qcam_set_target_fps(uint32_t fpsMilli) {
    gTargetFpsOverrideMilli.store(fpsMilli);
}

extern "C" void qcam_notify_mscsn_node(void *node) {
    gMscsnNode.store(node);
}

extern "C" void *qcam_get_mscsn_node(void) {
    return gMscsnNode.load();
}

extern "C" void qcam_notify_still_emitted(void) {
    gStillEmitted.store(true);
}

extern "C" void qcam_notify_fcoord_emitted_video(void) {
    gFcoordEmittedVideo.store(true);
}

extern "C" bool qcam_consume_fcoord_emitted_video(void) {
    return gFcoordEmittedVideo.exchange(false);
}

extern "C" OSStatus qcam_device_create(CFAllocatorRef alloc, CFDictionaryRef options, void **deviceOut) {
    (void)options;
    if (!deviceOut) return -12780;
    *deviceOut = nullptr;

    const QCamCMCaptureSymbols *syms = qcam_cmcapture_symbols();
    if (!qcam_iokit_open(10000) || !syms->loaded) {
        qcam_log("DEV_CREATE_FAIL syms=%d", syms->loaded ? 1 : 0);
        return -12782;
    }

    void *dev = nullptr;
    OSStatus st = syms->CMDerivedObjectCreate(alloc, &kDeviceVTable, syms->FigCaptureDeviceGetClassID(), &dev);
    if (st != 0 || !dev) {
        qcam_log("DEV_OBJ_FAIL st=%d", static_cast<int>(st));
        return st ? st : -12780;
    }
    DeviceStorage *d = static_cast<DeviceStorage *>(syms->CMBaseObjectGetDerivedStorage(dev));
    memset(d, 0, sizeof(*d));
    d->streamObjs[0] = create_stream(alloc, 0u);
    d->streamObjs[1] = create_stream(alloc, 1u);
    if (!d->streamObjs[0] || !d->streamObjs[1]) {
        if (d->streamObjs[0]) CFRelease(d->streamObjs[0]);
        if (d->streamObjs[1]) CFRelease(d->streamObjs[1]);
        CFRelease(dev);
        return -12780;
    }
    CFTypeRef arr[2] = {d->streamObjs[0], d->streamObjs[1]};
    d->streams = CFArrayCreate(alloc, arr, 2, &kCFTypeArrayCallBacks);
    CFRelease(d->streamObjs[0]);
    CFRelease(d->streamObjs[1]);
    d->supportedProps = build_supported_props_dict(
        kDeviceProps, sizeof(kDeviceProps) / sizeof(kDeviceProps[0]));
    *deviceOut = dev;
    qcam_log("DEV_CREATE_OK sensors=%u", qcom_active_camera_profile()->sensorCount);
    return 0;
}
