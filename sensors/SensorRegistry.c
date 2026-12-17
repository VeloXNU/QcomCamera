/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "SensorRegistry.h"
#include <string.h>

static const QcomCamSensorSpec *const kBuiltinSensors[2] = {
    &gQcomSensorOv13b10,
    &gQcomSensorOv20b40,
};

uint32_t qcom_cam_sensor_count(void) {
    return 2u;
}

const QcomCamSensorSpec *qcom_cam_sensor_by_index(uint32_t idx) {
    if (idx >= 2u) return NULL;
    return kBuiltinSensors[idx];
}

const QcomCamSensorSpec *qcom_cam_sensor_by_name(const char *name) {
    if (!name) return NULL;
    for (uint32_t i = 0; i < 2u; ++i) {
        if (strcmp(kBuiltinSensors[i]->name, name) == 0) {
            return kBuiltinSensors[i];
        }
    }
    return NULL;
}
