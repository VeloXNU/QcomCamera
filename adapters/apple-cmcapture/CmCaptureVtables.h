/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_CMCAPTURE_VTABLES_H
#define QCOM_CAMERA_CMCAPTURE_VTABLES_H

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef const void *QCamCMClassID;

/* Exact arm64e PAC discriminators verified across iPadOS 18 (22G100) and iPadOS 27 (24A446 / 24B156). */
typedef struct {
    size_t version;
    size_t derivedStorageSize;
    OSStatus (*init)(void *obj);
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x3af8) invalidate)(void *obj);
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x5680) finalize)(void *obj);
    CFStringRef (* __ptrauth(ptrauth_key_function_pointer, 1, 0xf18e) copyDebugDescription)(void *obj);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x9725) copyProperty)(
        void *obj, CFStringRef key, CFAllocatorRef alloc, void *valOut);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x2724) setProperty)(
        void *obj, CFStringRef key, CFTypeRef val);
    CFStringRef (* __ptrauth(ptrauth_key_function_pointer, 1, 0xd563) copyFormattingDescription)(
        void *obj, CFDictionaryRef formatOptions);
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0x06e4) protocols;
} QCamCMBaseVTable;

typedef struct {
    size_t reserved;
    const QCamCMBaseVTable * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0xe0cc) derived;
} QCamDeviceObjectVTable;

typedef struct {
    size_t reserved;
    const QCamCMBaseVTable * __ptrauth(ptrauth_key_process_independent_data, 1, 0xb911) base;
    const void * __ptrauth(ptrauth_key_process_independent_data, 1, 0x49c6) derived;
} QCamStreamObjectVTable;

typedef struct {
    size_t version; /* 3 */
    void (* __ptrauth(ptrauth_key_function_pointer, 1, 0x14b9) reserved)(void);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x0d64) requestStreams)(
        void *dev, CFArrayRef streams, CFDictionaryRef options);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x8abf) relinquishStreams)(
        void *dev, CFArrayRef streams);
} QCamDeviceDerivedVTable;

typedef struct {
    size_t version; /* 2 */
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x0d9f) start)(void *stream);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0x82f5) stop)(void *stream);
    OSStatus (* __ptrauth(ptrauth_key_function_pointer, 1, 0xd980) addAttachmentsToSampleBuffer)(
        void *stream, CMSampleBufferRef sbuf, CFDictionaryRef options);
} QCamStreamDerivedVTable;

typedef struct QCamCMCaptureSymbols {
    OSStatus (*CMDerivedObjectCreate)(CFAllocatorRef, const void *, QCamCMClassID, void **);
    void *(*CMBaseObjectGetDerivedStorage)(void *);
    QCamCMClassID (*FigCaptureDeviceGetClassID)(void);
    QCamCMClassID (*FigCaptureStreamGetClassID)(void);
    void *(*CMNotificationCenterGetDefaultLocalCenter)(void);
    void (*CMNotificationCenterPostNotification)(void *, CFStringRef, const void *, CFDictionaryRef);
    CFStringRef portBack;
    CFStringRef portFront;
    CFStringRef notifStreamStarted;
    CFStringRef notifStreamStopped;
    bool loaded;
} QCamCMCaptureSymbols;

const QCamCMCaptureSymbols *qcam_cmcapture_symbols(void);
OSStatus qcam_device_create(CFAllocatorRef alloc, CFDictionaryRef options, void **deviceOut);

void qcam_set_video_recording_active(bool active);
bool qcam_is_video_recording_active(void);
void qcam_set_target_fps(uint32_t fpsMilli);
void qcam_notify_mscsn_node(void *node);
void *qcam_get_mscsn_node(void);
void qcam_notify_still_emitted(void);
void qcam_notify_still_reference_frame(CMTime pts);
void qcam_notify_still_did_complete(CMTime pts);
void qcam_set_next_still_flash_mode(int32_t mode);
void qcam_schedule_video_finish(void);
void qcam_notify_fcoord_emitted_video(void);
bool qcam_consume_fcoord_emitted_video(void);

struct QCamHookDescriptor;
const struct QCamHookDescriptor *qcam_photo_hook_descriptors(size_t *outCount);
const struct QCamHookDescriptor *qcam_video_hook_descriptors(size_t *outCount);
void qcam_register_sw_video_encoders(void);
bool qcam_heic_encoder_available(void);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_CMCAPTURE_VTABLES_H */
