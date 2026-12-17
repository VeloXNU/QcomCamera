/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_H
#define QCOM_CAMERA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum QcomCamResult {
    QCOM_CAM_OK = 0,
    QCOM_CAM_ERR_INVALID = -22,
    QCOM_CAM_ERR_UNSUPPORTED = -45,
    QCOM_CAM_ERR_BUSY = -16,
    QCOM_CAM_ERR_TIMEOUT = -60,
    QCOM_CAM_ERR_NOT_READY = -11,
    QCOM_CAM_ERR_NO_MEM = -12,
    QCOM_CAM_ERR_IO = -5,
} QcomCamResult;

void qcom_camera_probe(void);
extern volatile uint32_t qcom_camera_stats[16];

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_H */
