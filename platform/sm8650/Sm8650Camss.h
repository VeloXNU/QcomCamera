/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_PLATFORM_SM8650_CAMSS_H
#define QCOM_CAMERA_PLATFORM_SM8650_CAMSS_H

#include <stdint.h>

#include "QcomCameraPlatform.h"
#include "Sm8650CsiphyV220.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SM8650 (Pineapple / qvanise) physical MMIO windows. */
#define QCOM_SM8650_GCC_BASE          0x00100000ULL
#define QCOM_SM8650_GCC_SIZE          0x00030000ULL
#define QCOM_SM8650_TLMM_BASE         0x0f100000ULL
#define QCOM_SM8650_TLMM_SIZE         0x00100000ULL
#define QCOM_SM8650_CAMCC_BASE        0x0ade0000ULL
#define QCOM_SM8650_CAMCC_SIZE        0x00020000ULL
#define QCOM_SM8650_CPAS_BASE         0x0ac13000ULL
#define QCOM_SM8650_CPAS_SIZE         0x00001000ULL
#define QCOM_SM8650_CSID_LITE0_BASE   0x0accb000ULL
#define QCOM_SM8650_CSID_LITE0_SIZE   0x00002800ULL
#define QCOM_SM8650_CSIPHY1_BASE      0x0ace6000ULL
#define QCOM_SM8650_CSIPHY3_BASE      0x0acea000ULL
#define QCOM_SM8650_CSIPHY_SIZE       0x00002000ULL
#define QCOM_SM8650_TPG13_BASE        0x0acf6000ULL
#define QCOM_SM8650_TPG13_SIZE        0x00001000ULL
#define QCOM_SM8650_APPS_SMMU_BASE    0x15000000ULL
#define QCOM_SM8650_APPS_SMMU_SIZE    0x000d0000ULL

/* SM8650 IFE SMMU Stream IDs (msm_cam_smmu_ife iommus=<0x51 0x800 0x20>). */
#define QCOM_SM8650_CAM_SMMU_SID0     0x0800u
#define QCOM_SM8650_CAM_SMMU_SID1     0x0820u

/* GCC camera clock CBCR offsets (gcc-pineapple.c). */
#define QCOM_SM8650_GCC_CAM_AHB_CBCR      0x26004u
#define QCOM_SM8650_GCC_CAM_HF_AXI_CBCR   0x26010u
#define QCOM_SM8650_GCC_CAM_SF_AXI_CBCR   0x2601cu
#define QCOM_SM8650_GCC_CAM_XO_CBCR       0x26028u

/* CAMCC Titan Top GDSC & PLL2 (Rivian EVO) & MCLK1/MCLK4 offsets. */
#define QCOM_SM8650_CAM_TITAN_GDSCR   0x132bcu
#define QCOM_SM8650_PLL2_BASE         0x02000u
#define QCOM_SM8650_PLL_MODE          0x00u
#define QCOM_SM8650_PLL_OPMODE        0x04u
#define QCOM_SM8650_PLL_STATUS        0x0cu
#define QCOM_SM8650_PLL_L_VAL         0x10u
#define QCOM_SM8650_PLL_USER_CTL      0x14u
#define QCOM_SM8650_PLL_USER_CTL_U    0x18u
#define QCOM_SM8650_PLL_CFG_CTL       0x1cu
#define QCOM_SM8650_PLL_CFG_CTL_U     0x20u
#define QCOM_SM8650_PLL_CFG_CTL_U1    0x24u
#define QCOM_SM8650_PLL_TEST_CTL      0x28u
#define QCOM_SM8650_PLL_TEST_CTL_U    0x2cu

#define QCOM_SM8650_MCLK1_CMD_RCGR    0x1501cu
#define QCOM_SM8650_MCLK1_CBCR        0x15034u
#define QCOM_SM8650_MCLK4_CMD_RCGR    0x15070u
#define QCOM_SM8650_MCLK4_CBCR        0x15088u

/* CAMCC PLL0 (Lucid EVO 1200 MHz) & CAMSS RCG/CBCR offsets. */
#define QCOM_SM8650_PLL0_BASE         0x00000u
#define QCOM_SM8650_LVO_MODE          0x00u
#define QCOM_SM8650_LVO_OPMODE        0x04u
#define QCOM_SM8650_LVO_STATUS        0x0cu
#define QCOM_SM8650_LVO_L_VAL         0x10u
#define QCOM_SM8650_LVO_ALPHA         0x14u
#define QCOM_SM8650_LVO_USER_CTL      0x18u
#define QCOM_SM8650_LVO_USER_CTL_U    0x1cu
#define QCOM_SM8650_LVO_CFG_CTL       0x20u
#define QCOM_SM8650_LVO_CFG_CTL_U     0x24u
#define QCOM_SM8650_LVO_CFG_CTL_U1    0x28u
#define QCOM_SM8650_LVO_TEST_CTL_U    0x30u
#define QCOM_SM8650_LVO_CAL_INIT      0x34u

#define QCOM_SM8650_RCG_SLOW_AHB      0x10034u
#define QCOM_SM8650_RCG_FAST_AHB      0x10018u
#define QCOM_SM8650_RCG_CPHY_RX       0x1104cu
#define QCOM_SM8650_RCG_IFE_LITE      0x13000u
#define QCOM_SM8650_RCG_IFE_LITE_CSID 0x13028u
#define QCOM_SM8650_RCG_CSID          0x13238u
#define QCOM_SM8650_RCG_CAMNOC_AXI_RT 0x1325cu
#define QCOM_SM8650_CAM_XO_CBCR       0x132ecu
#define QCOM_SM8650_RCG_ICP           0x131a4u
#define QCOM_SM8650_ICP_CBCR          0x131bcu
#define QCOM_SM8650_ICP_AHB_CBCR      0x131c8u

/* CSIPHY1 (Front) & CSIPHY3 (Rear) CAMCC timer/core clock offsets. */
#define QCOM_SM8650_RCG_CSI1_PHY_TIMER  0x15104u
#define QCOM_SM8650_CSI1_PHY_TIMER_CBCR 0x1511cu
#define QCOM_SM8650_CSIPHY1_CBCR        0x15120u
#define QCOM_SM8650_RCG_CSI3_PHY_TIMER  0x15144u
#define QCOM_SM8650_CSI3_PHY_TIMER_CBCR 0x1515cu
#define QCOM_SM8650_CSIPHY3_CBCR        0x15160u

/* CSID-Lite0 & VFE-Lite0 RDI0 offsets (relative to kCsidLite0Base). */
#define QCOM_SM8650_VFE_LITE_BUS_IRQ_STATUS0 0x1228u
#define QCOM_SM8650_VFE_LITE_BUS_IRQ_STATUS1 0x122cu
#define QCOM_SM8650_VFE_LITE_WM0_ADDR        0x1404u
#define QCOM_SM8650_CSID_RDI0_IRQ_STATUS     0x00ecu

typedef struct QcomSm8650RcgCfg {
    uint32_t off;
    uint32_t cfg;
} QcomSm8650RcgCfg;

const QcomCamSocDesc *qcom_sm8650_soc_desc(void);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_PLATFORM_SM8650_CAMSS_H */
