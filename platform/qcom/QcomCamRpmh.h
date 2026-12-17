/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_PLATFORM_QCOM_RPMH_H
#define QCOM_CAMERA_PLATFORM_QCOM_RPMH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_CAM_RPMH_MAX_LEVELS 16u

/* Logical camera power rails resolved from AOP cmd-db via OS adapter hooks. */
enum QcomCamRailIdx {
    QCOM_CAM_RAIL_LDOM5 = 0, /* 1800 mV (cam_vio) */
    QCOM_CAM_RAIL_LDOM1 = 1, /* 1250 mV (rear cam_vdig) */
    QCOM_CAM_RAIL_LDOM2 = 2, /* 1056 mV (front cam_vdig) */
    QCOM_CAM_RAIL_LDOM6 = 3, /* 2800 mV (rear cam_vaf) */
    QCOM_CAM_RAIL_BOBB1 = 4, /* 3700 mV (cam_v_custom1) */
    QCOM_CAM_RAIL_LDOI2 = 5, /*  880 mV (csiphy 0.9V) */
    QCOM_CAM_RAIL_LDOI3 = 6, /* 1200 mV (csiphy 1.2V) */
    QCOM_CAM_RAIL_MMCX  = 7, /* ARC level for cam_cc_titan_top_gdsc */
    QCOM_CAM_RAIL_COUNT = 8,
};

typedef struct QcomCamRailState {
    uint32_t addr;
    uint32_t old_mv;
    uint32_t old_en;
    uint32_t old_mode;
    uint16_t levels[QCOM_CAM_RPMH_MAX_LEVELS];
    unsigned level_count;
    bool enabled_by_us;
    bool mmcx_voted_by_us;
} QcomCamRailState;

static inline uint32_t qcom_cam_vrm_payload(uint32_t raw) {
    return raw & ~(1u << 31);
}

/* OS-adapter-provided hooks forwarding into platform GMU/RPMh transport. */
int qcom_cam_cmd_db_info(unsigned idx, uint32_t *address, uint16_t *levels, unsigned *level_count);
int qcom_cam_rpmh_xfer(uint32_t addr, bool write, uint32_t *val);
bool qcom_cam_gpu_fences(uint32_t *submitted, uint32_t *retired);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_PLATFORM_QCOM_RPMH_H */
