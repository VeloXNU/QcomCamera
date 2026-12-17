/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_SENSOR_REGISTRY_H
#define QCOM_CAMERA_SENSOR_REGISTRY_H

#include "QcomCameraSensor.h"
#include "Ov13b10.h"
#include "Ov20b40.h"

#ifdef __cplusplus
extern "C" {
#endif

const QcomCamSensorSpec *qcom_cam_sensor_by_name(const char *name);
const QcomCamSensorSpec *qcom_cam_sensor_by_index(uint32_t idx);
uint32_t qcom_cam_sensor_count(void);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_SENSOR_REGISTRY_H */
