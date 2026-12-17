/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ABI forwarding adapter for iPadOS 18.6.2 (22G100 / xnu-11417). */

#include <stdbool.h>
#include <stdint.h>

extern void qcom_camera_probe(void);
extern int nt01_cam_cmd_db_info(unsigned idx, uint32_t *address, uint16_t *levels, unsigned *level_count);
extern int nt01_cam_rpmh_xfer(uint32_t addr, bool write, uint32_t *val);
extern bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);

/* Overrides WEAK_DEFAULT nt01_camera_probe in libPhase3bDisplayHidAes.a. */
void nt01_camera_probe(void) {
    qcom_camera_probe();
}

int qcom_cam_cmd_db_info(unsigned idx, uint32_t *address, uint16_t *levels, unsigned *level_count) {
    return nt01_cam_cmd_db_info(idx, address, levels, level_count);
}

int qcom_cam_rpmh_xfer(uint32_t addr, bool write, uint32_t *val) {
    return nt01_cam_rpmh_xfer(addr, write, val);
}

bool qcom_cam_gpu_fences(uint32_t *submitted, uint32_t *retired) {
    return native_adreno_fences(submitted, retired);
}
