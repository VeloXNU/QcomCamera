/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_MODEL_H
#define QCOM_CAMERA_MODEL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum QcomCamPosition {
    QCOM_CAM_POS_BACK = 1,
    QCOM_CAM_POS_FRONT = 2,
} QcomCamPosition;

typedef struct QcomCamSensorProfile {
    uint32_t sensorIdx;
    const char *name;
    const char *portTypeKey;
    QcomCamPosition position;
    uint32_t activeW;
    uint32_t activeH;
    uint32_t previewW;
    uint32_t previewH;
    uint32_t stillW;
    uint32_t stillH;
    float focalLengthMm;
    float fNumber;
    double pixelSizeUm;
    uint32_t blackLevel;
    uint32_t maxFps;
    bool gdcRequired;
    float gdcK1;
    float gdcK2;
    float ccm[9];
    uint8_t actuatorSlave8;
    uint8_t actuatorCciMaster;
    uint16_t actuatorInfPos;
    uint16_t actuatorMacroPos;
    uint16_t actuatorMaxPos;
} QcomCamSensorProfile;

typedef struct QcomCamDeviceProfile {
    const char *deviceName;
    const char *socName;
    const char *appleModelId;
    bool bgraPreviewRequired;
    bool metalIspEnabled;
    bool swPhotoEncoderFallback;
    bool realtimeH264MovieRec;
    bool silenceAudioFallback;
    uint32_t ringSlots;
    uint32_t maxGpuInFlight;
    uint8_t flashSpmiSid;
    uint16_t flashBaseAddr;
    uint8_t flashLedMask;
    uint16_t flashMaxTorchMa;
    uint16_t flashMaxFlashMa;
    uint32_t sensorCount;
    const QcomCamSensorProfile *sensors;
} QcomCamDeviceProfile;

static inline const QcomCamDeviceProfile *qcom_active_camera_profile(void);
static inline const QcomCamDeviceProfile *qcom_cam_active_profile(void);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_MODEL_H */
