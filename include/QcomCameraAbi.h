/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_ABI_H
#define QCOM_CAMERA_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define kQcomCamServiceName "QcomCamera"
#define kQcomCamUserClientClass "QcomCameraUserClient"
#define kQcomCamAbiVersion 2u

#define kQcomCamRingSlots 3u
/* Primary slot size fits 13MP (4208x3120 RAW10 = 16,423,680 bytes); fallback fits 5MP (2592x1944 = 6,314,112 bytes). */
#define kQcomCamSlotBytesMax (17u * 1024u * 1024u)
#define kQcomCamSlotBytesFallback (6656u * 1024u)

enum QcomCamSelector {
    /* in: [sensorIdx, modeIdx] -> out: [width, height, stride, bayer, minVts, lineNs, gainUnity, gainMax, slotBytes] */
    kQcomCamSelStart = 0,
    /* in: [] -> out: [] */
    kQcomCamSelStop = 1,
    /* in: [timeoutMs] -> out: [slotIdx, sequence, timestampMach, expLines, gain, frameLines, sensorIdx, frameBytes] */
    kQcomCamSelAcquireFrame = 2,
    /* in: [slotIdx] -> out: [] */
    kQcomCamSelReleaseFrame = 3,
    /* in: [expLines, gain, frameLines] -> out: [] */
    kQcomCamSelSetExposure = 4,
    /* in: [] -> out: [sensorCount, activeSensor, streaming, framesDone, framesGiven, errors, activeMode, slotBytes] */
    kQcomCamSelGetStatus = 5,
    /* structIn: null-terminated ASCII string <= 240 bytes */
    kQcomCamSelLog = 6,
};

#ifdef KERNEL
#ifdef __cplusplus
class IOBufferMemoryDescriptor;
IOBufferMemoryDescriptor *qcom_cam_uc_memory(uint32_t type);
#endif
void qcom_cam_uc_open(void);
void qcom_cam_uc_close(void);
int qcom_cam_uc_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[9]);
int qcom_cam_uc_stop(void);
int qcom_cam_uc_acquire(uint32_t timeoutMs, uint64_t out[8]);
int qcom_cam_uc_release(uint32_t slotIdx);
int qcom_cam_uc_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines);
void qcom_cam_uc_get_status(uint64_t out[8]);
void qcom_cam_uc_log(const char *msg);
#endif

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_ABI_H */
