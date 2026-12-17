/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>

#include "CameraSession.h"
#include "FormatCatalog.h"
#include "QcomCameraAbi.h"
#include "SensorRegistry.h"

int main() {
    assert(qcom_cam_rear_format_count() == 6u);
    assert(qcom_cam_front_format_count() == 14u);

    for (uint32_t i = 0; i < qcom_cam_rear_format_count(); ++i) {
        const QcomCamFormatSpec &f = kQcomRearFormats[i];
        assert(f.sensorW > 0u && f.sensorH > 0u);
        assert(f.cropW <= f.sensorW && f.cropH <= f.sensorH);
        assert(f.preGdcW <= f.cropW && f.preGdcH <= f.cropH);
        assert(f.outW > 0u && f.outH > 0u);
        assert(f.minFps > 0u && f.minFps <= f.maxFps);
    }

    bool sawExpandingGdc = false;
    for (uint32_t i = 0; i < qcom_cam_front_format_count(); ++i) {
        const QcomCamFormatSpec &f = kQcomFrontFormats[i];
        assert(f.sensorW > 0u && f.sensorH > 0u);
        assert(f.cropW <= f.sensorW && f.cropH <= f.sensorH);
        assert(f.preGdcW <= f.cropW && f.preGdcH <= f.cropH);
        assert(f.gdcSupported);
        if (f.postGdcW > f.preGdcW) sawExpandingGdc = true;
        assert(f.outW > 0u && f.outH > 0u);
        assert(f.minFps > 0u && f.minFps <= f.maxFps);
    }
    assert(sawExpandingGdc);

    /* Check Front format requests map cleanly onto OV20B40 modes */
    const QcomCamSensorSpec *front = qcom_cam_sensor_by_name("ov20b40_panax");
    assert(front != nullptr);
    uint32_t mFront30 = qcom_cam_select_mode(front, 2592u, 1944u, 30000u, false, kQcomCamSlotBytesMax);
    assert(front->modes[mFront30].width == 2592u);

    printf("PASS test_format_catalog\n");
    return 0;
}
