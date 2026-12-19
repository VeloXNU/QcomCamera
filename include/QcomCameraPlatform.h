/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_PLATFORM_H
#define QCOM_CAMERA_PLATFORM_H

#include <stdint.h>
#include <stdbool.h>
#include "QcomCameraSensor.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t reg_addr;
    uint8_t reg_data;
    uint8_t delay_us;
} QcomCsiphyReg;

typedef struct {
    const char *soc_name;
    uint64_t gcc_base;
    uint64_t gcc_size;
    uint64_t tlmm_base;
    uint64_t tlmm_size;
    uint64_t camcc_base;
    uint64_t camcc_size;
    uint64_t cpas_base;
    uint64_t cpas_size;
    uint64_t csid_lite0_base;
    uint64_t csid_lite0_size;
    uint64_t csiphy_size;
    uint64_t csiphy_bases[6];
    uint64_t tpg13_base;
    uint64_t tpg13_size;
    uint64_t apps_smmu_base;
    uint64_t apps_smmu_size;
    uint16_t smmu_ife_sids[2];
} QcomCamSocDesc;

typedef struct {
    const QcomCamSensorSpec *sensors[4];
    uint32_t sensor_count;
} QcomCamBoardSensors;

void qcom_cam_platform_run_worker(uint32_t bootMode);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_PLATFORM_H */
