/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_PLATFORM_QCOM_TLMM_CCI_H
#define QCOM_CAMERA_PLATFORM_QCOM_TLMM_CCI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_TLMM_PULL_NONE      0u
#define QCOM_TLMM_PULL_UP        3u
#define QCOM_TLMM_OE             (1u << 9)
#define QCOM_TLMM_EGPIO_PRESENT  (1u << 11)
#define QCOM_TLMM_EGPIO_ENABLE   (1u << 12)
#define QCOM_TLMM_DRIVE_2MA      0u
#define QCOM_TLMM_DRIVE_4MA      (1u << 6)

static inline uint32_t qcom_tlmm_func(uint32_t fn) {
    return (fn & 0xfu) << 2;
}

static inline uint32_t qcom_tlmm_ctl_off(unsigned gpio) {
    return gpio * 0x1000u;
}

static inline uint32_t qcom_tlmm_io_off(unsigned gpio) {
    return qcom_tlmm_ctl_off(gpio) + 4u;
}

typedef struct QcomCamPinSave {
    uint32_t rst_cfg;
    uint32_t rst_io;
    uint32_t vana_cfg;
    uint32_t vana_io;
} QcomCamPinSave;

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_PLATFORM_QCOM_TLMM_CCI_H */
