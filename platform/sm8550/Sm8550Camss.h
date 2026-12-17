/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_PLATFORM_SM8550_CAMSS_H
#define QCOM_CAMERA_PLATFORM_SM8550_CAMSS_H

#include "QcomCameraPlatform.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SM8550 (Kalama) CAMSS MMIO scaffold for multi-SoC bringup. */
#define QCOM_SM8550_GCC_BASE        0x00100000ULL
#define QCOM_SM8550_TLMM_BASE       0x0f100000ULL
#define QCOM_SM8550_CAMCC_BASE      0x0ade0000ULL
#define QCOM_SM8550_CPAS_BASE       0x0ac00000ULL
#define QCOM_SM8550_CSID_LITE0_BASE 0x0accb000ULL
#define QCOM_SM8550_APPS_SMMU_BASE  0x15000000ULL

static inline QcomCamSocDesc qcom_sm8550_default_soc_desc(void) {
    QcomCamSocDesc d = {
        "sm8550",
        QCOM_SM8550_GCC_BASE,
        0x00030000ULL,
        QCOM_SM8550_TLMM_BASE,
        0x00100000ULL,
        QCOM_SM8550_CAMCC_BASE,
        0x00020000ULL,
        QCOM_SM8550_CPAS_BASE,
        0x00001000ULL,
        QCOM_SM8550_CSID_LITE0_BASE,
        0x00002800ULL,
        0x00002000ULL,
        {0ULL, 0x0ace4000ULL, 0ULL, 0x0ace8000ULL, 0ULL, 0ULL},
        0ULL,
        0ULL,
        QCOM_SM8550_APPS_SMMU_BASE,
        0x000d0000ULL,
        {0x0800u, 0x0820u},
    };
    return d;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_PLATFORM_SM8550_CAMSS_H */
