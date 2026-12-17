/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_MODEL_QVANISE_H
#define QCOM_CAMERA_MODEL_QVANISE_H

#include "CameraModel.h"

#ifdef __cplusplus
extern "C" {
#endif

static const QcomCamSensorProfile kQcomQvaniseSensors[2] = {
    {
        0u, "ov13b10", "PortTypeBack", QCOM_CAM_POS_BACK,
        4208u, 3120u, 1920u, 1440u, 4032u, 3024u,
        3.55f, 2.0f, 1.12, 64u, 120u, false,
    },
    {
        1u, "ov20b40", "PortTypeFrontSuperWide", QCOM_CAM_POS_FRONT,
        2592u, 1944u, 1920u, 1440u, 2592u, 1944u,
        2.22f, 2.2f, 1.0, 64u, 60u, true,
    },
};

static inline const QcomCamDeviceProfile *qcom_active_camera_profile(void) {
    static const QcomCamDeviceProfile kProfile = {
        "qvanise",
        "sm8650",
#ifdef QCAM_APPLE_MODEL_ID
        QCAM_APPLE_MODEL_ID,
#else
        "J820",
#endif
        false,
        false,
        true,
        true,
        true,
        2u,
        kQcomQvaniseSensors,
    };
    return &kProfile;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_MODEL_QVANISE_H */
