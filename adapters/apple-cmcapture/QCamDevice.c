/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 FigCaptureDevice & FigCaptureStream with async Metal preview, 1-pass BGRA still, AF, Zoom, and Flash. */

#include "ActiveModel.h"
#include "AeAwbControl.h"
#include "AfControl.h"
#include "CameraRing.h"
#include "CameraSession.h"
#include "CmCaptureProfile.h"
#include "CmCaptureVtables.h"
#include "FormatCatalog.h"
#include "QCamIokitClient.h"
#include "QcomCameraAbi.h"
#include "QcomCameraIsp.h"
#include "SensorRegistry.h"
#include "ZoomController.h"

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOReturn.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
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
    CFStringRef lensPos;
    CFStringRef aeStable;
    CFStringRef aeLocked;
    CFStringRef awbStable;
    CFStringRef awbLocked;
    CFStringRef afLocked;
    CFStringRef zoomFactor;
    CFStringRef rawW;
    CFStringRef rawH;
} MetaKeys;

static QCamCMCaptureSymbols gSyms = {0};
static MetaKeys gMeta = {0};
static pthread_once_t gSymsOnce = PTHREAD_ONCE_INIT;

static _Atomic bool gVideoRecActive = false;
static _Atomic bool gFcoordEmittedVideo = false;
static _Atomic uint32_t gTargetFpsOverrideMilli = 0u;
static _Atomic bool gStillEmitted = false;
static _Atomic int32_t gNextStillFlashMode = 0;
static _Atomic(void *) gMscsnNode = NULL;

static pthread_mutex_t gStillPoolLock = PTHREAD_MUTEX_INITIALIZER;
static CVPixelBufferPoolRef gStillBgraPool = NULL;
static uint32_t gStillBgraW = 0u;
static uint32_t gStillBgraH = 0u;

static CFStringRef load_cfstr_sym(const char *sym, CFStringRef fallback) {
    void *p = dlsym(RTLD_DEFAULT, sym);
    if (p) {
        CFStringRef v = *(CFStringRef *)p;
        if (v) return v;
    }
    return fallback;
}

static void load_symbols_once(void) {
    gSyms.CMDerivedObjectCreate = (OSStatus (*)(CFAllocatorRef, const void *, QCamCMClassID, void **))
        dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
    gSyms.CMBaseObjectGetDerivedStorage = (void *(*)(void *))
        dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
    gSyms.FigCaptureDeviceGetClassID = (QCamCMClassID (*)(void))
        dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
    gSyms.FigCaptureStreamGetClassID = (QCamCMClassID (*)(void))
        dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
    gSyms.CMNotificationCenterGetDefaultLocalCenter = (void *(*)(void))
        dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
    gSyms.CMNotificationCenterPostNotification =
        (void (*)(void *, CFStringRef, const void *, CFDictionaryRef))
        dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");

    gSyms.portBack = load_cfstr_sym("kFigCapturePortType_BackFacingCamera", CFSTR("PortTypeBack"));
    gSyms.portFront = load_cfstr_sym("kFigCapturePortType_FrontFacingSuperWideCamera", NULL);
    if (!gSyms.portFront) {
        gSyms.portFront = load_cfstr_sym("kFigCapturePortType_FrontFacingCamera", CFSTR("PortTypeFrontSuperWide"));
    }
    gSyms.notifStreamStarted = load_cfstr_sym("kFigCaptureStreamNotification_StreamStarted", CFSTR("StreamStarted"));
    gSyms.notifStreamStopped = load_cfstr_sym("kFigCaptureStreamNotification_StreamStopped", CFSTR("StreamStopped"));

    gMeta.attMeta = load_cfstr_sym("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary", CFSTR("MetadataDictionary"));
    gMeta.attOrigPts = load_cfstr_sym("kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp", CFSTR("OriginalPresentationTimeStamp"));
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
    gMeta.lensPos = load_cfstr_sym("kFigCaptureStreamMetadata_FocusPosition", CFSTR("FocusPosition"));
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
    if (center) gSyms.CMNotificationCenterPostNotification(center, name, streamObj, NULL);
}

/* ---------- Unified Table-Driven Property Metadata & Dispatch ---------- */

typedef enum {
    SP_SupportedProps = 1,
    SP_PortType,
    SP_UniqueID,
    SP_ModelID,
    SP_NonLocalizedName,
    SP_LocalizedName,
    SP_Manufacturer,
    SP_SupportedFormatsArray,
    SP_FocalLength,
    SP_LensFNumber,
    SP_PixelSize,
    SP_MaxZoomFactor,
    SP_SupportedColorSpaces,
    SP_HasAutoFocusPosSensor,
    SP_Clock,
    SP_FormatIndex,
    SP_MinFrameRate,
    SP_MaxFrameRate,
    SP_MaxAllowedFrameRate,
    SP_VideoOutConfigs,
    SP_VideoOutsEnabled,
    SP_VideoOutHandlers,
    SP_DeferAttachments,
    SP_TorchLevel,
    SP_TorchMode,
    SP_HighCurrentTorch,
    SP_ColorSpace,
    SP_ZoomFactor,
    SP_ExposureBias,
    SP_DeviceOrientation,
    SP_FlashMode,
    SP_StillCaptureNow,
    SP_LockAENow,
    SP_UnlockAENow,
    SP_LockAWBNow,
    SP_UnlockAWBNow,
    SP_MaxIntegrationTime,
    SP_AEMaxGain,
    SP_AEMinGain,
    SP_FaceDetectionEnabled,
    SP_VideoRecInProgress,
    SP_MemoryPoolID,
    SP_ChromaNREnabled,
    SP_TemporalNREnabled,
    SP_MultiOutputSupport,
    SP_VideoOutsColorInfo,
    SP_ControlRoi,
    SP_AEMeteringMode,
    SP_AEWindowParams,
    SP_Apply3AWindowSettings,
    SP_MaxFrameCoalescing,
    SP_LimitAERange,
    SP_TimeMachineSuspend,
    SP_TimeMachineResume,
    SP_AutoFocusNow,
    SP_ContinuousAutoFocusNow,
    SP_FocusNow,
    SP_PeakTrackingFocusNow,
    SP_LockAFNow,
    SP_ManualFocusNow,
    SP_AFWindowParams,
    SP_AutoFocusMode,
    SP_FocusPosition,
    SP_LensPosition,
} StreamProp;

typedef enum {
    DP_SupportedProps = 1,
    DP_StreamArray,
    DP_Clock,
    DP_ClientIsActive,
    DP_SyncStreamsGroups,
    DP_MemoryPoolID,
} DeviceProp;

typedef struct {
    intptr_t id;
    const char *key;
    const char *type;
    const char *access;
} PropDesc;

static const PropDesc kStreamProps[] = {
    {SP_SupportedProps, "SupportedPropertiesDictionary", NULL, NULL},
    {SP_PortType, "PortType", "String", "ReadOnly"},
    {SP_UniqueID, "UniqueID", "String", "ReadOnly"},
    {SP_ModelID, "ModelID", "String", "ReadOnly"},
    {SP_NonLocalizedName, "NonLocalizedName", "String", "ReadOnly"},
    {SP_LocalizedName, "LocalizedName", "String", "ReadOnly"},
    {SP_Manufacturer, "Manufacturer", "String", "ReadOnly"},
    {SP_SupportedFormatsArray, "SupportedFormatsArray", "Collection", "ReadOnly"},
    {SP_FocalLength, "FocalLength", "Number", "ReadOnly"},
    {SP_LensFNumber, "LensFNumber", "Number", "ReadOnly"},
    {SP_PixelSize, "PixelSize", "Number", "ReadOnly"},
    {SP_MaxZoomFactor, "MaxZoomFactor", "Number", "ReadOnly"},
    {SP_SupportedColorSpaces, "SupportedColorSpaces", "Collection", "ReadOnly"},
    {SP_HasAutoFocusPosSensor, "HasAutoFocusPositionSensor", "Boolean", "ReadOnly"},
    {SP_Clock, "Clock", "Clock", "ReadOnly"},
    {SP_FormatIndex, "FormatIndex", "Number", "ReadWrite"},
    {SP_MinFrameRate, "MinimumFrameRate", "Number", "ReadWrite"},
    {SP_MaxFrameRate, "MaximumFrameRate", "Number", "ReadWrite"},
    {SP_MaxAllowedFrameRate, "MaximumAllowedFrameRate", "Number", "ReadWrite"},
    {SP_VideoOutConfigs, "VideoOutputConfigurations", "Collection", "ReadWrite"},
    {SP_VideoOutsEnabled, "VideoOutputsEnabled", "Collection", "ReadWrite"},
    {SP_VideoOutHandlers, "VideoOutputHandlers", "Collection", "WriteOnly"},
    {SP_DeferAttachments, "DeferAdditionOfAttachments", "Boolean", "ReadWrite"},
    {SP_TorchLevel, "TorchLevel", "Number", "ReadWrite"},
    {SP_TorchMode, "TorchMode", "Number", "ReadWrite"},
    {SP_HighCurrentTorch, "HighCurrentTorchEnabled", "Boolean", "ReadWrite"},
    {SP_ColorSpace, "ColorSpace", "Number", "ReadWrite"},
    {SP_ZoomFactor, "ZoomFactor", "Number", "ReadWrite"},
    {SP_ExposureBias, "ExposureBias", "Number", "ReadWrite"},
    {SP_DeviceOrientation, "DeviceOrientation", "Number", "ReadWrite"},
    {SP_FlashMode, "FlashMode", "Number", "ReadWrite"},
    {SP_StillCaptureNow, "StillImageCaptureNow", "Collection", "WriteOnly"},
    {SP_LockAENow, "LockAENow", "Boolean", "WriteOnly"},
    {SP_UnlockAENow, "UnlockAENow", "Boolean", "WriteOnly"},
    {SP_LockAWBNow, "LockAWBNow", "Boolean", "WriteOnly"},
    {SP_UnlockAWBNow, "UnlockAWBNow", "Boolean", "WriteOnly"},
    {SP_MaxIntegrationTime, "MaxIntegrationTime", "Number", "ReadWrite"},
    {SP_AEMaxGain, "AEMaxGain", "Number", "ReadWrite"},
    {SP_AEMinGain, "AEMinGain", "Number", "ReadWrite"},
    {SP_FaceDetectionEnabled, "FaceDetectionEnabled", "Boolean", "ReadWrite"},
    {SP_VideoRecInProgress, "VideoRecordingInProgress", "Boolean", "ReadWrite"},
    {SP_MemoryPoolID, "MemoryPoolID", "Number", "ReadWrite"},
    {SP_ChromaNREnabled, "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {SP_TemporalNREnabled, "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite"},
    {SP_MultiOutputSupport, "MultipleOutputSupportEnabled", "Boolean", "ReadWrite"},
    {SP_VideoOutsColorInfo, "VideoOutputsColorInfo", "Collection", "ReadWrite"},
    {SP_ControlRoi, "RegionOfInterestForCameraControls", "Collection", "ReadWrite"},
    {SP_AEMeteringMode, "AEMeteringMode", "Number", "ReadWrite"},
    {SP_AEWindowParams, "AEWindowParams", "Collection", "ReadWrite"},
    {SP_Apply3AWindowSettings, "Apply3AWindowSettings", "Number", "ReadWrite"},
    {SP_MaxFrameCoalescing, "MaxFrameCoalescingDuration", "Number", "ReadWrite"},
    {SP_LimitAERange, "LimitAERange", "Boolean", "ReadWrite"},
    {SP_TimeMachineSuspend, "TimeMachineSuspendNow", "Boolean", "WriteOnly"},
    {SP_TimeMachineResume, "TimeMachineResumeNow", "Boolean", "WriteOnly"},
    {SP_AutoFocusNow, "AutoFocusNow", "Collection", "WriteOnly"},
    {SP_ContinuousAutoFocusNow, "ContinuousAutoFocusNow", "Collection", "WriteOnly"},
    {SP_FocusNow, "FocusNow", "Collection", "WriteOnly"},
    {SP_PeakTrackingFocusNow, "PeakTrackingFocusNow", "Collection", "WriteOnly"},
    {SP_LockAFNow, "LockAFNow", "Boolean", "WriteOnly"},
    {SP_ManualFocusNow, "ManualFocusNow", "Collection", "WriteOnly"},
    {SP_AFWindowParams, "AFWindowParams", "Collection", "ReadWrite"},
    {SP_AutoFocusMode, "AutoFocusMode", "Number", "ReadWrite"},
    {SP_FocusPosition, "FocusPosition", "Number", "ReadWrite"},
    {SP_LensPosition, "LensPosition", "Number", "ReadWrite"},
};

static const PropDesc kDeviceProps[] = {
    {DP_SupportedProps, "SupportedPropertiesDictionary", NULL, NULL},
    {DP_StreamArray, "StreamArray", "Collection", "ReadOnly"},
    {DP_Clock, "Clock", "Clock", "ReadOnly"},
    {DP_ClientIsActive, "ClientIsActive", "Boolean", "ReadWrite"},
    {DP_SyncStreamsGroups, "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly"},
    {DP_MemoryPoolID, "MemoryPoolID", "Number", "ReadWrite"},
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
    {0, "kFigCaptureStreamMetadata_FocusPosition", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AEStable", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AELocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AWBStable", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AWBLocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_AFLocked", "Collection", "ReadOnly"},
    {0, "kFigCaptureStreamMetadata_ZoomFactor", "Collection", "ReadOnly"},
};

static const PropDesc kOutputSlots[] = {
    {1, "PrimaryScaler", NULL, NULL},
    {2, "SecondaryScaler", NULL, NULL},
    {3, "StillImage", NULL, NULL},
    {4, "StillImageRaw", NULL, NULL},
};

static CFDictionaryRef gStreamPropMap = NULL;
static CFDictionaryRef gDevicePropMap = NULL;
static CFDictionaryRef gOutputSlotMap = NULL;
static pthread_once_t gMapsOnce = PTHREAD_ONCE_INIT;

static CFDictionaryRef build_id_map(const PropDesc *specs, size_t count) {
    CFMutableDictionaryRef m = CFDictionaryCreateMutable(
        kCFAllocatorDefault, (CFIndex)count, &kCFTypeDictionaryKeyCallBacks, NULL);
    for (size_t i = 0; i < count; ++i) {
        if (specs[i].id == 0) continue;
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, specs[i].key, kCFStringEncodingUTF8);
        if (k) {
            CFDictionarySetValue(m, k, (const void *)specs[i].id);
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
        kCFAllocatorDefault, (CFIndex)count,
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
    intptr_t id = (intptr_t)CFDictionaryGetValue(gOutputSlotMap, key);
    return (id >= 1 && id <= 4) ? (int)(id - 1) : -1;
}

static void dict_set_int(CFMutableDictionaryRef d, CFStringRef k, int32_t v) {
    if (!k) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    if (n) { CFDictionarySetValue(d, k, n); CFRelease(n); }
}

static void dict_set_double(CFMutableDictionaryRef d, CFStringRef k, double v) {
    if (!k) return;
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
    if (n) { CFDictionarySetValue(d, k, n); CFRelease(n); }
}

static void dict_set_bool(CFMutableDictionaryRef d, CFStringRef k, bool v) {
    if (k) CFDictionarySetValue(d, k, v ? kCFBooleanTrue : kCFBooleanFalse);
}

static CFDictionaryRef build_output_info_dict(uint32_t w, uint32_t h) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t fmts[7] = {'420f', '420v', 'BGRA', 'bxc8', 'bvc8', 'rgg4', 'bgg4'};
    CFTypeRef arrVals[7];
    for (int i = 0; i < 7; ++i) arrVals[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmts[i]);
    CFArrayRef pfArr = CFArrayCreate(kCFAllocatorDefault, arrVals, 7, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 7; ++i) CFRelease(arrVals[i]);
    CFDictionarySetValue(d, CFSTR("SupportedPixelFormats"), pfArr);
    CFRelease(pfArr);

    dict_set_int(d, CFSTR("NativeWidth"), (int32_t)w);
    dict_set_int(d, CFSTR("NativeHeight"), (int32_t)h);
    dict_set_double(d, CFSTR("MaxDownscaleFactor"), 16.0);
    dict_set_double(d, CFSTR("MaxScaleFactor"), 1.0);
    dict_set_double(d, CFSTR("MinScaleFactor"), 0.0625);
    dict_set_int(d, CFSTR("OutputWidthAlignmentRequirement"), 16);
    return d;
}

static CFDictionaryRef build_format_dict_from_spec(const QcomCamSensorProfile *p, const QcomCamFormatSpec *fs) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CMVideoFormatDescriptionRef fmtDesc = NULL;
    CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, '420f', (int32_t)fs->outW, (int32_t)fs->outH, NULL, &fmtDesc);
    if (fmtDesc) { CFDictionarySetValue(d, CFSTR("FormatDescription"), fmtDesc); CFRelease(fmtDesc); }
    dict_set_double(d, CFSTR("VideoMinFrameRate"), (double)fs->minFps);
    dict_set_double(d, CFSTR("VideoMaxFrameRate"), (double)fs->maxFps);
    dict_set_bool(d, CFSTR("VideoIsBinned"), fs->binned);
    dict_set_int(d, CFSTR("VideoBinningFactorHorizontal"), fs->binned ? 2 : 1);
    dict_set_int(d, CFSTR("VideoBinningFactorVertical"), fs->binned ? 2 : 1);
    dict_set_double(d, CFSTR("VideoFieldOfView"), p->position == QCOM_CAM_POS_FRONT ? 102.0 : 76.0);
    dict_set_int(d, CFSTR("VideoMinIntegrationTime"), 100);
    dict_set_int(d, CFSTR("VideoMaxIntegrationTime"), 66666);
    dict_set_int(d, CFSTR("VideoRawBitDepth"), 10);
    dict_set_int(d, CFSTR("VideoMaxWidth"), (int32_t)fs->outW);
    dict_set_int(d, CFSTR("VideoMaxHeight"), (int32_t)fs->outH);
    dict_set_bool(d, CFSTR("Experimental"), false);
    dict_set_int(d, CFSTR("SensorWidth"), (int32_t)fs->sensorW);
    dict_set_int(d, CFSTR("SensorHeight"), (int32_t)fs->sensorH);
    dict_set_double(d, CFSTR("ISOBase"), 50.0);
    dict_set_double(d, CFSTR("DefaultAEMaxGain"), 16.0);
    dict_set_int(d, CFSTR("SensorCropWidth"), (int32_t)fs->cropW);
    dict_set_int(d, CFSTR("SensorCropHeight"), (int32_t)fs->cropH);
    dict_set_int(d, CFSTR("PreGDCSensorCropWidth"), (int32_t)fs->preGdcW);
    dict_set_int(d, CFSTR("PreGDCSensorCropHeight"), (int32_t)fs->preGdcH);
    dict_set_int(d, CFSTR("PostGDCCropWidth"), (int32_t)fs->postGdcW);
    dict_set_int(d, CFSTR("PostGDCCropHeight"), (int32_t)fs->postGdcH);
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeWidth"), (int32_t)fs->postGdcW);
    dict_set_int(d, CFSTR("GeometricDistortionCorrectedNativeHeight"), (int32_t)fs->postGdcH);
    if (fs->sifr) dict_set_bool(d, CFSTR("SIFREnabled"), true);
    if (fs->hqW > 0 && fs->hqH > 0) {
        dict_set_int(d, CFSTR("HighQualitySensorWidth"), (int32_t)fs->hqW);
        dict_set_int(d, CFSTR("HighQualitySensorHeight"), (int32_t)fs->hqH);
    }
    /* Advertise native high-res still dimensions so Camera.app enables photo-while-recording UI. */
    dict_set_int(d, CFSTR("HighResStillImageWidth"), (int32_t)fs->outW);
    dict_set_int(d, CFSTR("HighResStillImageHeight"), (int32_t)fs->outH);
    if (fs->afSystem > 0) dict_set_int(d, CFSTR("AutoFocusSystem"), fs->afSystem);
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

typedef struct {
    const char *name;
    CFDictionaryRef config;
    bool enabled;
    void *handlerBlock;
    CVPixelBufferRef held[3];
    uint32_t heldPos;
} OutputSlot;

static void release_output_held_locked(OutputSlot *slot) {
    for (int i = 0; i < 3; ++i) {
        if (slot->held[i]) {
            CVPixelBufferRelease(slot->held[i]);
            slot->held[i] = NULL;
        }
    }
    slot->heldPos = 0u;
}

#define QCOM_STILL_Q_CAP 4u

typedef struct {
    CVPixelBufferRef pb;
    CMTime pts;
    void *handlerBlock;
} StillJob;

typedef struct {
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

    pthread_mutex_t inflightLock;
    pthread_cond_t inflightCond;
    uint32_t inFlightPreview;

    QcomIspGpuStats latestGpuStats;
    uint64_t latestGpuStatsSeq;

    pthread_mutex_t stillLock;
    pthread_cond_t stillCond;
    pthread_cond_t stillSpaceCond;
    pthread_t stillThread;
    bool stillThreadRunning;
    bool stillWorkerStop;
    bool stillBusy;
    StillJob stillQueue[QCOM_STILL_Q_CAP];
    uint32_t stillHead;
    uint32_t stillCount;

    QcomZslRing zsl;
    QcomIspState zslIsp;
    uint64_t lastZslSeq;
    uint64_t flashWaitMinSeq;
    bool flashOffAfterNextStill;
    uint32_t activeMode;
    uint32_t activeGeneration;
    uint32_t activeSrcW;
    uint32_t activeSrcH;

    QcomZoomState zoomCtrl;
    QcomAfState afCtrl;
    float smoothZoom;
    uint16_t curVcmPos;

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
} StreamStorage;

typedef struct {
    CFArrayRef streams;
    CFDictionaryRef supportedProps;
    void *streamObjs[2];
    int32_t memoryPoolId;
    bool clientActive;
} DeviceStorage;

typedef struct {
    StreamStorage *st;
    CVPixelBufferRef pb;
    void *rawBlock;
    uint32_t ringSlot;
    uint32_t generation;
    CMTime pts;
    int slotIdx;
    bool gpuStatValid;
} AsyncPreviewCtx;

static pthread_mutex_t gActiveLock = PTHREAD_MUTEX_INITIALIZER;
static StreamStorage *gActiveStream = NULL;
static void *gActiveStreamObj = NULL;

static OSStatus stop_stream_internal(void *streamObj);

static bool read_slot_dims_landscape_locked(const OutputSlot *slot, uint32_t *outLong, uint32_t *outShort) {
    if (!slot || !slot->enabled || !slot->config) return false;
    int32_t w = 0, h = 0;
    CFTypeRef vw = CFDictionaryGetValue(slot->config, CFSTR("Width"));
    CFTypeRef vh = CFDictionaryGetValue(slot->config, CFSTR("Height"));
    if (vw && CFGetTypeID(vw) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vw, kCFNumberSInt32Type, &w);
    if (vh && CFGetTypeID(vh) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vh, kCFNumberSInt32Type, &h);
    if (w <= 0 || h <= 0) return false;
    uint32_t uw = (uint32_t)w, uh = (uint32_t)h;
    if (outLong) *outLong = (uw >= uh) ? uw : uh;
    if (outShort) *outShort = (uw >= uh) ? uh : uw;
    return true;
}

static uint32_t select_hw_mode_for_stream_locked(const StreamStorage *st, uint32_t maxSlotBytes,
                                                  bool forStill, uint32_t *outTargetFpsMilli) {
    const QcomCamSensorSpec *spec = qcom_cam_sensor_by_index(st->sensorIdx);
    const QcomCamFormatSpec *fs = (st->sensorIdx == 0u)
        ? &kQcomRearFormats[(size_t)st->formatIndex % qcom_cam_rear_format_count()]
        : &kQcomFrontFormats[(size_t)st->formatIndex % qcom_cam_front_format_count()];

    double reqFps = st->maxFps > 1.0 ? st->maxFps : (double)fs->maxFps;
    if (st->maxAllowedFps > 1.0 && st->maxAllowedFps < reqFps) reqFps = st->maxAllowedFps;
    uint32_t fpsMilli = (uint32_t)(reqFps * 1000.0 + 0.5);
    uint32_t extFps = atomic_load(&gTargetFpsOverrideMilli);
    if (extFps >= 15000u && extFps <= 240000u) fpsMilli = extFps;
    if (outTargetFpsMilli) *outTargetFpsMilli = fpsMilli;
    if (!spec) return 0u;

    uint32_t o0L = 0u, o0S = 0u, o1L = 0u, o1S = 0u, o2L = 0u, o2S = 0u;
    (void)read_slot_dims_landscape_locked(&st->outputs[0], &o0L, &o0S);
    (void)read_slot_dims_landscape_locked(&st->outputs[1], &o1L, &o1S);
    (void)read_slot_dims_landscape_locked(&st->outputs[2], &o2L, &o2S);
    uint32_t vidLong = (o0L >= o1L) ? o0L : o1L;
    uint32_t vidShort = (o0S >= o1S) ? o0S : o1S;

    bool videoMode = (!forStill) &&
        (st->videoRecordingInProgress || st->outputs[1].enabled || !st->outputs[2].enabled ||
         (fs->hqW == 0u && vidLong > 0u));
    if (videoMode) {
        uint32_t reqW = vidLong > 0u ? vidLong : fs->outW;
        uint32_t reqH = vidShort > 0u ? vidShort : fs->outH;
        return qcom_cam_select_mode(spec, reqW, reqH, fpsMilli, false, maxSlotBytes);
    }

    uint32_t reqW = (o2L > fs->sensorW) ? o2L : fs->sensorW;
    uint32_t reqH = (o2S > fs->sensorH) ? o2S : fs->sensorH;
    return qcom_cam_select_mode(spec, reqW, reqH, fpsMilli, true, maxSlotBytes);
}

static void drain_zsl(StreamStorage *st) {
    uint32_t slots[QCOM_ZSL_MAX_CAP > 0u ? QCOM_ZSL_MAX_CAP : 1u];
    uint32_t gens[QCOM_ZSL_MAX_CAP > 0u ? QCOM_ZSL_MAX_CAP : 1u];
    uint32_t n = 0u;
    pthread_mutex_lock(&st->lock);
    const uint32_t maxOut = (uint32_t)(sizeof(slots) / sizeof(slots[0]));
    for (uint32_t i = 0u; i < st->zsl.count && n < maxOut; ++i) {
        uint32_t idx = (st->zsl.head + i) % (st->zsl.cap ? st->zsl.cap : 1u);
        slots[n] = st->zsl.entries[idx].slotIdx;
        gens[n] = st->zsl.entries[idx].generation;
        ++n;
    }
    st->zsl.head = 0u;
    st->zsl.count = 0u;
    st->lastZslSeq = 0u;
    pthread_mutex_unlock(&st->lock);
    for (uint32_t i = 0u; i < n; ++i) {
        (void)qcam_iokit_release_gen(slots[i], gens[i]);
    }
}

static void wait_inflight_preview_zero(StreamStorage *st) {
    pthread_mutex_lock(&st->inflightLock);
    while (st->inFlightPreview > 0u) {
        pthread_cond_wait(&st->inflightCond, &st->inflightLock);
    }
    pthread_mutex_unlock(&st->inflightLock);
}

static void wait_still_queue_idle(StreamStorage *st) {
    pthread_mutex_lock(&st->stillLock);
    while (st->stillCount > 0u || st->stillBusy) {
        pthread_cond_wait(&st->stillSpaceCond, &st->stillLock);
    }
    pthread_mutex_unlock(&st->stillLock);
}

static CVPixelBufferRef acquire_output_pixelbuffer(const StreamStorage *st, CFDictionaryRef cfg,
                                                   uint32_t srcW, uint32_t srcH, bool isStill) {
    if (isStill && qcom_active_camera_profile()->metalIspEnabled) {
        int32_t w = (int32_t)srcW, h = (int32_t)srcH;
        CFTypeRef v = NULL;
        if ((v = CFDictionaryGetValue(cfg, CFSTR("Width"))) && CFGetTypeID(v) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &w);
        }
        if ((v = CFDictionaryGetValue(cfg, CFSTR("Height"))) && CFGetTypeID(v) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &h);
        }
        if (st->videoRecordingInProgress) {
            if ((uint32_t)w > srcW) w = (int32_t)srcW;
            if ((uint32_t)h > srcH) h = (int32_t)srcH;
        }
        pthread_mutex_lock(&gStillPoolLock);
        CVPixelBufferRef bgraPb = qcam_acquire_pooled_surface(
            &gStillBgraPool, &gStillBgraW, &gStillBgraH,
            (uint32_t)w, (uint32_t)h, kCVPixelFormatType_32BGRA);
        pthread_mutex_unlock(&gStillPoolLock);
        if (bgraPb) return bgraPb;
    }

    CFTypeRef poolObj = CFDictionaryGetValue(cfg, CFSTR("BufferPool"));
    CVPixelBufferRef pb = NULL;
    if (poolObj && CFGetTypeID(poolObj) == CVPixelBufferPoolGetTypeID()) {
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, (CVPixelBufferPoolRef)(void *)poolObj, &pb) == kCVReturnSuccess && pb) {
            return pb;
        }
        return NULL;
    }
    if (!isStill) return NULL;

    int32_t w = (int32_t)srcW, h = (int32_t)srcH;
    CVPixelBufferPoolRef tmp = qcam_create_64b_pool((uint32_t)w, (uint32_t)h, kCVPixelFormatType_32BGRA);
    if (tmp) {
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, tmp, &pb);
        CVPixelBufferPoolRelease(tmp);
    }
    return pb;
}

static void build_render_opts(const StreamStorage *st, int32_t ringSlot, size_t slotBytes,
                              bool highQuality, bool enableStats, QcomIspRenderOpts *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->sensorIdx = st->sensorIdx;
    opts->ringSlot = ringSlot;
    opts->slotBytes = slotBytes;
    opts->ccm = st->profile->ccm;
    opts->gdcEnable = st->profile->gdcRequired;
    opts->gdcK1 = st->profile->gdcK1;
    opts->gdcK2 = st->profile->gdcK2;
    float z = st->smoothZoom > 1.0f ? st->smoothZoom : 1.0f;
    if (z > 8.0f) z = 8.0f;
    opts->zoomFactor = z;
    opts->highQuality = highQuality;
    opts->enableStats = enableStats;
    opts->stripCount = 1u; /* Single pass avoids 250ms per-submit scheduler throttle */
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

    double expSec = ((double)expLines * (double)(lineNs ? lineNs : 10000u)) / 1e9;
    double agc = gainUnity ? ((double)gain / (double)gainUnity) : 1.0;

    CFMutableDictionaryRef meta = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 22, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (meta) {
        CFStringRef port = (st->sensorIdx == 0u) ? gSyms.portBack : gSyms.portFront;
        if (gMeta.portType && port) CFDictionarySetValue(meta, gMeta.portType, port);
        dict_set_double(meta, gMeta.expTime, expSec);
        dict_set_double(meta, gMeta.agc, agc);
        dict_set_double(meta, gMeta.ispDGain, 1.0);
        dict_set_double(meta, gMeta.sensorDGain, 1.0);
        dict_set_int(meta, gMeta.isoBase, (int32_t)(50.0 * agc));
        dict_set_double(meta, gMeta.curFps, fpsVal);
        dict_set_int(meta, gMeta.lux, 300);
        dict_set_int(meta, gMeta.snr, 25);

        bool hasAf = (st->sensorIdx == 0u && st->profile->actuatorSlave8 != 0u);
        bool afScanning = hasAf &&
            (st->afCtrl.state == QCOM_AF_COARSE_SCAN || st->afCtrl.state == QCOM_AF_FINE_SCAN);
        dict_set_int(meta, gMeta.afStatus, hasAf ? qcom_af_apple_status(&st->afCtrl) : 4);
        dict_set_int(meta, gMeta.focusMethod, afScanning ? 1 : 0);
        dict_set_double(meta, gMeta.lensPos, hasAf ? (double)qcom_af_lens_position(&st->afCtrl) : 0.0);
        dict_set_bool(meta, gMeta.afLocked, hasAf ? st->afCtrl.locked : false);

        dict_set_bool(meta, gMeta.aeStable, true);
        dict_set_bool(meta, gMeta.aeLocked, false);
        dict_set_bool(meta, gMeta.awbStable, true);
        dict_set_bool(meta, gMeta.awbLocked, false);
        dict_set_double(meta, gMeta.zoomFactor, st->smoothZoom >= 1.0f ? (double)st->smoothZoom : 1.0);
        dict_set_int(meta, gMeta.rawW, (int32_t)srcW);
        dict_set_int(meta, gMeta.rawH, (int32_t)srcH);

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

static void record_delivered_frame(StreamStorage *st, int slotIdx, CVPixelBufferRef pb, bool isStill) {
    pthread_mutex_lock(&st->lock);
    if (isStill) {
        ++st->photosGiven;
    } else {
        uint32_t hpos = st->outputs[slotIdx].heldPos % 3u;
        if (st->outputs[slotIdx].held[hpos]) CVPixelBufferRelease(st->outputs[slotIdx].held[hpos]);
        st->outputs[slotIdx].held[hpos] = CVPixelBufferRetain(pb);
        st->outputs[slotIdx].heldPos = (hpos + 1u) % 3u;
        ++st->framesGiven;
    }
    pthread_mutex_unlock(&st->lock);
}

static void async_preview_complete_cb(void *ctxPtr, bool ok, double gpuMs, const QcomIspGpuStats *stats) {
    (void)gpuMs;
    AsyncPreviewCtx *ctx = (AsyncPreviewCtx *)ctxPtr;
    if (!ctx) return;

    if (ok) {
        if (stats && stats->valid) {
            pthread_mutex_lock(&ctx->st->lock);
            ctx->st->latestGpuStats = *stats;
            ++ctx->st->latestGpuStatsSeq;
            ctx->st->lastYAvg = stats->yAvg;
            pthread_mutex_unlock(&ctx->st->lock);
        }
        typedef void (^PBHandler)(CVPixelBufferRef, CMTime, OSStatus);
        PBHandler blk = (PBHandler)ctx->rawBlock;
        blk(ctx->pb, ctx->pts, 0);
        record_delivered_frame(ctx->st, ctx->slotIdx, ctx->pb, false);
    }

    CVPixelBufferRelease(ctx->pb);
    Block_release(ctx->rawBlock);
    (void)qcam_iokit_release_gen(ctx->ringSlot, ctx->generation);

    pthread_mutex_lock(&ctx->st->inflightLock);
    if (ctx->st->inFlightPreview > 0u) --ctx->st->inFlightPreview;
    if (ctx->st->inFlightPreview == 0u) pthread_cond_broadcast(&ctx->st->inflightCond);
    pthread_mutex_unlock(&ctx->st->inflightLock);
    free(ctx);
}

static bool deliver_output(StreamStorage *st, int slotIdx, const uint8_t *raw10, size_t rawBytes,
                           uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint8_t bayer,
                           uint64_t tsMach, uint32_t expLines, uint32_t gain, uint32_t lineNs,
                           uint32_t gainUnity, double fpsVal, QcomIspState *isp, bool isStill,
                           int32_t ringSlot, uint32_t generation, size_t slotBytes,
                           bool releasePinAfterRender, bool useAsync) {
    pthread_mutex_lock(&st->lock);
    OutputSlot *slot = &st->outputs[slotIdx];
    bool enabled = slot->enabled;
    CFDictionaryRef cfg = slot->config ? (CFDictionaryRef)CFRetain(slot->config) : NULL;
    void *rawBlock = slot->handlerBlock ? Block_copy(slot->handlerBlock) : NULL;
    pthread_mutex_unlock(&st->lock);

    if (!enabled || !cfg || !rawBlock) {
        if (releasePinAfterRender && ringSlot >= 0) (void)qcam_iokit_release_gen((uint32_t)ringSlot, generation);
        if (cfg) CFRelease(cfg);
        if (rawBlock) Block_release(rawBlock);
        return false;
    }

    CVPixelBufferRef pb = acquire_output_pixelbuffer(st, cfg, srcW, srcH, isStill);
    CFRelease(cfg);
    if (!pb) {
        if (releasePinAfterRender && ringSlot >= 0) (void)qcam_iokit_release_gen((uint32_t)ringSlot, generation);
        Block_release(rawBlock);
        return false;
    }

    const bool metalEnabled = qcom_active_camera_profile()->metalIspEnabled;
    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    QcomIspRenderOpts opts;
    build_render_opts(st, ringSlot, slotBytes, isStill, !isStill && slotIdx == 0, &opts);
    CMTime pts = attach_frame_metadata(pb, st, srcW, srcH, expLines, gain, lineNs, gainUnity, fpsVal, tsMach);

    if (useAsync && metalEnabled && !isStill && ringSlot >= 0 &&
        qcam_iokit_pin_slot_gen((uint32_t)ringSlot, generation)) {
        AsyncPreviewCtx *ctx = (AsyncPreviewCtx *)calloc(1, sizeof(AsyncPreviewCtx));
        if (ctx) {
            ctx->st = st;
            ctx->pb = pb;
            ctx->rawBlock = rawBlock;
            ctx->ringSlot = (uint32_t)ringSlot;
            ctx->generation = generation;
            ctx->pts = pts;
            ctx->slotIdx = slotIdx;
            QcomIspState ispSnap = *isp;
            pthread_mutex_lock(&st->inflightLock);
            ++st->inFlightPreview;
            pthread_mutex_unlock(&st->inflightLock);
            if (qcom_metal_isp_render_async(
                    raw10, rawBytes, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                    pb, &ispSnap, &opts, async_preview_complete_cb, ctx)) {
                return true;
            }
            pthread_mutex_lock(&st->inflightLock);
            if (st->inFlightPreview > 0u) --st->inFlightPreview;
            if (st->inFlightPreview == 0u) pthread_cond_broadcast(&st->inflightCond);
            pthread_mutex_unlock(&st->inflightLock);
            free(ctx);
        }
        (void)qcam_iokit_release_gen((uint32_t)ringSlot, generation);
    }

    bool metalUsed = false;
    if (metalEnabled) {
        metalUsed = qcom_metal_isp_render_ex(
            raw10, rawBytes, srcW, srcH, srcStride, bayer, st->profile->blackLevel, pb, isp, &opts);
    }
    if (releasePinAfterRender && ringSlot >= 0) {
        (void)qcam_iokit_release_gen((uint32_t)ringSlot, generation);
    }
    if (!metalUsed) {
        if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
            uint32_t dw = (uint32_t)CVPixelBufferGetWidth(pb);
            uint32_t dh = (uint32_t)CVPixelBufferGetHeight(pb);
            if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
                uint8_t *bgra = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                uint32_t bStride = (uint32_t)CVPixelBufferGetBytesPerRow(pb);
                qcom_isp_process_bgra(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                      bgra, bStride, dw, dh, isp);
            } else {
                uint8_t *yP = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                uint8_t *uvP = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                uint32_t ys = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                uint32_t uvs = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                qcom_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                      yP, ys, uvP, uvs, dw, dh, isp, isStill);
            }
            CVPixelBufferUnlockBaseAddress(pb, 0);
        }
    }

    if (isStill) {
        atomic_store(&gStillEmitted, false);
    }

    typedef void (^PBHandler)(CVPixelBufferRef, CMTime, OSStatus);
    PBHandler blk = (PBHandler)rawBlock;
    blk(pb, pts, 0);
    Block_release(rawBlock);

    record_delivered_frame(st, slotIdx, pb, isStill);
    if (!isStill) {
        pthread_mutex_lock(&st->lock);
        st->lastYAvg = isp->avgY;
        pthread_mutex_unlock(&st->lock);
    }
    CVPixelBufferRelease(pb);
    return metalUsed;
}

/*
 * Two-stage still capture: Stage 1 renders RAW -> pooled full-res BGRA IOSurface and
 * IMMEDIATELY releases the RAW DMA ring slot. Stage 2 (still_worker) delivers the
 * rendered IOSurface to CMCapture/ImageIO without ever pinning DMA ring slots in the queue.
 */
static bool render_and_enqueue_still(StreamStorage *st, uint32_t ringSlot, uint32_t generation,
                                     const uint8_t *raw10, size_t frameBytes, size_t slotSz,
                                     uint32_t srcW, uint32_t srcH, uint32_t srcStride, uint8_t bayer,
                                     uint64_t tsMach, uint32_t expLines, uint32_t gain, uint32_t lineNs,
                                     uint32_t gainUnity, double fpsVal, const QcomIspState *ispSnap,
                                     bool releasePinAfterRender) {
    /* Backpressure BEFORE firing shutter or dropping any acknowledged shot. */
    pthread_mutex_lock(&st->stillLock);
    while (st->stillCount >= QCOM_STILL_Q_CAP && !st->stillWorkerStop) {
        pthread_cond_wait(&st->stillSpaceCond, &st->stillLock);
    }
    bool stopping = st->stillWorkerStop;
    pthread_mutex_unlock(&st->stillLock);

    if (stopping || !raw10 || frameBytes > slotSz) {
        if (releasePinAfterRender) (void)qcam_iokit_release_gen(ringSlot, generation);
        qcam_notify_still_did_complete(kCMTimeInvalid);
        return false;
    }

    pthread_mutex_lock(&st->lock);
    OutputSlot *slot = &st->outputs[2];
    bool enabled = slot->enabled;
    CFDictionaryRef cfg = slot->config ? (CFDictionaryRef)CFRetain(slot->config) : NULL;
    void *rawBlock = slot->handlerBlock ? Block_copy(slot->handlerBlock) : NULL;
    pthread_mutex_unlock(&st->lock);

    if (!enabled || !cfg || !rawBlock) {
        if (releasePinAfterRender) (void)qcam_iokit_release_gen(ringSlot, generation);
        if (cfg) CFRelease(cfg);
        if (rawBlock) Block_release(rawBlock);
        qcam_notify_still_did_complete(kCMTimeInvalid);
        return false;
    }

    CVPixelBufferRef pb = acquire_output_pixelbuffer(st, cfg, srcW, srcH, true);
    CFRelease(cfg);
    if (!pb) {
        if (releasePinAfterRender) (void)qcam_iokit_release_gen(ringSlot, generation);
        Block_release(rawBlock);
        qcam_notify_still_did_complete(kCMTimeInvalid);
        return false;
    }

    const bool metalEnabled = qcom_active_camera_profile()->metalIspEnabled;
    QcomIspState localIsp = *ispSnap;
    QcomIspRenderOpts opts;
    build_render_opts(st, (int32_t)ringSlot, slotSz, true, false, &opts);
    CMTime pts = attach_frame_metadata(pb, st, srcW, srcH, expLines, gain, lineNs, gainUnity, fpsVal, tsMach);

    bool metalUsed = false;
    if (metalEnabled) {
        metalUsed = qcom_metal_isp_render_ex(
            raw10, frameBytes, srcW, srcH, srcStride, bayer, st->profile->blackLevel, pb, &localIsp, &opts);
    }
    /* Release DMA ring slot IMMEDIATELY after GPU Stage-1 render completes. */
    if (releasePinAfterRender) {
        (void)qcam_iokit_release_gen(ringSlot, generation);
    }
    if (!metalUsed) {
        OSType pf = CVPixelBufferGetPixelFormatType(pb);
        if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
            uint32_t dw = (uint32_t)CVPixelBufferGetWidth(pb);
            uint32_t dh = (uint32_t)CVPixelBufferGetHeight(pb);
            if (pf == 'BGRA' || pf == kCVPixelFormatType_32BGRA) {
                uint8_t *bgra = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                uint32_t bStride = (uint32_t)CVPixelBufferGetBytesPerRow(pb);
                qcom_isp_process_bgra(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                      bgra, bStride, dw, dh, &localIsp);
            } else {
                uint8_t *yP = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                uint8_t *uvP = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                uint32_t ys = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                uint32_t uvs = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                qcom_isp_process_nv12(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel,
                                      yP, ys, uvP, uvs, dw, dh, &localIsp, true);
            }
            CVPixelBufferUnlockBaseAddress(pb, 0);
        }
    }

    qcam_notify_still_reference_frame(pts);

    pthread_mutex_lock(&st->stillLock);
    if (st->stillWorkerStop) {
        pthread_mutex_unlock(&st->stillLock);
        CVPixelBufferRelease(pb);
        Block_release(rawBlock);
        qcam_notify_still_did_complete(kCMTimeInvalid);
        return false;
    }
    uint32_t tail = (st->stillHead + st->stillCount) % QCOM_STILL_Q_CAP;
    st->stillQueue[tail].pb = pb;
    st->stillQueue[tail].pts = pts;
    st->stillQueue[tail].handlerBlock = rawBlock;
    ++st->stillCount;
    pthread_cond_signal(&st->stillCond);
    pthread_mutex_unlock(&st->stillLock);
    return true;
}

static void *still_worker(void *arg) {
    StreamStorage *st = (StreamStorage *)arg;
    while (true) {
        pthread_mutex_lock(&st->stillLock);
        while (st->stillCount == 0u && !st->stillWorkerStop) {
            pthread_cond_wait(&st->stillCond, &st->stillLock);
        }
        if (st->stillCount == 0u && st->stillWorkerStop) {
            pthread_mutex_unlock(&st->stillLock);
            break;
        }
        StillJob job = st->stillQueue[st->stillHead];
        st->stillHead = (st->stillHead + 1u) % QCOM_STILL_Q_CAP;
        --st->stillCount;
        st->stillBusy = true;
        pthread_cond_broadcast(&st->stillSpaceCond);
        pthread_mutex_unlock(&st->stillLock);

        atomic_store(&gStillEmitted, false);
        typedef void (^PBHandler)(CVPixelBufferRef, CMTime, OSStatus);
        PBHandler blk = (PBHandler)job.handlerBlock;
        blk(job.pb, job.pts, 0);
        Block_release(job.handlerBlock);
        record_delivered_frame(st, 2, job.pb, true);
        CVPixelBufferRelease(job.pb);

        pthread_mutex_lock(&st->stillLock);
        st->stillBusy = false;
        pthread_cond_broadcast(&st->stillSpaceCond);
        pthread_mutex_unlock(&st->stillLock);
    }
    return NULL;
}

static void *stream_worker(void *arg) {
    StreamStorage *st = (StreamStorage *)arg;
    QcomIspState isp;
    qcom_isp_init(&isp);
    const bool metalEnabled = qcom_active_camera_profile()->metalIspEnabled;

    pthread_mutex_lock(&st->stillLock);
    st->stillWorkerStop = false;
    st->stillHead = 0u;
    st->stillCount = 0u;
    if (!st->stillThreadRunning && pthread_create(&st->stillThread, NULL, still_worker, st) == 0) {
        st->stillThreadRunning = true;
    }
    pthread_mutex_unlock(&st->stillLock);

    uint64_t statusOut[8] = {0};
    uint32_t maxSlotBytes = kQcomCamSlotBytesMax;
    if (qcam_iokit_get_status(statusOut) && statusOut[7] >= kQcomCamSlotBytesFallback) {
        maxSlotBytes = (uint32_t)statusOut[7];
    }

    uint32_t targetFpsMilli = 30000u;
    pthread_mutex_lock(&st->lock);
    qcom_zsl_init(&st->zsl, QCOM_ZSL_MAX_CAP);
    st->lastZslSeq = 0u;
    uint32_t activeMode = select_hw_mode_for_stream_locked(st, maxSlotBytes, false, &targetFpsMilli);
    st->activeMode = activeMode;
    pthread_mutex_unlock(&st->lock);
    const QcomCamSensorSpec *spec = qcom_cam_sensor_by_index(st->sensorIdx);

    uint64_t geom[10] = {0};
    if (!qcam_iokit_start(st->sensorIdx, activeMode, geom)) {
        qcam_klog("STREAM_START_FAIL sensor=%u mode=%u", st->sensorIdx, activeMode);
        pthread_mutex_lock(&st->stillLock);
        st->stillWorkerStop = true;
        pthread_cond_broadcast(&st->stillCond);
        pthread_cond_broadcast(&st->stillSpaceCond);
        bool joinStill = st->stillThreadRunning;
        st->stillThreadRunning = false;
        pthread_mutex_unlock(&st->stillLock);
        if (joinStill) pthread_join(st->stillThread, NULL);
        return NULL;
    }

    uint32_t srcW = (uint32_t)geom[0], srcH = (uint32_t)geom[1], srcStride = (uint32_t)geom[2];
    uint8_t bayer = (uint8_t)geom[3];
    uint32_t minVts = (uint32_t)geom[4], lineNs = (uint32_t)geom[5];
    uint32_t gainUnity = (uint32_t)geom[6], gainMax = (uint32_t)geom[7];
    uint32_t activeGen = (uint32_t)geom[9];
    pthread_mutex_lock(&st->lock);
    st->activeSrcW = srcW;
    st->activeSrcH = srcH;
    st->activeGeneration = activeGen;
    st->flashWaitMinSeq = 0u;
    st->flashOffAfterNextStill = false;
    pthread_mutex_unlock(&st->lock);

    uint32_t initVts = spec && activeMode < spec->mode_count
        ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli) : minVts;
    (void)qcam_iokit_set_exposure(800u, 1024u, initVts);

    post_stream_notification(st->selfObj, gSyms.notifStreamStarted);
    uint32_t so0L = 0u, so0S = 0u, so1L = 0u, so1S = 0u, so2L = 0u, so2S = 0u;
    int oe0 = 0, oe1 = 0, oe2 = 0, fidxSnap = 0;
    pthread_mutex_lock(&st->lock);
    fidxSnap = st->formatIndex;
    oe0 = st->outputs[0].enabled ? 1 : 0;
    oe1 = st->outputs[1].enabled ? 1 : 0;
    oe2 = st->outputs[2].enabled ? 1 : 0;
    (void)read_slot_dims_landscape_locked(&st->outputs[0], &so0L, &so0S);
    (void)read_slot_dims_landscape_locked(&st->outputs[1], &so1L, &so1S);
    (void)read_slot_dims_landscape_locked(&st->outputs[2], &so2L, &so2S);
    pthread_mutex_unlock(&st->lock);
    qcam_klog("STREAM_START sensor=%u mode=%u %ux%u fps=%.1f metal=%d fidx=%d o0=%d(%ux%u) o1=%d(%ux%u) o2=%d(%ux%u)",
              st->sensorIdx, activeMode, srcW, srcH, targetFpsMilli / 1000.0, metalEnabled ? 1 : 0,
              fidxSnap, oe0, so0L, so0S, oe1, so1L, so1S, oe2, so2L, so2S);

    uint64_t loopFrames = 0u;
    uint64_t appliedStatsSeq = 0u;
    bool useGpuOnlyAcq = metalEnabled;
    uint32_t f0AvgY = 0u;
    bool coherencyChecked = false;
    uint8_t prevAfState = st->afCtrl.state;

    while (true) {
        pthread_mutex_lock(&st->lock);
        if (st->latestGpuStatsSeq != appliedStatsSeq) {
            QcomIspGpuStats gs = st->latestGpuStats;
            appliedStatsSeq = st->latestGpuStatsSeq;
            qcom_isp_apply_gpu_stats(&gs, &isp);
        }
        bool stop = st->stopRequested;
        bool wantStill = (st->stillPending > 0u);
        bool recActive = st->videoRecordingInProgress;
        uint32_t desiredFpsMilli = 30000u;
        uint32_t desiredMode = select_hw_mode_for_stream_locked(st, maxSlotBytes, false, &desiredFpsMilli);
        bool reconfig = (!recActive) && st->modeReconfigRequested && (desiredMode != activeMode);
        st->modeReconfigRequested = false;
        st->smoothZoom = qcom_zoom_step(&st->zoomCtrl);
        int32_t fMode = st->flashMode;
        float tLevel = st->torchLevel;
        pthread_mutex_unlock(&st->lock);

        if (stop) break;

        if (reconfig) {
            /* Strict drain order before kernel resets ring generation: in-flight GPU -> still queue -> ZSL. */
            wait_inflight_preview_zero(st);
            wait_still_queue_idle(st);
            drain_zsl(st);
            if (qcam_iokit_start(st->sensorIdx, desiredMode, geom)) {
                activeMode = desiredMode;
                srcW = (uint32_t)geom[0]; srcH = (uint32_t)geom[1]; srcStride = (uint32_t)geom[2];
                bayer = (uint8_t)geom[3]; minVts = (uint32_t)geom[4]; lineNs = (uint32_t)geom[5];
                gainUnity = (uint32_t)geom[6]; gainMax = (uint32_t)geom[7];
                activeGen = (uint32_t)geom[9];
                targetFpsMilli = desiredFpsMilli;
                pthread_mutex_lock(&st->lock);
                st->activeMode = activeMode;
                st->activeGeneration = activeGen;
                st->activeSrcW = srcW;
                st->activeSrcH = srcH;
                st->lastZslSeq = 0u;
                st->flashWaitMinSeq = 0u;
                st->flashOffAfterNextStill = false;
                pthread_mutex_unlock(&st->lock);
                uint32_t newVts = spec && activeMode < spec->mode_count
                    ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli) : minVts;
                (void)qcam_iokit_set_exposure(800u, 1024u, newVts);
                qcam_klog("STREAM_RECONFIG sensor=%u mode=%u %ux%u fps=%.1f",
                          st->sensorIdx, activeMode, srcW, srcH, targetFpsMilli / 1000.0);
            }
        } else if (desiredFpsMilli != targetFpsMilli) {
            targetFpsMilli = desiredFpsMilli;
        }

        uint64_t frameOut[8] = {0};
        uint32_t acqFlags = (useGpuOnlyAcq && loopFrames > 0u) ? kQcomCamAcqFlagGpuOnly : 0u;
        int arc = qcam_iokit_acquire_ex(250u, acqFlags, frameOut);
        if (arc == 1) continue;
        if (arc != 0) break;

        uint32_t ringSlot = (uint32_t)frameOut[0];
        uint64_t frameSeq = frameOut[1] ? frameOut[1] : (loopFrames + 1u);
        uint64_t tsMach = frameOut[2];
        uint32_t expLines = (uint32_t)frameOut[3];
        uint32_t gain = (uint32_t)frameOut[4];
        size_t slotSz = 0u;
        const uint8_t *raw10 = qcam_iokit_slot_ptr(ringSlot, &slotSz);
        size_t frameBytes = (size_t)frameOut[7];

        if (raw10 && frameBytes <= slotSz) {
            if (!metalEnabled && (loopFrames % 4u) == 0u) {
                qcom_isp_update_stats_raw10(raw10, srcW, srcH, srcStride, bayer, st->profile->blackLevel, &isp);
            }
            double fpsVal = (double)targetFpsMilli / 1000.0;
            bool m0 = deliver_output(st, 0, raw10, frameBytes, srcW, srcH, srcStride, bayer,
                                     tsMach, expLines, gain, lineNs, gainUnity, fpsVal, &isp, false,
                                     (int32_t)ringSlot, activeGen, slotSz, false, loopFrames > 1u);
            bool m1 = deliver_output(st, 1, raw10, frameBytes, srcW, srcH, srcStride, bayer,
                                     tsMach, expLines, gain, lineNs, gainUnity, fpsVal, &isp, false,
                                     (int32_t)ringSlot, activeGen, slotSz, false, false);
            bool metalUsed = m0 || m1;

            if (loopFrames == 0u) {
                f0AvgY = isp.avgY;
            } else if (!coherencyChecked && metalUsed && (acqFlags & kQcomCamAcqFlagGpuOnly)) {
                coherencyChecked = true;
                bool cohOk = !(f0AvgY > 8u && isp.avgY == 0u);
                qcam_klog("QCOM_R1_COHERENCY sensor=%u f0_y=%u f1_y=%u g10=%u ok=%d",
                          st->sensorIdx, f0AvgY, isp.avgY, isp.avgGreen10, cohOk ? 1 : 0);
                if (!cohOk) useGpuOnlyAcq = false;
            }

            if (st->sensorIdx == 0u && st->profile->actuatorSlave8 != 0u && isp.focusMetric > 0u) {
                uint16_t newVcm = 0u;
                bool moveAf = qcom_af_step(&st->afCtrl, isp.focusMetric, &newVcm);
                if (st->afCtrl.state != prevAfState) {
                    prevAfState = st->afCtrl.state;
                    qcam_klog("AF_STATE sensor=0 st=%u dac=%u sharp=%u",
                              st->afCtrl.state, st->afCtrl.curPos, isp.focusMetric);
                }
                if (moveAf && newVcm != st->curVcmPos) {
                    st->curVcmPos = newVcm;
                    (void)qcam_iokit_set_focus(0u, newVcm);
                }
            }

            bool consumeStill = false;
            bool waitFlashFrame = false;
            bool doFlashOff = false;
            if (wantStill) {
                pthread_mutex_lock(&st->lock);
                if (st->flashWaitMinSeq > 0u) {
                    if (frameSeq >= st->flashWaitMinSeq) {
                        if (st->stillPending > 0u) --st->stillPending;
                        st->flashWaitMinSeq = 0u;
                        doFlashOff = st->flashOffAfterNextStill;
                        st->flashOffAfterNextStill = false;
                        consumeStill = true;
                    }
                } else if (st->stillPending > 0u) {
                    int32_t effFlash = (fMode != 0) ? fMode : atomic_load(&gNextStillFlashMode);
                    bool needStrobe = (st->profile->position == QCOM_CAM_POS_BACK &&
                                       qcom_active_camera_profile()->flashLedMask != 0u &&
                                       tLevel <= 0.01f &&
                                       (effFlash == 1 || (effFlash == 2 && isp.avgY < 25u)));
                    if (needStrobe) {
                        st->flashWaitMinSeq = frameSeq + 1u;
                        st->flashOffAfterNextStill = true;
                        waitFlashFrame = true;
                    } else {
                        --st->stillPending;
                        consumeStill = true;
                    }
                }
                pthread_mutex_unlock(&st->lock);
            }
            if (waitFlashFrame) {
                int32_t effFlash = (fMode != 0) ? fMode : atomic_load(&gNextStillFlashMode);
                (void)qcam_iokit_set_flash(0u, 2u, 350u, 250u);
                qcam_klog("FLASH_STROBE sensor=%u fm=%d yAvg=%u", st->sensorIdx, effFlash, isp.avgY);
            }

            if (QCOM_ZSL_MAX_CAP > 0u && loopFrames >= 1u &&
                qcam_iokit_pin_slot_gen(ringSlot, activeGen)) {
                QcomZslEntry ze;
                memset(&ze, 0, sizeof(ze));
                ze.slotIdx = ringSlot;
                ze.generation = activeGen;
                ze.frameBytes = (uint32_t)frameBytes;
                ze.srcW = srcW;
                ze.srcH = srcH;
                ze.srcStride = srcStride;
                ze.bayer = bayer;
                ze.seq = frameSeq;
                ze.tsMach = tsMach;
                ze.expLines = expLines;
                ze.gain = gain;
                ze.lineNs = lineNs;
                ze.gainUnity = gainUnity;
                ze.fpsVal = fpsVal;
                ze.aeStable = (loopFrames >= 3u);

                uint32_t evictedSlot = 0u, evictedGen = 0u;
                bool evicted = false;
                pthread_mutex_lock(&st->lock);
                if (st->zsl.count >= st->zsl.cap && st->zsl.cap > 0u) {
                    evictedSlot = st->zsl.entries[st->zsl.head].slotIdx;
                    evictedGen = st->zsl.entries[st->zsl.head].generation;
                    evicted = true;
                }
                (void)qcom_zsl_push(&st->zsl, &ze, NULL);
                st->zslIsp = isp;
                pthread_mutex_unlock(&st->lock);
                if (evicted) (void)qcam_iokit_release_gen(evictedSlot, evictedGen);
            }

            if (consumeStill) {
                (void)render_and_enqueue_still(
                    st, ringSlot, activeGen, raw10, frameBytes, slotSz,
                    srcW, srcH, srcStride, bayer, tsMach, expLines, gain, lineNs, gainUnity,
                    fpsVal, &isp, false);
                if (doFlashOff) {
                    (void)qcam_iokit_set_flash(0u, 0u, 0u, 0u);
                }
            }

            ++loopFrames;
            if (loopFrames == 1u || (loopFrames % 30u) == 0u) {
                qcam_klog("PREVIEW_HB sensor=%u mode=%u f=%llu p=%llu yAvg=%u sharp=%u dac=%u zoom=%.2f gpu_ms=%.2f",
                          st->sensorIdx, activeMode,
                          (unsigned long long)loopFrames, (unsigned long long)st->photosGiven,
                          isp.avgY, isp.focusMetric, st->curVcmPos, st->smoothZoom,
                          qcom_metal_isp_last_ms(false));
            }
            if ((loopFrames % 4u) == 0u) {
                uint32_t targetVts = spec && activeMode < spec->mode_count
                    ? qcom_cam_vts_for_fps_milli(&spec->modes[activeMode], targetFpsMilli) : minVts;
                uint32_t newExp = expLines, newGain = gain, newVts = targetVts;
                if (qcom_isp_ae_update(&isp, expLines, gain, minVts, targetVts, gainUnity, gainMax,
                                       &newExp, &newGain, &newVts)) {
                    (void)qcam_iokit_set_exposure(newExp, newGain, newVts);
                }
            }
        }
        (void)qcam_iokit_release_gen(ringSlot, activeGen);
    }

    /* Strict teardown order: wait ALL in-flight GPU -> stop/join still worker -> drain ZSL -> kernel stop. */
    wait_inflight_preview_zero(st);

    pthread_mutex_lock(&st->stillLock);
    st->stillWorkerStop = true;
    pthread_cond_broadcast(&st->stillCond);
    pthread_cond_broadcast(&st->stillSpaceCond);
    bool joinStill = st->stillThreadRunning;
    st->stillThreadRunning = false;
    pthread_mutex_unlock(&st->stillLock);
    if (joinStill) pthread_join(st->stillThread, NULL);

    drain_zsl(st);
    if (st->sensorIdx == 0u) (void)qcam_iokit_set_flash(0u, 0u, 0u, 0u);
    (void)qcam_iokit_stop();

    qcam_klog("STREAM_STOP sensor=%u frames=%llu photos=%llu",
              st->sensorIdx, (unsigned long long)loopFrames, (unsigned long long)st->photosGiven);
    return NULL;
}

static OSStatus start_stream_internal(void *streamObj) {
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(streamObj);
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
    int rc = pthread_create(&st->thread, NULL, stream_worker, st);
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
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(streamObj);
    if (!st) return 0;

    pthread_t th = NULL;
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
        pthread_join(th, NULL);
        post_stream_notification(streamObj, gSyms.notifStreamStopped);
    }

    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; ++i) release_output_held_locked(&st->outputs[i]);
    pthread_mutex_unlock(&st->lock);

    if (gActiveStreamObj == streamObj) {
        gActiveStream = NULL;
        gActiveStreamObj = NULL;
    }
    return 0;
}

static void stream_invalidate(void *obj) { (void)stop_stream_internal(obj); }

static void stream_finalize(void *obj) {
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!st) return;
    (void)stop_stream_internal(obj);
    wait_inflight_preview_zero(st);
    pthread_mutex_lock(&st->lock);
    for (int i = 0; i < 4; ++i) {
        release_output_held_locked(&st->outputs[i]);
        if (st->outputs[i].config) { CFRelease(st->outputs[i].config); st->outputs[i].config = NULL; }
        if (st->outputs[i].handlerBlock) { Block_release(st->outputs[i].handlerBlock); st->outputs[i].handlerBlock = NULL; }
    }
    pthread_mutex_unlock(&st->lock);
    if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
    if (st->supportedFormats) CFRelease(st->supportedFormats);
    if (st->supportedProps) CFRelease(st->supportedProps);
    pthread_cond_destroy(&st->inflightCond);
    pthread_mutex_destroy(&st->inflightLock);
    pthread_cond_destroy(&st->stillSpaceCond);
    pthread_mutex_destroy(&st->stillLock);
    pthread_cond_destroy(&st->stillCond);
    pthread_mutex_destroy(&st->lock);
}

static CFStringRef stream_description(void *obj) {
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    return CFStringCreateWithFormat(kCFAllocatorDefault, NULL,
                                    CFSTR("<QCamCaptureStream: %s>"),
                                    st && st->profile ? st->profile->name : "unknown");
}

static OSStatus stream_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    (void)alloc;
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!st || !key || !valOut) return -12780;
    CFTypeRef *out = (CFTypeRef *)valOut;
    *out = NULL;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    StreamProp prop = (StreamProp)(intptr_t)CFDictionaryGetValue(gStreamPropMap, key);
    switch (prop) {
    case SP_SupportedProps:
        *out = CFRetain(st->supportedProps);
        return 0;
    case SP_PortType:
        *out = CFRetain(st->sensorIdx == 0u ? gSyms.portBack : gSyms.portFront);
        return 0;
    case SP_UniqueID:
        *out = CFStringCreateWithFormat(
            kCFAllocatorDefault, NULL, CFSTR("com.apple.avfoundation.avcapturedevice.built-in_video:%u"), st->sensorIdx);
        return 0;
    case SP_ModelID:
        *out = CFStringCreateWithCString(kCFAllocatorDefault, st->profile->name, kCFStringEncodingUTF8);
        return 0;
    case SP_NonLocalizedName:
    case SP_LocalizedName:
        *out = CFStringCreateWithCString(
            kCFAllocatorDefault, st->sensorIdx == 0u ? "Back Camera" : "Front Ultra Wide Camera", kCFStringEncodingUTF8);
        return 0;
    case SP_Manufacturer:
        *out = CFRetain(CFSTR("Apple Inc."));
        return 0;
    case SP_SupportedFormatsArray:
        *out = CFRetain(st->supportedFormats);
        return 0;
    case SP_FocalLength: {
        double v = st->profile->focalLengthMm;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case SP_LensFNumber: {
        double v = st->profile->fNumber;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case SP_PixelSize: {
        double v = st->profile->pixelSizeUm;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case SP_MaxZoomFactor: {
        double v = 8.0;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case SP_SupportedColorSpaces: {
        int32_t cs = 0;
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &cs);
        CFTypeRef arr[1] = {n};
        *out = CFArrayCreate(kCFAllocatorDefault, arr, 1, &kCFTypeArrayCallBacks);
        if (n) CFRelease(n);
        return 0;
    }
    case SP_HasAutoFocusPosSensor:
        *out = CFRetain((st->sensorIdx == 0u && st->profile->actuatorSlave8 != 0u) ? kCFBooleanTrue : kCFBooleanFalse);
        return 0;
    case SP_Clock:
        *out = CFRetain(CMClockGetHostTimeClock());
        return 0;
    case SP_FormatIndex:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->formatIndex);
        return 0;
    case SP_MinFrameRate:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->minFps);
        return 0;
    case SP_MaxFrameRate:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->maxFps);
        return 0;
    case SP_MaxAllowedFrameRate: {
        double v = st->maxAllowedFps > 0.0 ? st->maxAllowedFps : st->maxFps;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &v);
        return 0;
    }
    case SP_ZoomFactor:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->zoomFactor);
        return 0;
    case SP_ExposureBias:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat64Type, &st->exposureBias);
        return 0;
    case SP_ColorSpace:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->colorSpace);
        return 0;
    case SP_DeviceOrientation:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->orientation);
        return 0;
    case SP_FlashMode:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->flashMode);
        return 0;
    case SP_TorchMode: {
        int32_t tm = st->torchLevel > 0.01f ? 1 : 0;
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &tm);
        return 0;
    }
    case SP_TorchLevel:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &st->torchLevel);
        return 0;
    case SP_FocusPosition:
    case SP_LensPosition: {
        float lp = qcom_af_lens_position(&st->afCtrl);
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &lp);
        return 0;
    }
    case SP_DeferAttachments:
        *out = CFRetain(st->deferAttachments ? kCFBooleanTrue : kCFBooleanFalse);
        return 0;
    case SP_HighCurrentTorch:
    case SP_FaceDetectionEnabled:
    case SP_ChromaNREnabled:
    case SP_TemporalNREnabled:
    case SP_MultiOutputSupport:
    case SP_LimitAERange:
        *out = CFRetain(kCFBooleanFalse);
        return 0;
    case SP_MemoryPoolID:
        *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &st->memoryPoolId);
        return 0;
    case SP_VideoRecInProgress:
        *out = CFRetain(st->videoRecordingInProgress ? kCFBooleanTrue : kCFBooleanFalse);
        return 0;
    case SP_VideoOutConfigs:
    case SP_VideoOutsEnabled: {
        bool isEn = (prop == SP_VideoOutsEnabled);
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        pthread_mutex_lock(&st->lock);
        for (int i = 0; i < 4; ++i) {
            CFStringRef ok = CFStringCreateWithCString(kCFAllocatorDefault, st->outputs[i].name, kCFStringEncodingUTF8);
            if (ok) {
                if (isEn) CFDictionarySetValue(d, ok, st->outputs[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
                else if (st->outputs[i].config) CFDictionarySetValue(d, ok, st->outputs[i].config);
                CFRelease(ok);
            }
        }
        pthread_mutex_unlock(&st->lock);
        *out = d;
        return 0;
    }
    case SP_VideoOutsColorInfo: {
        if (st->outputsColorInfo) { *out = CFRetain(st->outputsColorInfo); return 0; }
        CFMutableDictionaryRef mci = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(mci, CFSTR("CVImageBufferColorPrimaries"), CFSTR("ITU_R_709_2"));
        CFDictionarySetValue(mci, CFSTR("CVImageBufferTransferFunction"), CFSTR("ITU_R_709_2"));
        CFDictionarySetValue(mci, CFSTR("CVImageBufferYCbCrMatrix"), CFSTR("ITU_R_601_4"));
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (size_t i = 0; i < sizeof(kOutputSlots) / sizeof(kOutputSlots[0]); ++i) {
            CFStringRef ok = CFStringCreateWithCString(kCFAllocatorDefault, kOutputSlots[i].key, kCFStringEncodingUTF8);
            if (ok) { CFDictionarySetValue(d, ok, mci); CFRelease(ok); }
        }
        CFRelease(mci);
        *out = d;
        return 0;
    }
    default:
        return -12783;
    }
}

static void merge_output_config_locked(OutputSlot *slot, CFDictionaryRef incoming) {
    CFMutableDictionaryRef merged = slot->config
        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, slot->config)
        : CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!merged) return;
    CFIndex icnt = CFDictionaryGetCount(incoming);
    if (icnt > 0) {
        const void **ik = (const void **)calloc((size_t)icnt, sizeof(void *));
        const void **iv = (const void **)calloc((size_t)icnt, sizeof(void *));
        if (ik && iv) {
            CFDictionaryGetKeysAndValues(incoming, ik, iv);
            for (CFIndex j = 0; j < icnt; ++j) {
                if (ik[j] && iv[j]) CFDictionarySetValue(merged, ik[j], iv[j]);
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
    const void **keys = (const void **)calloc((size_t)cnt, sizeof(void *));
    const void **vals = (const void **)calloc((size_t)cnt, sizeof(void *));
    if (!keys || !vals) { free(keys); free(vals); return; }

    CFDictionaryGetKeysAndValues(d, keys, vals);
    pthread_mutex_lock(&st->lock);
    for (CFIndex i = 0; i < cnt; ++i) {
        int sidx = find_output_slot(keys[i]);
        if (sidx < 0 || !vals[i]) continue;
        if (prop == SP_VideoOutConfigs && CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
            merge_output_config_locked(&st->outputs[sidx], (CFDictionaryRef)vals[i]);
            st->modeReconfigRequested = true;
        } else if (prop == SP_VideoOutsEnabled && CFGetTypeID(vals[i]) == CFBooleanGetTypeID()) {
            bool newEn = CFBooleanGetValue((CFBooleanRef)vals[i]);
            if (st->outputs[sidx].enabled != newEn) {
                st->outputs[sidx].enabled = newEn;
                st->modeReconfigRequested = true;
            }
        } else if (prop == SP_VideoOutHandlers && CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
            CFTypeRef blk = CFDictionaryGetValue((CFDictionaryRef)vals[i], CFSTR("PixelBufferHandler"));
            if (st->outputs[sidx].handlerBlock) {
                Block_release(st->outputs[sidx].handlerBlock);
                st->outputs[sidx].handlerBlock = NULL;
            }
            if (blk && blk != kCFNull && CFGetTypeID(blk) != CFNullGetTypeID()) {
                st->outputs[sidx].handlerBlock = Block_copy((void *)blk);
            }
        }
    }
    pthread_mutex_unlock(&st->lock);
    free(keys);
    free(vals);
}

static OSStatus stream_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!st || !key) return -12780;

    pthread_once(&gMapsOnce, init_prop_maps_once);
    StreamProp prop = (StreamProp)(intptr_t)CFDictionaryGetValue(gStreamPropMap, key);
    const CFTypeID numType = CFNumberGetTypeID();
    const CFTypeID boolType = CFBooleanGetTypeID();
    const CFTypeID dictType = CFDictionaryGetTypeID();

    switch (prop) {
    case SP_FormatIndex:
        if (val && CFGetTypeID(val) == numType) {
            int32_t idx = 0;
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &idx);
            CFIndex cnt = CFArrayGetCount(st->supportedFormats);
            if (idx < 0 || idx >= cnt) idx = 0;
            pthread_mutex_lock(&st->lock);
            st->formatIndex = idx;
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case SP_MinFrameRate:
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->minFps);
        return 0;
    case SP_MaxFrameRate:
        if (val && CFGetTypeID(val) == numType) {
            pthread_mutex_lock(&st->lock);
            CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->maxFps);
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case SP_MaxAllowedFrameRate:
        if (val && CFGetTypeID(val) == numType) {
            pthread_mutex_lock(&st->lock);
            CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->maxAllowedFps);
            st->modeReconfigRequested = true;
            pthread_mutex_unlock(&st->lock);
        }
        return 0;
    case SP_VideoRecInProgress:
        if (val && CFGetTypeID(val) == boolType) {
            bool prev = st->videoRecordingInProgress;
            st->videoRecordingInProgress = CFBooleanGetValue((CFBooleanRef)val);
            qcam_set_video_recording_active(st->videoRecordingInProgress);
            qcam_klog("VIDEO_REC_STATE sensor=%u rec=%d", st->sensorIdx, st->videoRecordingInProgress ? 1 : 0);
            if (prev && !st->videoRecordingInProgress) qcam_schedule_video_finish();
        }
        return 0;
    case SP_StillCaptureNow: {
        bool tryZsl = false;
        QcomZslEntry ze;
        QcomIspState ispSnap;
        memset(&ze, 0, sizeof(ze));
        memset(&ispSnap, 0, sizeof(ispSnap));

        pthread_mutex_lock(&st->lock);
        int32_t effFlash = (st->flashMode != 0) ? st->flashMode : atomic_load(&gNextStillFlashMode);
        bool needStrobe = (st->profile->position == QCOM_CAM_POS_BACK &&
                           qcom_active_camera_profile()->flashLedMask != 0u &&
                           st->torchLevel <= 0.01f &&
                           (effFlash == 1 || (effFlash == 2 && st->lastYAvg < 25u)));
        /* Atomic ZSL pick + generation-checked pin under st->lock so stream_worker cannot evict it. */
        if (!needStrobe && st->active && qcom_zsl_pick_best(&st->zsl, st->lastZslSeq, &ze) &&
            qcam_iokit_pin_slot_gen(ze.slotIdx, ze.generation)) {
            ispSnap = st->zslIsp;
            st->lastZslSeq = ze.seq;
            tryZsl = true;
        }
        pthread_mutex_unlock(&st->lock);

        if (tryZsl) {
            size_t slotSz = 0u;
            const uint8_t *raw10 = qcam_iokit_slot_ptr(ze.slotIdx, &slotSz);
            if (render_and_enqueue_still(
                    st, ze.slotIdx, ze.generation, raw10, ze.frameBytes, slotSz,
                    ze.srcW, ze.srcH, ze.srcStride, ze.bayer, ze.tsMach,
                    ze.expLines, ze.gain, ze.lineNs, ze.gainUnity, ze.fpsVal, &ispSnap, true)) {
                qcam_klog("STILL_ZSL_HIT sensor=%u slot=%u seq=%llu",
                          st->sensorIdx, ze.slotIdx, (unsigned long long)ze.seq);
            }
            return 0;
        }

        pthread_mutex_lock(&st->lock);
        ++st->stillPending;
        pthread_mutex_unlock(&st->lock);
        qcam_klog("STILL_REQUESTED sensor=%u", st->sensorIdx);
        return 0;
    }
    case SP_ZoomFactor:
        if (val && CFGetTypeID(val) == numType) {
            double z = 1.0;
            CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &z);
            pthread_mutex_lock(&st->lock);
            st->zoomFactor = z;
            qcom_zoom_set_target(&st->zoomCtrl, (float)z);
            pthread_mutex_unlock(&st->lock);
            qcam_klog("ZOOM_SET sensor=%u z=%.2f", st->sensorIdx, z);
        }
        return 0;
    case SP_AutoFocusNow:
    case SP_FocusNow:
    case SP_PeakTrackingFocusNow:
    case SP_AFWindowParams:
        qcom_af_trigger(&st->afCtrl);
        return 0;
    case SP_ContinuousAutoFocusNow:
        qcom_af_set_continuous(&st->afCtrl, true);
        return 0;
    case SP_LockAFNow:
        if (val && CFGetTypeID(val) == boolType) qcom_af_set_locked(&st->afCtrl, CFBooleanGetValue((CFBooleanRef)val));
        return 0;
    case SP_ManualFocusNow:
    case SP_FocusPosition:
    case SP_LensPosition: {
        float pos = 0.0f;
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &pos);
        uint16_t dac = qcom_af_set_manual(&st->afCtrl, pos);
        if (st->sensorIdx == 0u && dac != st->curVcmPos) {
            st->curVcmPos = dac;
            (void)qcam_iokit_set_focus(0u, dac);
        }
        return 0;
    }
    case SP_FlashMode:
        if (val && CFGetTypeID(val) == numType) {
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->flashMode);
            qcam_klog("FLASH_MODE sensor=%u mode=%d", st->sensorIdx, st->flashMode);
        }
        return 0;
    case SP_TorchLevel:
        if (val && CFGetTypeID(val) == numType) {
            float lvl = 0.0f;
            CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &lvl);
            st->torchLevel = lvl;
            if (st->sensorIdx == 0u) {
                uint32_t ma = lvl > 0.01f ? (uint32_t)(lvl * 200.0f) : 0u;
                (void)qcam_iokit_set_flash(0u, lvl > 0.01f ? 1u : 0u, ma, 0u);
                qcam_klog("FLASH_CTRL torch lvl=%.2f ma=%u", lvl, ma);
            }
        }
        return 0;
    case SP_TorchMode:
        if (val && CFGetTypeID(val) == numType) {
            int32_t tm = 0;
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &tm);
            st->torchLevel = (tm > 0) ? 0.5f : 0.0f;
            if (st->sensorIdx == 0u) {
                (void)qcam_iokit_set_flash(0u, tm > 0 ? 1u : 0u, tm > 0 ? 100u : 0u, 0u);
                qcam_klog("FLASH_CTRL torchMode=%d", tm);
            }
        }
        return 0;
    case SP_ExposureBias:
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberFloat64Type, &st->exposureBias);
        return 0;
    case SP_ColorSpace:
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->colorSpace);
        return 0;
    case SP_DeviceOrientation:
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->orientation);
        return 0;
    case SP_MemoryPoolID:
        if (val && CFGetTypeID(val) == numType) CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &st->memoryPoolId);
        return 0;
    case SP_DeferAttachments:
        if (val && CFGetTypeID(val) == boolType) st->deferAttachments = CFBooleanGetValue((CFBooleanRef)val);
        return 0;
    case SP_VideoOutsColorInfo:
        if (val && CFGetTypeID(val) == dictType) {
            if (st->outputsColorInfo) CFRelease(st->outputsColorInfo);
            st->outputsColorInfo = (CFDictionaryRef)CFRetain(val);
        }
        return 0;
    case SP_VideoOutConfigs:
    case SP_VideoOutsEnabled:
    case SP_VideoOutHandlers:
        if (val && CFGetTypeID(val) == dictType) apply_output_dict_setting(st, prop, (CFDictionaryRef)val);
        return 0;
    default:
        return 0;
    }
}

static OSStatus stream_add_attachments(void *obj, CMSampleBufferRef sbuf, CFDictionaryRef options) {
    (void)obj;
    (void)options;
    CVImageBufferRef pb = sbuf ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
    if (pb && sbuf) {
        if (gMeta.attMeta) {
            CFTypeRef meta = CVBufferCopyAttachment(pb, gMeta.attMeta, NULL);
            if (meta) { CMSetAttachment(sbuf, gMeta.attMeta, meta, kCMAttachmentMode_ShouldPropagate); CFRelease(meta); }
        }
        if (gMeta.attOrigPts) {
            CFTypeRef opts = CVBufferCopyAttachment(pb, gMeta.attOrigPts, NULL);
            if (opts) { CMSetAttachment(sbuf, gMeta.attOrigPts, opts, kCMAttachmentMode_ShouldPropagate); CFRelease(opts); }
        }
    }
    return 0;
}

static const QCamCMBaseVTable kStreamBaseVTable = {
    1, sizeof(StreamStorage), NULL, stream_invalidate, stream_finalize,
    stream_description, stream_copy_property, stream_set_property, NULL, NULL,
};
static const QCamStreamDerivedVTable kStreamDerivedVTable = {
    2, start_stream_internal, stop_stream_internal, stream_add_attachments,
};
static const QCamStreamObjectVTable kStreamVTable = {
    0, &kStreamBaseVTable, &kStreamDerivedVTable,
};

static void *create_stream(CFAllocatorRef alloc, uint32_t sensorIdx) {
    void *obj = NULL;
    if (gSyms.CMDerivedObjectCreate(alloc, &kStreamVTable, gSyms.FigCaptureStreamGetClassID(), &obj) != 0 || !obj) {
        return NULL;
    }
    StreamStorage *st = (StreamStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof(*st));
    st->selfObj = obj;
    st->sensorIdx = sensorIdx;
    st->profile = &qcom_active_camera_profile()->sensors[sensorIdx];
    pthread_mutex_init(&st->lock, NULL);
    pthread_mutex_init(&st->inflightLock, NULL);
    pthread_cond_init(&st->inflightCond, NULL);
    pthread_mutex_init(&st->stillLock, NULL);
    pthread_cond_init(&st->stillCond, NULL);
    pthread_cond_init(&st->stillSpaceCond, NULL);
    st->minFps = 2.0;
    st->maxFps = 30.0;
    st->maxAllowedFps = 30.0;
    st->zoomFactor = 1.0;
    st->smoothZoom = 1.0f;
    qcom_zoom_init(&st->zoomCtrl, 1.0f, 8.0f);
    qcom_af_init(&st->afCtrl,
                 st->profile->actuatorInfPos,
                 st->profile->actuatorMacroPos,
                 st->profile->actuatorMaxPos);

    const QcomCamFormatSpec *specs = (sensorIdx == 0u) ? kQcomRearFormats : kQcomFrontFormats;
    uint32_t specCnt = (sensorIdx == 0u) ? qcom_cam_rear_format_count() : qcom_cam_front_format_count();
    CFMutableArrayRef fmts = CFArrayCreateMutable(alloc, (CFIndex)specCnt, &kCFTypeArrayCallBacks);
    for (uint32_t i = 0; i < specCnt; ++i) {
        CFDictionaryRef fd = build_format_dict_from_spec(st->profile, &specs[i]);
        if (fd) { CFArrayAppendValue(fmts, fd); CFRelease(fd); }
    }
    st->supportedFormats = fmts;
    st->supportedProps = build_supported_props_dict(kStreamProps, sizeof(kStreamProps) / sizeof(kStreamProps[0]));
    st->outputs[0].name = "PrimaryScaler";
    st->outputs[1].name = "SecondaryScaler";
    st->outputs[2].name = "StillImage";
    st->outputs[3].name = "StillImageRaw";
    return obj;
}

static void device_invalidate(void *obj) {
    DeviceStorage *d = (DeviceStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!d || !d->streams) return;
    CFIndex n = CFArrayGetCount(d->streams);
    for (CFIndex i = 0; i < n; ++i) (void)stop_stream_internal((void *)CFArrayGetValueAtIndex(d->streams, i));
}

static void device_finalize(void *obj) {
    DeviceStorage *d = (DeviceStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!d) return;
    device_invalidate(obj);
    if (d->streams) CFRelease(d->streams);
    if (d->supportedProps) CFRelease(d->supportedProps);
}

static CFStringRef device_description(void *obj) {
    (void)obj;
    return (CFStringRef)CFRetain(CFSTR("<QCamCaptureDevice: SM8650 Dual Camera>"));
}

static OSStatus device_copy_property(void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut) {
    (void)alloc;
    DeviceStorage *d = (DeviceStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!d || !key || !valOut) return -12780;
    CFTypeRef *out = (CFTypeRef *)valOut;
    *out = NULL;
    pthread_once(&gMapsOnce, init_prop_maps_once);
    DeviceProp prop = (DeviceProp)(intptr_t)CFDictionaryGetValue(gDevicePropMap, key);
    switch (prop) {
    case DP_SupportedProps: *out = CFRetain(d->supportedProps); return 0;
    case DP_StreamArray: *out = CFRetain(d->streams); return 0;
    case DP_Clock: *out = CFRetain(CMClockGetHostTimeClock()); return 0;
    case DP_SyncStreamsGroups: *out = CFArrayCreate(kCFAllocatorDefault, NULL, 0, &kCFTypeArrayCallBacks); return 0;
    case DP_MemoryPoolID: *out = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &d->memoryPoolId); return 0;
    case DP_ClientIsActive: *out = CFRetain(d->clientActive ? kCFBooleanTrue : kCFBooleanFalse); return 0;
    default: return -12783;
    }
}

static OSStatus device_set_property(void *obj, CFStringRef key, CFTypeRef val) {
    DeviceStorage *d = (DeviceStorage *)gSyms.CMBaseObjectGetDerivedStorage(obj);
    if (!d || !key) return -12780;
    pthread_once(&gMapsOnce, init_prop_maps_once);
    DeviceProp prop = (DeviceProp)(intptr_t)CFDictionaryGetValue(gDevicePropMap, key);
    switch (prop) {
    case DP_MemoryPoolID:
        if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &d->memoryPoolId);
        }
        return 0;
    case DP_ClientIsActive:
        if (val && CFGetTypeID(val) == CFBooleanGetTypeID()) {
            d->clientActive = CFBooleanGetValue((CFBooleanRef)val);
        }
        return 0;
    default:
        return 0;
    }
}

static OSStatus device_request_streams(void *dev, CFArrayRef streams, CFDictionaryRef options) {
    (void)dev; (void)streams; (void)options;
    return 0;
}

static OSStatus device_relinquish_streams(void *dev, CFArrayRef streams) {
    (void)dev;
    if (streams) {
        CFIndex n = CFArrayGetCount(streams);
        for (CFIndex i = 0; i < n; ++i) (void)stop_stream_internal((void *)CFArrayGetValueAtIndex(streams, i));
    }
    return 0;
}

static const QCamCMBaseVTable kDeviceBaseVTable = {
    1, sizeof(DeviceStorage), NULL, device_invalidate, device_finalize,
    device_description, device_copy_property, device_set_property, NULL, NULL,
};
static const QCamDeviceDerivedVTable kDeviceDerivedVTable = {
    3, NULL, device_request_streams, device_relinquish_streams,
};
static const QCamDeviceObjectVTable kDeviceVTable = {
    0, &kDeviceBaseVTable, &kDeviceDerivedVTable,
};

const QCamCMCaptureSymbols *qcam_cmcapture_symbols(void) {
    pthread_once(&gSymsOnce, load_symbols_once);
    return &gSyms;
}

void qcam_set_video_recording_active(bool active) { atomic_store(&gVideoRecActive, active); }
bool qcam_is_video_recording_active(void) { return atomic_load(&gVideoRecActive); }
void qcam_set_target_fps(uint32_t fpsMilli) { atomic_store(&gTargetFpsOverrideMilli, fpsMilli); }
void qcam_notify_mscsn_node(void *node) { atomic_store(&gMscsnNode, node); }
void *qcam_get_mscsn_node(void) { return atomic_load(&gMscsnNode); }
void qcam_notify_still_emitted(void) { atomic_store(&gStillEmitted, true); }
void qcam_set_next_still_flash_mode(int32_t mode) { atomic_store(&gNextStillFlashMode, mode); }
void qcam_notify_fcoord_emitted_video(void) { atomic_store(&gFcoordEmittedVideo, true); }
bool qcam_consume_fcoord_emitted_video(void) { return atomic_exchange(&gFcoordEmittedVideo, false); }

OSStatus qcam_device_create(CFAllocatorRef alloc, CFDictionaryRef options, void **deviceOut) {
    (void)options;
    if (!deviceOut) return -12780;
    *deviceOut = NULL;

    const QCamCMCaptureSymbols *syms = qcam_cmcapture_symbols();
    if (!qcam_iokit_open(10000) || !syms->loaded) {
        qcam_klog("DEV_CREATE_FAIL syms=%d", syms->loaded ? 1 : 0);
        return -12782;
    }

    void *dev = NULL;
    OSStatus st = syms->CMDerivedObjectCreate(alloc, &kDeviceVTable, syms->FigCaptureDeviceGetClassID(), &dev);
    if (st != 0 || !dev) return st ? st : -12780;

    DeviceStorage *d = (DeviceStorage *)syms->CMBaseObjectGetDerivedStorage(dev);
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
    d->supportedProps = build_supported_props_dict(kDeviceProps, sizeof(kDeviceProps) / sizeof(kDeviceProps[0]));
    *deviceOut = dev;
    qcam_klog("DEV_CREATE_OK sensors=%u", qcom_active_camera_profile()->sensorCount);
    return 0;
}
