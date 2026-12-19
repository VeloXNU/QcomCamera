/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "SensorRegistry.h"
#include "Sm8650CsiphyV220.h"
#include "models/qvanise.h"

int main() {
    assert(qcom_cam_sensor_count() == 2u);
    const QcomCamSensorSpec *rear = qcom_cam_sensor_by_index(0u);
    const QcomCamSensorSpec *front = qcom_cam_sensor_by_index(1u);
    assert(rear != nullptr && front != nullptr);
    assert(qcom_cam_sensor_by_index(2u) == nullptr);
    assert(qcom_cam_sensor_by_name("ov13b10_qvanise") == rear);
    assert(qcom_cam_sensor_by_name("ov20b40_panax") == front);
    assert(qcom_cam_sensor_by_name("unknown") == nullptr);

    assert(rear->sensor_index == 0u);
    assert(rear->mode_count == 4u);
    assert(rear->power_up_count > 0u && rear->power_down_count > 0u);
    assert(rear->init_count > 0u && rear->stream_on_count > 0u && rear->stream_off_count > 0u);
    assert(rear->grp_on_count > 0u && rear->grp_off_count > 0u);
    assert(rear->id_data_bytes == 1u);
    assert((0x56u & rear->expected_id_mask) == (rear->expected_id & rear->expected_id_mask));

    assert(front->sensor_index == 1u);
    assert(front->mode_count == 2u);
    assert(front->exp_20bit == 1u);
    assert((0x5620u & front->expected_id_mask) == (front->expected_id & front->expected_id_mask));

    for (uint32_t s = 0; s < 2u; ++s) {
        const QcomCamSensorSpec *sp = qcom_cam_sensor_by_index(s);
        for (uint32_t m = 0; m < sp->mode_count; ++m) {
            const QcomCamMode &md = sp->modes[m];
            assert(md.width > 0u && md.height > 0u);
            assert(md.fps_milli >= 15000u && md.fps_milli <= 240000u);
            assert(md.frame_length_lines > 0u);
            assert(md.regs != nullptr && md.reg_count > 0u);
        }
    }

    assert(gQcomCsiphy2PhV220Count == 103u);

    const QcomCamDeviceProfile *prof = qcom_active_camera_profile();
    assert(prof != nullptr && strcmp(prof->deviceName, "qvanise") == 0);
    assert(strcmp(prof->socName, "sm8650") == 0);
    assert(prof->sensorCount == 2u);
    assert(strcmp(prof->sensors[0].name, "ov13b10") == 0);
    assert(strcmp(prof->sensors[1].name, "ov20b40") == 0);
    assert(prof->metalIspEnabled);
    assert(prof->ringSlots == 5u);
    assert(prof->maxGpuInFlight == 2u);
    assert(prof->flashSpmiSid == 1u && prof->flashBaseAddr == 0xee00u && prof->flashLedMask == 3u);
    assert(prof->sensors[0].actuatorSlave8 == 0x18u);
    assert(prof->sensors[1].actuatorSlave8 == 0u);
    assert(prof->swPhotoEncoderFallback);
    assert(prof->realtimeH264MovieRec);

    printf("PASS test_sensors\n");
    return 0;
}
