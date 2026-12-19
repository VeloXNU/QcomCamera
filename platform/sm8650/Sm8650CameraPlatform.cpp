/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8650 (Pineapple) CAMSS/CSIPHY/VFE-Lite RDI0 platform driver for QcomCamera. */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "ActiveModel.h"
#include "AeAwbControl.h"
#include "CameraRing.h"
#include "CameraSession.h"
#include "CciProtocol.h"
#include "QcomCamRpmh.h"
#include "QcomCamSmmu.h"
#include "QcomCamTlmmCci.h"
#include "QcomCamera.h"
#include "QcomCameraAbi.h"
#include "SensorRegistry.h"
#include "Sm8650Camss.h"
#include "Sm8650CsiphyV220.h"

static_assert(QCOM_MODEL_RING_SLOTS == kQcomCamRingSlots, "ring slot mismatch");

extern kmod_info_t g_kernel_kmod_info;
extern "C" void qcom_camera_service_static_init(void) __asm__("__GLOBAL__sub_I_QcomCameraService.cpp");
extern "C" void qcom_camera_service_start(void);

extern "C" {
volatile uint32_t qcom_camera_stats[16]{};
}

static const QcomCamSocDesc kSm8650SocDesc = {
    "sm8650",
    QCOM_SM8650_GCC_BASE,
    QCOM_SM8650_GCC_SIZE,
    QCOM_SM8650_TLMM_BASE,
    QCOM_SM8650_TLMM_SIZE,
    QCOM_SM8650_CAMCC_BASE,
    QCOM_SM8650_CAMCC_SIZE,
    QCOM_SM8650_CPAS_BASE,
    QCOM_SM8650_CPAS_SIZE,
    QCOM_SM8650_CSID_LITE0_BASE,
    QCOM_SM8650_CSID_LITE0_SIZE,
    QCOM_SM8650_CSIPHY_SIZE,
    {
        0ULL,
        QCOM_SM8650_CSIPHY1_BASE,
        0ULL,
        QCOM_SM8650_CSIPHY3_BASE,
        0ULL,
        0ULL,
    },
    QCOM_SM8650_TPG13_BASE,
    QCOM_SM8650_TPG13_SIZE,
    QCOM_SM8650_APPS_SMMU_BASE,
    QCOM_SM8650_APPS_SMMU_SIZE,
    {QCOM_SM8650_CAM_SMMU_SID0, QCOM_SM8650_CAM_SMMU_SID1},
};

extern "C" const QcomCamSocDesc *qcom_sm8650_soc_desc(void) {
    return &kSm8650SocDesc;
}

namespace {

QCAM_CONST_SEC
static const QcomCsiphyReg kCsiphyCommonRegs[4] = {
    {0x1084u, 0x00u, 0u},
    {0x108cu, 0x00u, 1u},
    {0x101cu, 0x7au, 0u},
    {0x1018u, 0x01u, 0u},
};

QCAM_CONST_SEC
static const QcomCsiphyReg kCsiphyIrqRegs[11] = {
    {0x102cu, 0xffu, 0u},
    {0x1030u, 0xffu, 0u},
    {0x1034u, 0xfbu, 0u},
    {0x1038u, 0xffu, 0u},
    {0x103cu, 0x7fu, 0u},
    {0x1040u, 0xffu, 0u},
    {0x1044u, 0xffu, 0u},
    {0x1048u, 0xefu, 0u},
    {0x104cu, 0xffu, 0u},
    {0x1050u, 0xffu, 0u},
    {0x1054u, 0xffu, 100u},
};

QCAM_CONST_SEC
static const QcomSm8650RcgCfg kCamssRcgs[7] = {
    {QCOM_SM8650_RCG_SLOW_AHB, 0x20eu},      /* 80 MHz */
    {QCOM_SM8650_RCG_FAST_AHB, 0x203u},      /* 300 MHz */
    {QCOM_SM8650_RCG_CPHY_RX, 0x104u},       /* 480 MHz */
    {QCOM_SM8650_RCG_IFE_LITE, 0x104u},      /* 480 MHz */
    {QCOM_SM8650_RCG_IFE_LITE_CSID, 0x104u}, /* 480 MHz */
    {QCOM_SM8650_RCG_CSID, 0x104u},          /* 480 MHz */
    {QCOM_SM8650_RCG_CAMNOC_AXI_RT, 0x301u}, /* 400 MHz */
};

QCAM_CONST_SEC
static const uint32_t kCamssCbcrs[17] = {
    0x132d0u, /* cam_cc_core_ahb_clk (CPAS/CAMSS AHB fabric) */
    0x13220u, /* cpas_ahb */
    0x1322cu, /* cpas_fast_ahb */
    0x13290u, /* camnoc_dcd_xo */
    0x13294u, /* camnoc_xo */
    0x132b8u, /* qdss_debug_xo */
    0x13314u, /* drv_xo */
    0x13318u, /* drv_ahb */
    0x13274u, /* camnoc_axi_rt */
    0x13284u, /* camnoc_axi_nrt */
    0x13250u, /* csid */
    0x15100u, /* csid_csiphy_rx */
    0x13050u, /* ife_lite_ahb */
    0x13024u, /* cpas_ife_lite */
    0x13018u, /* ife_lite */
    0x13040u, /* ife_lite_csid */
    0x1304cu, /* ife_lite_cphy_rx */
};
constexpr unsigned kCamssCbcrCount = sizeof(kCamssCbcrs) / sizeof(kCamssCbcrs[0]);

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

bool mapWindow(Window &w, uint64_t phys, uint64_t size) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

void unmapWindow(Window &w) {
    if (w.map) w.map->release();
    w = {};
}

inline uint32_t rd32(const Window &w, uint32_t off) {
    const uint32_t v = w.va[off / 4u];
    __asm__ volatile("dmb oshld" ::: "memory");
    return v;
}

inline void wr32(const Window &w, uint32_t off, uint32_t v) {
    w.va[off / 4u] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

void spinUs(uint32_t us) {
    static uint64_t freq = 0;
    if (!freq) {
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        if (!freq) freq = 19200000ULL;
    }
    uint64_t start = 0, now = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    const uint64_t ticks = (freq * us) / 1000000ULL + 1ULL;
    do {
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
    } while (now - start < ticks);
}

bool waitMask(const Window &w, uint32_t off, uint32_t mask, uint32_t want, uint32_t timeoutUs) {
    for (uint32_t waited = 0; waited <= timeoutUs; waited += 10u) {
        if ((rd32(w, off) & mask) == want) return true;
        spinUs(10u);
    }
    return false;
}

struct CamHw {
    Window gcc, tlmm, camcc;
    Window cpas, csidLite0, csiphy, tpg13, smmu;
    QcomCamRailState rails[QCOM_CAM_RAIL_COUNT]{};
    bool gccEn = false, gdscEn = false, pll2En = false, pll0En = false;
    bool camssClksEn = false, cpasQchUp = false;
    uint32_t camssCbcrSaved[kCamssCbcrCount]{};
    uint32_t csiphyTimerSaved = 0, csiphyCbcrSaved = 0;
    bool csiphyOnFlag = false;
    uint8_t activePhyIdx = 0;
    QcomCamSmmuPlan smmuPlans[2]{};
    bool smmuMapped[2]{};
    uint32_t mclkSavedCfg[2]{}, mclkSavedCbcr[2]{};
    uint32_t mclkSavedPin[2]{};
    bool mclkActive[2]{};
    uint32_t mode = 0;
};

CamHw *gCamPtr = nullptr;
#define gCam (*gCamPtr)

inline void tlmmWriteCtl(uint8_t gpio, uint32_t cfg) {
    if (rd32(gCam.tlmm, qcom_tlmm_ctl_off(gpio)) & QCOM_TLMM_EGPIO_PRESENT) {
        cfg |= QCOM_TLMM_EGPIO_ENABLE;
    }
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(gpio), cfg);
}

bool initCmdDb() {
    for (unsigned i = 0; i < QCOM_CAM_RAIL_COUNT; ++i) {
        if (qcom_cam_cmd_db_info(i, &gCam.rails[i].addr, gCam.rails[i].levels, &gCam.rails[i].level_count) != 0) {
            return false;
        }
    }
    return true;
}

bool vrmRailOn(unsigned idx, uint32_t mv) {
    QcomCamRailState &r = gCam.rails[idx];
    if (!r.addr) return false;
    if (r.enabled_by_us) return true;
    uint32_t rdMv = 0, rdEn = 0, rdMode = 0;
    const int rc0 = qcom_cam_rpmh_xfer(r.addr + 0u, false, &rdMv);
    const int rc1 = rc0 ? rc0 : qcom_cam_rpmh_xfer(r.addr + 4u, false, &rdEn);
    const int rc2 = rc1 ? rc1 : qcom_cam_rpmh_xfer(r.addr + 8u, false, &rdMode);
    if (rc2) {
        kprintf("QCOM_CAM rail[%u] read err=%d (%d/%d/%d)\n", idx, rc2, rc0, rc1, rc2);
        return false;
    }
    r.old_mv = qcom_cam_vrm_payload(rdMv);
    r.old_en = qcom_cam_vrm_payload(rdEn);
    r.old_mode = qcom_cam_vrm_payload(rdMode);
    if (r.old_en == 1u && r.old_mv >= mv) {
        qcom_camera_stats[7] |= (1u << idx);
        return true;
    }
    uint32_t wMv = mv, wMode = 7u, wEn = 1u;
    if (qcom_cam_rpmh_xfer(r.addr + 0u, true, &wMv) ||
        qcom_cam_rpmh_xfer(r.addr + 8u, true, &wMode) ||
        qcom_cam_rpmh_xfer(r.addr + 4u, true, &wEn)) {
        kprintf("QCOM_CAM rail[%u] write fail\n", idx);
        return false;
    }
    uint32_t chkMv = 0, chkEn = 0;
    if (qcom_cam_rpmh_xfer(r.addr + 0u, false, &chkMv) ||
        qcom_cam_rpmh_xfer(r.addr + 4u, false, &chkEn) ||
        qcom_cam_vrm_payload(chkEn) != 1u || qcom_cam_vrm_payload(chkMv) < mv) {
        kprintf("QCOM_CAM rail[%u] readback mismatch mv=%u en=%u want=%u\n",
                idx, qcom_cam_vrm_payload(chkMv), qcom_cam_vrm_payload(chkEn), mv);
        return false;
    }
    r.enabled_by_us = true;
    qcom_camera_stats[7] |= (1u << idx);
    return true;
}

void vrmRailOff(unsigned idx) {
    QcomCamRailState &r = gCam.rails[idx];
    if (!r.enabled_by_us || !r.addr) return;
    uint32_t en = r.old_en;
    (void)qcom_cam_rpmh_xfer(r.addr + 4u, true, &en);
    if (r.old_mv) {
        uint32_t mv = r.old_mv;
        (void)qcom_cam_rpmh_xfer(r.addr + 0u, true, &mv);
    }
    if (r.old_mode) {
        uint32_t md = r.old_mode;
        (void)qcom_cam_rpmh_xfer(r.addr + 8u, true, &md);
    }
    r.enabled_by_us = false;
}

bool camSubsysOn() {
    wr32(gCam.gcc, QCOM_SM8650_GCC_CAM_XO_CBCR, rd32(gCam.gcc, QCOM_SM8650_GCC_CAM_XO_CBCR) | 1u);
    if (!waitMask(gCam.gcc, QCOM_SM8650_GCC_CAM_XO_CBCR, 1u << 31, 0u, 1000u)) {
        kprintf("QCOM_CAM gcc_camera_xo_clk stuck (%08x)\n", rd32(gCam.gcc, QCOM_SM8650_GCC_CAM_XO_CBCR));
        return false;
    }
    wr32(gCam.gcc, QCOM_SM8650_GCC_CAM_AHB_CBCR, rd32(gCam.gcc, QCOM_SM8650_GCC_CAM_AHB_CBCR) | 1u);
    wr32(gCam.gcc, QCOM_SM8650_GCC_CAM_HF_AXI_CBCR, rd32(gCam.gcc, QCOM_SM8650_GCC_CAM_HF_AXI_CBCR) | 1u);
    wr32(gCam.gcc, QCOM_SM8650_GCC_CAM_SF_AXI_CBCR, rd32(gCam.gcc, QCOM_SM8650_GCC_CAM_SF_AXI_CBCR) | 1u);
    gCam.gccEn = true;

    const uint32_t before = rd32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR);
    if ((before & 1u) || !(before & (1u << 31))) {
        wr32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR, before & ~1u);
        if (!waitMask(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR, 1u << 31, 1u << 31, 50000u)) {
            kprintf("QCOM_CAM titan_top_gdsc failed (%08x -> %08x)\n",
                    before, rd32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR));
            return false;
        }
        gCam.gdscEn = true;
    }
    const uint32_t after = rd32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR);
    qcom_camera_stats[8] = ((before & 0xffffu) << 16) | (after >> 16);

    wr32(gCam.camcc, QCOM_SM8650_CAM_XO_CBCR, rd32(gCam.camcc, QCOM_SM8650_CAM_XO_CBCR) | 1u);
    (void)waitMask(gCam.camcc, QCOM_SM8650_CAM_XO_CBCR, 1u << 31, 0u, 1000u);
    return true;
}

bool pll2On() {
    const uint32_t base = QCOM_SM8650_PLL2_BASE;
    const uint32_t mode = rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE);
    if (mode & (1u | (1u << 31))) {
        qcom_camera_stats[9] = mode;
        return true;
    }
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_OPMODE, 0u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_MODE, mode & ~7u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_CFG_CTL, 0x10000030u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_CFG_CTL_U, 0x80890263u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_CFG_CTL_U1, 0x217u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_L_VAL, 0x32u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_USER_CTL, 0x1u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_USER_CTL_U, 0x0u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_TEST_CTL, 0x0u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_TEST_CTL_U, 0x0u);

    wr32(gCam.camcc, base + QCOM_SM8650_PLL_OPMODE, 0u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_MODE, (rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE) & ~1u) | 6u);
    spinUs(5u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_OPMODE, 1u);
    if (!waitMask(gCam.camcc, base + QCOM_SM8650_PLL_MODE, 1u << 31, 1u << 31, 2000u)) {
        qcom_camera_stats[9] = rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE);
        kprintf("QCOM_CAM pll2 lock failed (%08x)\n", qcom_camera_stats[9]);
        return false;
    }
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_USER_CTL, rd32(gCam.camcc, base + QCOM_SM8650_PLL_USER_CTL) | 0x7u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_MODE, rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE) | 1u);
    gCam.pll2En = true;
    qcom_camera_stats[9] = rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE);
    return true;
}

void pll2Off() {
    if (!gCam.pll2En) return;
    const uint32_t base = QCOM_SM8650_PLL2_BASE;
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_MODE, rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE) & ~1u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_MODE, rd32(gCam.camcc, base + QCOM_SM8650_PLL_MODE) & ~6u);
    wr32(gCam.camcc, base + QCOM_SM8650_PLL_OPMODE, 0u);
    gCam.pll2En = false;
}

void camSubsysOff() {
    pll2Off();
    if (gCam.gdscEn) {
        wr32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR, rd32(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR) | 1u);
        (void)waitMask(gCam.camcc, QCOM_SM8650_CAM_TITAN_GDSCR, 1u << 31, 0u, 1000u);
        gCam.gdscEn = false;
    }
}

bool pll0On() {
    const uint32_t base = QCOM_SM8650_PLL0_BASE;
    const uint32_t mode = rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE);
    if (mode & (1u | (1u << 31))) return true;
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_OPMODE, 0u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_MODE, mode & ~7u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_CFG_CTL, 0x82aa299cu);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_CFG_CTL_U, 0x8400u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_CFG_CTL_U1, 0x5u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_L_VAL, 0x4444003eu);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_ALPHA, 0x8000u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_USER_CTL, 0x20485699u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_USER_CTL_U, 0x182261u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_TEST_CTL_U, 0x3u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_CAL_INIT, 0x9000u);

    wr32(gCam.camcc, base + QCOM_SM8650_LVO_MODE, (rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE) & ~1u) | 6u);
    spinUs(5u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_OPMODE, 1u);
    if (!waitMask(gCam.camcc, base + QCOM_SM8650_LVO_MODE, 1u << 31, 1u << 31, 2000u)) {
        kprintf("QCOM_CAM pll0 lock failed (%08x)\n", rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE));
        return false;
    }
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_USER_CTL, rd32(gCam.camcc, base + QCOM_SM8650_LVO_USER_CTL) | 0x7u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_MODE, rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE) | 1u);
    gCam.pll0En = true;
    return true;
}

void pll0Off() {
    if (!gCam.pll0En) return;
    const uint32_t base = QCOM_SM8650_PLL0_BASE;
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_MODE, rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE) & ~1u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_MODE, rd32(gCam.camcc, base + QCOM_SM8650_LVO_MODE) & ~6u);
    wr32(gCam.camcc, base + QCOM_SM8650_LVO_OPMODE, 0u);
    gCam.pll0En = false;
}

bool setCamRcg(uint32_t cmdOff, uint32_t cfgVal) {
    wr32(gCam.camcc, cmdOff + 4u, cfgVal);
    wr32(gCam.camcc, cmdOff, rd32(gCam.camcc, cmdOff) | 1u);
    return waitMask(gCam.camcc, cmdOff, 1u, 0u, 1000u);
}

bool enableCbcr(uint32_t off, uint32_t &saved) {
    saved = rd32(gCam.camcc, off);
    wr32(gCam.camcc, off, saved | 1u);
    const uint32_t rd = rd32(gCam.camcc, off);
    if (rd & 2u) return true;
    return waitMask(gCam.camcc, off, 1u << 31, 0u, 1000u);
}

bool camssClocksOn() {
    if (!pll0On()) return false;
    for (const auto &r : kCamssRcgs) {
        if (!setCamRcg(r.off, r.cfg)) {
            kprintf("QCOM_CAM rcg %05x timeout\n", r.off);
            return false;
        }
    }
    gCam.camssClksEn = true;
    for (unsigned i = 0; i < kCamssCbcrCount; ++i) {
        if (!enableCbcr(kCamssCbcrs[i], gCam.camssCbcrSaved[i])) {
            kprintf("QCOM_CAM cbcr %05x timeout\n", kCamssCbcrs[i]);
            return false;
        }
    }
    return true;
}

void camssClocksOff() {
    if (gCam.camssClksEn) {
        for (int i = static_cast<int>(kCamssCbcrCount) - 1; i >= 0; --i) {
            if (!(gCam.camssCbcrSaved[i] & 1u)) {
                wr32(gCam.camcc, kCamssCbcrs[i], gCam.camssCbcrSaved[i] & ~1u);
            }
        }
        gCam.camssClksEn = false;
    }
    for (const auto &r : kCamssRcgs) {
        (void)setCamRcg(r.off, 0u);
    }
    pll0Off();
}

bool cpasQchannelHandshake(bool powerOn) {
    uint32_t icpAhbSaved = 0, icpSaved = 0;
    const bool icpRcgOk = setCamRcg(QCOM_SM8650_RCG_ICP, 0x301u);
    const bool icpAhbOk = icpRcgOk && enableCbcr(QCOM_SM8650_ICP_AHB_CBCR, icpAhbSaved);
    const bool icpOk = icpAhbOk && enableCbcr(QCOM_SM8650_ICP_CBCR, icpSaved);
    bool ok = icpOk;
    if (ok) {
        if (powerOn) {
            if ((rd32(gCam.cpas, 0x60u) & 1u) != 1u) {
                wr32(gCam.cpas, 0x5cu, 1u);
                ok = waitMask(gCam.cpas, 0x60u, 1u, 1u, 15000u);
            }
            if (ok) gCam.cpasQchUp = true;
        } else {
            wr32(gCam.cpas, 0x5cu, 0u);
            ok = waitMask(gCam.cpas, 0x60u, 3u, 0u, 15000u);
            gCam.cpasQchUp = false;
        }
    }
    if (!(icpSaved & 1u)) wr32(gCam.camcc, QCOM_SM8650_ICP_CBCR, icpSaved & ~1u);
    if (!(icpAhbSaved & 1u)) wr32(gCam.camcc, QCOM_SM8650_ICP_AHB_CBCR, icpAhbSaved & ~1u);
    (void)setCamRcg(QCOM_SM8650_RCG_ICP, 0u);
    return ok;
}

uint32_t smmuRd(void *ctx, unsigned off) { return rd32(*static_cast<const Window *>(ctx), off); }
void smmuWr(void *ctx, unsigned off, uint32_t val) { wr32(*static_cast<const Window *>(ctx), off, val); }

bool camSmmuAttach(uint64_t dmaPa, uint64_t dmaBytes) {
    const QcomCamSmmuIo io = {&gCam.smmu, smmuRd, smmuWr};
    QcomCamSmmuLock lock;
    if (!lock.ready()) {
        kprintf("QCOM_CAM smmu lock fail\n");
        return false;
    }
    bool ok = true;
    for (unsigned i = 0; i < 2u; ++i) {
        const uint16_t sid = kSm8650SocDesc.smmu_ife_sids[i];
        gCam.smmuPlans[i] = qcom_cam_smmu_plan_bypass(&io, sid, dmaPa, dmaBytes);
        const char *err = gCam.smmuPlans[i].error
            ? gCam.smmuPlans[i].error
            : qcom_cam_smmu_configure_bypass(&io, &gCam.smmuPlans[i], sid);
        if (err) {
            kprintf("QCOM_CAM smmu sid=%03x fail: %s\n", sid, err);
            ok = false;
            break;
        }
        gCam.smmuMapped[i] = true;
    }
    return ok;
}

void camSmmuDetach() {
    if (!gCam.smmu.va) return;
    const QcomCamSmmuIo io = {&gCam.smmu, smmuRd, smmuWr};
    QcomCamSmmuLock lock;
    if (!lock.ready()) return;
    for (unsigned i = 0; i < 2u; ++i) {
        if (gCam.smmuMapped[i]) {
            qcom_cam_smmu_clear_bypass_slot(&io, &gCam.smmuPlans[i]);
            gCam.smmuMapped[i] = false;
        }
    }
}

void dcacheCleanInv(uintptr_t va, size_t bytes) {
    __asm__ volatile("dsb sy" ::: "memory");
    for (size_t off = 0; off < bytes; off += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(va + off) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool mclkOn(uint8_t sensorIdx, uint8_t mclkIndex, uint8_t gpioMclk) {
    if (sensorIdx >= 2u) return false;
    if (!pll2On()) return false;
    const uint32_t rcgr = mclkIndex == 1u ? QCOM_SM8650_MCLK1_CMD_RCGR : QCOM_SM8650_MCLK4_CMD_RCGR;
    const uint32_t cbcr = mclkIndex == 1u ? QCOM_SM8650_MCLK1_CBCR : QCOM_SM8650_MCLK4_CBCR;
    gCam.mclkSavedCfg[sensorIdx] = rd32(gCam.camcc, rcgr + 4u);
    gCam.mclkSavedCbcr[sensorIdx] = rd32(gCam.camcc, cbcr);
    gCam.mclkSavedPin[sensorIdx] = rd32(gCam.tlmm, qcom_tlmm_ctl_off(gpioMclk));

    wr32(gCam.camcc, rcgr + 8u, 1u);
    wr32(gCam.camcc, rcgr + 12u, (~3u) & 0xffu);
    wr32(gCam.camcc, rcgr + 16u, (~4u) & 0xffu);
    wr32(gCam.camcc, rcgr + 4u, (3u << 8) | (2u << 12) | 19u);
    wr32(gCam.camcc, rcgr, rd32(gCam.camcc, rcgr) | 1u);
    if (!waitMask(gCam.camcc, rcgr, 1u, 0u, 1000u)) return false;

    wr32(gCam.camcc, cbcr, gCam.mclkSavedCbcr[sensorIdx] | 1u);
    if (!waitMask(gCam.camcc, cbcr, 1u << 31, 0u, 1000u)) return false;

    tlmmWriteCtl(gpioMclk, QCOM_TLMM_PULL_NONE | qcom_tlmm_func(1u) | QCOM_TLMM_DRIVE_4MA);
    gCam.mclkActive[sensorIdx] = true;
    qcom_camera_stats[sensorIdx == 0 ? 10 : 11] = rd32(gCam.camcc, cbcr);
    return true;
}

void mclkOff(uint8_t sensorIdx, uint8_t mclkIndex, uint8_t gpioMclk) {
    if (sensorIdx >= 2u || !gCam.mclkActive[sensorIdx]) return;
    const uint32_t rcgr = mclkIndex == 1u ? QCOM_SM8650_MCLK1_CMD_RCGR : QCOM_SM8650_MCLK4_CMD_RCGR;
    const uint32_t cbcr = mclkIndex == 1u ? QCOM_SM8650_MCLK1_CBCR : QCOM_SM8650_MCLK4_CBCR;
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(gpioMclk), gCam.mclkSavedPin[sensorIdx]);
    wr32(gCam.camcc, cbcr, gCam.mclkSavedCbcr[sensorIdx] & ~1u);
    (void)waitMask(gCam.camcc, cbcr, 1u << 31, 1u << 31, 500u);
    wr32(gCam.camcc, rcgr + 4u, gCam.mclkSavedCfg[sensorIdx]);
    wr32(gCam.camcc, rcgr, rd32(gCam.camcc, rcgr) | 1u);
    (void)waitMask(gCam.camcc, rcgr, 1u, 0u, 500u);
    gCam.mclkActive[sensorIdx] = false;
}

struct CciBus {
    uint8_t sda, scl;
    uint32_t savedCfg[2], savedIo[2];
    QcomCciOps ops;
};

void cciLine(uint8_t pin, bool high) {
    wr32(gCam.tlmm, qcom_tlmm_io_off(pin), 0u);
    tlmmWriteCtl(pin, QCOM_TLMM_PULL_UP | QCOM_TLMM_DRIVE_2MA | (high ? 0u : QCOM_TLMM_OE));
}
void cciSetSda(void *ctx, bool high) { cciLine(static_cast<CciBus *>(ctx)->sda, high); }
void cciSetScl(void *ctx, bool high) { cciLine(static_cast<CciBus *>(ctx)->scl, high); }
bool cciGetSda(void *ctx) {
    return (rd32(gCam.tlmm, qcom_tlmm_io_off(static_cast<CciBus *>(ctx)->sda)) & 1u) != 0;
}
bool cciGetScl(void *ctx) {
    return (rd32(gCam.tlmm, qcom_tlmm_io_off(static_cast<CciBus *>(ctx)->scl)) & 1u) != 0;
}
void cciHalfBit(void *) { spinUs(5u); }
void cciMsleep(void *, uint32_t ms) { IOSleep(ms); }

bool cciTake(CciBus &b, uint8_t sda, uint8_t scl) {
    b.sda = sda;
    b.scl = scl;
    b.savedCfg[0] = rd32(gCam.tlmm, qcom_tlmm_ctl_off(sda));
    b.savedIo[0] = rd32(gCam.tlmm, qcom_tlmm_io_off(sda));
    b.savedCfg[1] = rd32(gCam.tlmm, qcom_tlmm_ctl_off(scl));
    b.savedIo[1] = rd32(gCam.tlmm, qcom_tlmm_io_off(scl));
    b.ops = {&b, cciSetSda, cciSetScl, cciGetSda, cciGetScl, cciHalfBit, cciMsleep};
    return qcom_cci_recover_idle(&b.ops);
}

void cciGiveBack(const CciBus &b) {
    wr32(gCam.tlmm, qcom_tlmm_io_off(b.sda), b.savedIo[0] & 2u);
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(b.sda), b.savedCfg[0]);
    wr32(gCam.tlmm, qcom_tlmm_io_off(b.scl), b.savedIo[1] & 2u);
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(b.scl), b.savedCfg[1]);
}

void gpioOut(uint8_t gpio, bool high) {
    wr32(gCam.tlmm, qcom_tlmm_io_off(gpio), high ? 2u : 0u);
    tlmmWriteCtl(gpio, QCOM_TLMM_PULL_NONE | QCOM_TLMM_DRIVE_2MA | QCOM_TLMM_OE);
    wr32(gCam.tlmm, qcom_tlmm_io_off(gpio), high ? 2u : 0u);
}

bool applyPowerSteps(const QcomCamSensorSpec &s, const QcomCamPowerStep *steps, uint32_t count, bool up) {
    for (uint32_t i = 0; i < count; ++i) {
        const auto &st = steps[i];
        bool ok = true;
        switch (st.seq_type) {
        case QCOM_CAM_PWR_MCLK:
            if (st.value) ok = mclkOn(static_cast<uint8_t>(s.sensor_index), s.mclk_index, s.gpio_mclk);
            else mclkOff(static_cast<uint8_t>(s.sensor_index), s.mclk_index, s.gpio_mclk);
            break;
        case QCOM_CAM_PWR_VDIG: {
            const unsigned rail = (s.sensor_index == 0u) ? QCOM_CAM_RAIL_LDOM1 : QCOM_CAM_RAIL_LDOM2;
            const uint32_t mv = (s.sensor_index == 0u) ? 1250u : 1056u;
            if (st.value) ok = vrmRailOn(rail, mv);
            else vrmRailOff(rail);
            break;
        }
        case QCOM_CAM_PWR_VIO:
            if (st.value) ok = vrmRailOn(QCOM_CAM_RAIL_LDOM5, 1800u);
            else vrmRailOff(QCOM_CAM_RAIL_LDOM5);
            break;
        case QCOM_CAM_PWR_VAF:
            if (s.sensor_index == 0u) {
                if (st.value) ok = vrmRailOn(QCOM_CAM_RAIL_LDOM6, 2800u);
                else vrmRailOff(QCOM_CAM_RAIL_LDOM6);
            }
            break;
        case QCOM_CAM_PWR_RESET:
            gpioOut(s.gpio_reset, st.value != 0u);
            break;
        case QCOM_CAM_PWR_CUSTOM1:
            if (st.value) {
                ok = vrmRailOn(QCOM_CAM_RAIL_BOBB1, 3700u);
                if (ok) gpioOut(s.gpio_vana, true);
            } else {
                gpioOut(s.gpio_vana, false);
                vrmRailOff(QCOM_CAM_RAIL_BOBB1);
            }
            break;
        default:
            break;
        }
        if (!ok && up) return false;
        if (st.delay_ms) IOSleep(st.delay_ms);
    }
    return true;
}

bool probeSensor(const QcomCamSensorSpec &s) {
    const QcomCamPinSave ps{
        rd32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_reset)),
        rd32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_reset)),
        rd32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_vana)),
        rd32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_vana)),
    };

    bool ok = applyPowerSteps(s, s.power_up, s.power_up_count, true);
    uint32_t chipId = 0, ack = 0;
    if (ok) {
        CciBus bus{};
        const bool idle = cciTake(bus, s.gpio_sda, s.gpio_scl);
        uint8_t idBuf[4]{};
        const unsigned nBytes = (s.id_data_bytes && s.id_data_bytes <= 4u) ? s.id_data_bytes : 2u;
        if (idle && qcom_cci_read_regs16(&bus.ops, s.slave_8bit, s.id_addr, idBuf, nBytes, &ack)) {
            for (unsigned i = 0; i < nBytes; ++i) chipId = (chipId << 8) | idBuf[i];
            kprintf("QCOM_CAM sensor%u (%s) id=%06x ack=%x\n", s.sensor_index, s.name, chipId, ack);
        } else {
            ok = false;
            kprintf("QCOM_CAM sensor%u (%s) probe fail idle=%u ack=%x\n",
                    s.sensor_index, s.name, idle ? 1u : 0u, ack);
        }
        if (idle && s.sensor_index == 0u && QCOM_MODEL_ACTUATOR0_SLAVE8 != 0u) {
            if (qcom_cci_probe_addr(&bus.ops, QCOM_MODEL_ACTUATOR0_SLAVE8)) {
                uint8_t rd2[2]{};
                const bool rdOk = qcom_cci_read_raw2(&bus.ops, QCOM_MODEL_ACTUATOR0_SLAVE8, rd2);
                IOLog("QCOM_CAM vcm_probe addr=0x%02x rd=%02x%02x ok=%u\n",
                      QCOM_MODEL_ACTUATOR0_SLAVE8, rd2[0], rd2[1], rdOk ? 1u : 0u);
            }
        }
        IOSleep(20);
        cciGiveBack(bus);
    }

    (void)applyPowerSteps(s, s.power_down, s.power_down_count, false);
    wr32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_reset), ps.rst_io & 2u);
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_reset), ps.rst_cfg);
    wr32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_vana), ps.vana_io & 2u);
    wr32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_vana), ps.vana_cfg);

    qcom_camera_stats[s.sensor_index == 0 ? 3 : 4] = chipId;
    qcom_camera_stats[s.sensor_index == 0 ? 5 : 6] = ack;
    const uint32_t mask = s.expected_id_mask ? s.expected_id_mask : 0xffffffffu;
    const bool idOk = (chipId & mask) == (s.expected_id & mask);
    return ok && idOk;
}

void csiphyRegs(uint8_t phyIdx, uint64_t &mmioBase, uint32_t &rcgOff, uint32_t &timerCbcr, uint32_t &phyCbcr) {
    mmioBase = (phyIdx < 6u && kSm8650SocDesc.csiphy_bases[phyIdx])
        ? kSm8650SocDesc.csiphy_bases[phyIdx]
        : QCOM_SM8650_CSIPHY3_BASE;
    if (phyIdx == 1u) {
        rcgOff = QCOM_SM8650_RCG_CSI1_PHY_TIMER;
        timerCbcr = QCOM_SM8650_CSI1_PHY_TIMER_CBCR;
        phyCbcr = QCOM_SM8650_CSIPHY1_CBCR;
    } else {
        rcgOff = QCOM_SM8650_RCG_CSI3_PHY_TIMER;
        timerCbcr = QCOM_SM8650_CSI3_PHY_TIMER_CBCR;
        phyCbcr = QCOM_SM8650_CSIPHY3_CBCR;
    }
}

void csiphyOff() {
    if (!gCam.csiphyOnFlag) {
        unmapWindow(gCam.csiphy);
        vrmRailOff(QCOM_CAM_RAIL_LDOI3);
        vrmRailOff(QCOM_CAM_RAIL_LDOI2);
        return;
    }
    uint64_t mmioBase = 0;
    uint32_t rcgOff = 0, timerCbcr = 0, phyCbcr = 0;
    csiphyRegs(gCam.activePhyIdx, mmioBase, rcgOff, timerCbcr, phyCbcr);
    (void)mmioBase;

    if (gCam.csiphy.va) {
        wr32(gCam.csiphy, 0x1014u, 0x00u);
        wr32(gCam.csiphy, 0x1000u, 0x01u);
        spinUs(10u);
        unmapWindow(gCam.csiphy);
    }
    if (!(gCam.csiphyCbcrSaved & 1u)) wr32(gCam.camcc, phyCbcr, gCam.csiphyCbcrSaved & ~1u);
    if (!(gCam.csiphyTimerSaved & 1u)) wr32(gCam.camcc, timerCbcr, gCam.csiphyTimerSaved & ~1u);
    (void)setCamRcg(rcgOff, 0u);
    vrmRailOff(QCOM_CAM_RAIL_LDOI3);
    vrmRailOff(QCOM_CAM_RAIL_LDOI2);
    gCam.csiphyOnFlag = false;
    gCam.activePhyIdx = 0;
}

bool csiphyOn(uint8_t phyIdx, uint8_t settleCnt, bool enableSkewCal) {
    if (phyIdx != 1u && phyIdx != 3u) return false;
    if (!vrmRailOn(QCOM_CAM_RAIL_LDOI2, 880u) || !vrmRailOn(QCOM_CAM_RAIL_LDOI3, 1200u)) {
        csiphyOff();
        return false;
    }
    uint64_t mmioBase = 0;
    uint32_t rcgOff = 0, timerCbcr = 0, phyCbcr = 0;
    csiphyRegs(phyIdx, mmioBase, rcgOff, timerCbcr, phyCbcr);

    gCam.activePhyIdx = phyIdx;
    if (!setCamRcg(rcgOff, 0x105u) ||
        !enableCbcr(timerCbcr, gCam.csiphyTimerSaved) ||
        !enableCbcr(phyCbcr, gCam.csiphyCbcrSaved)) {
        csiphyOff();
        return false;
    }
    gCam.csiphyOnFlag = true;
    if (!mapWindow(gCam.csiphy, mmioBase, QCOM_SM8650_CSIPHY_SIZE)) {
        csiphyOff();
        return false;
    }

    wr32(gCam.csiphy, 0x1000u, 0x01u);
    spinUs(10u);
    wr32(gCam.csiphy, 0x1014u, 0xd5u);
    for (unsigned i = 0; i < 4u; ++i) {
        wr32(gCam.csiphy, kCsiphyCommonRegs[i].reg_addr, kCsiphyCommonRegs[i].reg_data);
        if (kCsiphyCommonRegs[i].delay_us) spinUs(kCsiphyCommonRegs[i].delay_us + 5u);
    }
    for (uint32_t i = 0; i < gQcomCsiphy2PhV220Count; ++i) {
        const auto &r = gQcomCsiphy2PhV220[i];
        uint8_t val = r.reg_data;
        if (i >= 87u) {
            val = enableSkewCal ? r.reg_data : 0x00u;
        } else if (r.reg_addr == 0x0e08u || r.reg_addr == 0x0008u ||
                   r.reg_addr == 0x0408u || r.reg_addr == 0x0808u ||
                   r.reg_addr == 0x0c08u) {
            val = settleCnt;
        }
        wr32(gCam.csiphy, r.reg_addr, val);
        if (r.delay_us) spinUs(r.delay_us + 5u);
    }
    for (unsigned i = 0; i < 11u; ++i) {
        wr32(gCam.csiphy, kCsiphyIrqRegs[i].reg_addr, kCsiphyIrqRegs[i].reg_data);
        if (kCsiphyIrqRegs[i].delay_us) spinUs(kCsiphyIrqRegs[i].delay_us + 5u);
    }
    wr32(gCam.csiphy, 0x1000u, 0x02u);
    spinUs(10u);
    return true;
}

bool camssStartRdi0Dma(uint64_t dmaPa, uint32_t stride, uint32_t height, uint32_t frameBytes, uint32_t rxCfg0,
                       uint32_t frameIncrOverride = 0xffffffffu) {
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x014u, 1u);
    wr32(gCam.csidLite0, 0x080u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x00cu, 0x11u);
    wr32(gCam.csidLite0, 0x010u, 0x2u);
    const bool csidRstOk = waitMask(gCam.csidLite0, 0x07cu, 1u, 1u, 5000u);
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x014u, 1u);
    wr32(gCam.csidLite0, 0x080u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a0u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f0u, 0xffffffffu);

    wr32(gCam.csidLite0, 0x102cu, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1034u, 1u);
    wr32(gCam.csidLite0, 0x1024u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1220u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1224u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1230u, 1u);
    wr32(gCam.csidLite0, 0x1218u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x121cu, 0xffffffffu);

    wr32(gCam.csidLite0, 0x1394u, 0xfu);
    wr32(gCam.csidLite0, 0x1488u, 0xb00u);
    wr32(gCam.csidLite0, 0x1404u, static_cast<uint32_t>(dmaPa >> 8));
    wr32(gCam.csidLite0, 0x1470u, static_cast<uint32_t>(dmaPa & 0xffu));
    wr32(gCam.csidLite0, 0x1408u, frameIncrOverride == 0xffffffffu ? frameBytes : frameIncrOverride);
    wr32(gCam.csidLite0, 0x140cu, (height << 16) | (stride >> 4));
    wr32(gCam.csidLite0, 0x1410u, 0u);
    wr32(gCam.csidLite0, 0x1414u, stride);
    wr32(gCam.csidLite0, 0x1418u, 0u);
    wr32(gCam.csidLite0, 0x1460u, 1u);
    wr32(gCam.csidLite0, 0x1464u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1400u, 1u);
    wr32(gCam.csidLite0, 0x103cu, 0x4u);

    wr32(gCam.csidLite0, 0x200u, rxCfg0);
    wr32(gCam.csidLite0, 0x204u, 0x41u);
    wr32(gCam.csidLite0, 0x500u, (1u << 31) | (0x2bu << 16) | (0xfu << 12) | (1u << 6));
    wr32(gCam.csidLite0, 0x504u, 0x1u);
    wr32(gCam.csidLite0, 0x508u, 0x1u);
    wr32(gCam.csidLite0, 0x018u, 0x00100010u);
    return csidRstOk;
}

void camssStopRdi0Dma() {
    wr32(gCam.csidLite0, 0x508u, 0u);
    wr32(gCam.csidLite0, 0x504u, 0u);
    wr32(gCam.csidLite0, 0x500u, 0u);
    wr32(gCam.csidLite0, 0x1400u, 0u);
    wr32(gCam.csidLite0, 0x103cu, 0x4u);
    IOSleep(10);
    wr32(gCam.csidLite0, 0x00cu, 0x11u);
    wr32(gCam.csidLite0, 0x010u, 0x2u);
    (void)waitMask(gCam.csidLite0, 0x07cu, 1u, 1u, 5000u);
    wr32(gCam.csidLite0, 0x084u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0a4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x0f4u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x014u, 1u);
    wr32(gCam.csidLite0, 0x102cu, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1034u, 1u);
    wr32(gCam.csidLite0, 0x1220u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1224u, 0xffffffffu);
    wr32(gCam.csidLite0, 0x1230u, 1u);
}

struct CamStreamCtx {
    IOLock *lock = nullptr;
    IOBufferMemoryDescriptor *slotMem[kQcomCamRingSlots]{};
    uint64_t slotPa[kQcomCamRingSlots]{};
    uint8_t *slotVa[kQcomCamRingSlots]{};
    size_t slotBytes = 0;
    QcomCamRing ring{};

    bool workerReady = false;
    bool streaming = false;
    bool wantStart = false;
    bool wantStop = false;
    bool ucOpen = false;
    uint32_t wantSensor = 0;
    uint32_t wantMode = 1;
    uint32_t activeSensor = 0;
    uint32_t activeMode = 1;
    uint32_t frameBytes = 0;
    uint32_t stride = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t minVts = 0;
    uint32_t lineNs = 0;
    uint32_t bayer = 0;
    uint32_t gainUnity = 256u;
    uint32_t gainMax = 3968u;
    uint32_t curExp = 0;
    uint32_t curGain = 0;
    uint32_t curVts = 0;
    uint32_t nextExp = 0;
    uint32_t nextGain = 0;
    uint32_t nextVts = 0;
    uint64_t nextFromSeq = 0;
    uint32_t askExp = 0;
    uint32_t askGain = 0;
    uint32_t askVts = 0;
    bool askPending = false;
    bool askFocusPending = false;
    uint32_t askFocusPos = 0;
    uint32_t curFocusPos = 0;
    uint32_t errors = 0;
    uint64_t lastAcquireMs = 0;
    uint32_t waitToken = 0;
    uint32_t startToken = 0;
};

CamStreamCtx *gStream = nullptr;

struct FlashHw {
    bool ready = false;
    bool active = false;
    uint32_t mode = 0;
    uint64_t lastKeepaliveMs = 0;
    uint64_t lastStrobeMs = 0;
    int apid = -1;
    uint8_t ledMask = QCOM_MODEL_FLASH_LED_MASK;
    Window chnl{};
    IOLock *lock = nullptr;
};

FlashHw gFlash{};

bool spmiFlashWrite8(uint8_t reg, uint8_t val) {
    if (!gFlash.ready || !gFlash.chnl.va) return false;
    wr32(gFlash.chnl, 0x10u, val);
    wr32(gFlash.chnl, 0x00u, (0u << 27) | (static_cast<uint32_t>(reg) << 4));
    for (unsigned n = 0; n < 10000u; ++n) {
        const uint32_t st = rd32(gFlash.chnl, 0x08u);
        if (st & 1u) return (st & 0xeu) == 0u;
    }
    return false;
}

bool flashForceOffLocked() {
    if (!gFlash.ready) return false;
    const bool ok = spmiFlashWrite8(0x4eu, 0x00u) && spmiFlashWrite8(0x46u, 0x00u);
    gFlash.active = false;
    gFlash.mode = 0u;
    return ok;
}

void flashForceOff() {
    if (!gFlash.ready || !gFlash.lock) return;
    IOLockLock(gFlash.lock);
    const bool wasActive = gFlash.active;
    const bool ok = flashForceOffLocked();
    IOLockUnlock(gFlash.lock);
    if (wasActive) {
        IOLog("QCOM_CAM flash off ok=%u\n", ok ? 1u : 0u);
    }
}

void flashWatchdogCheck(bool ucOpen, uint64_t now) {
    if (!gFlash.ready || !gFlash.lock) return;
    bool tripped = false;
    bool ok = false;
    IOLockLock(gFlash.lock);
    if (gFlash.active && gFlash.mode == 1u &&
        (!ucOpen || (now >= gFlash.lastKeepaliveMs && (now - gFlash.lastKeepaliveMs) > 30000ULL))) {
        ok = flashForceOffLocked();
        tripped = true;
    }
    IOLockUnlock(gFlash.lock);
    if (tripped) {
        IOLog("QCOM_CAM flash_watchdog_off ok=%u\n", ok ? 1u : 0u);
    }
}

bool writeVcmPosition(const CciBus &bus, uint8_t slave8, uint16_t pos) {
    const uint16_t maxPos = QCOM_MODEL_ACTUATOR0_MAX_POS ? QCOM_MODEL_ACTUATOR0_MAX_POS : 1023u;
    if (pos > maxPos) pos = maxPos;
    const uint8_t b0 = static_cast<uint8_t>((pos >> 4) & 0x3fu);
    const uint8_t b1 = static_cast<uint8_t>(((pos & 0x0fu) << 4) | 0x0du);
    return qcom_cci_write_raw2(&bus.ops, slave8, b0, b1);
}

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

bool writeSensorExposure(const CciBus &bus, const QcomCamSensorSpec &s, const QcomCamMode &m,
                         uint32_t &expLines, uint32_t &gain, uint32_t &vts) {
    const uint32_t minVts = m.frame_length_lines ? m.frame_length_lines : (m.height + 64u);
    const uint32_t gUnity = s.gain_unity ? s.gain_unity : 0x100u;
    const uint32_t gMax = s.gain_max ? s.gain_max : 0x0f80u;
    qcom_cam_clamp_exposure(minVts, vts, gUnity, gMax, &expLines, &gain, &vts);

    bool ok = qcom_cci_write_table(&bus.ops, s.slave_8bit, s.grp_on_regs, s.grp_on_count, nullptr);
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_vts_hi, static_cast<uint8_t>((vts >> 8) & 0xffu));
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_vts_lo, static_cast<uint8_t>(vts & 0xffu));
    if (s.exp_20bit) {
        ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_exp_hi, static_cast<uint8_t>((expLines >> 16) & 0xfu));
    }
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_exp_mid, static_cast<uint8_t>((expLines >> 8) & 0xffu));
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_exp_lo, static_cast<uint8_t>(expLines & 0xffu));
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_gain_hi, static_cast<uint8_t>((gain >> 8) & 0x1fu));
    ok = ok && qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_gain_lo, static_cast<uint8_t>(gain & 0xffu));
    ok = ok && qcom_cci_write_table(&bus.ops, s.slave_8bit, s.grp_off_regs, s.grp_off_count, nullptr);
    return ok;
}

void runContinuousSession(CamStreamCtx &ctx, uint32_t sensorIdx, uint32_t modeIdx) {
    const QcomCamSensorSpec *specPtr = qcom_cam_sensor_by_index(sensorIdx);
    if (!specPtr || modeIdx >= specPtr->mode_count) {
        IOLockLock(ctx.lock);
        ++ctx.errors;
        ctx.wantStart = false;
        IOLockWakeup(ctx.lock, &ctx.startToken, false);
        IOLockUnlock(ctx.lock);
        return;
    }
    const auto &s = *specPtr;
    const auto &m = s.modes[modeIdx];
    const uint8_t settle = static_cast<uint8_t>(m.settle);
    const uint32_t stride = qcom_cam_stride_raw10(m.width);
    const uint32_t frameBytes = qcom_cam_frame_bytes_raw10(m.width, m.height);
    if (frameBytes > ctx.slotBytes) {
        IOLockLock(ctx.lock);
        ++ctx.errors;
        ctx.wantStart = false;
        IOLockWakeup(ctx.lock, &ctx.startToken, false);
        IOLockUnlock(ctx.lock);
        return;
    }
    const uint32_t lineNs = qcom_cam_mode_line_ns(&m);

    bool subsysUp = false, mappedWindows = false, sensorPowered = false;
    bool cciActive = false, cciStreaming = false, camssStarted = false;
    uint32_t initExp = (sensorIdx == 0u) ? 800u : 512u;
    uint32_t initGain = 0x0400u;
    uint32_t initVts = m.frame_length_lines;
    CciBus bus{};
    QcomCamPinSave ps{};

    subsysUp = camSubsysOn();
    if (!subsysUp) goto cleanup;

    if (!mapWindow(gCam.cpas, kSm8650SocDesc.cpas_base, kSm8650SocDesc.cpas_size) ||
        !mapWindow(gCam.csidLite0, kSm8650SocDesc.csid_lite0_base, kSm8650SocDesc.csid_lite0_size) ||
        !mapWindow(gCam.smmu, kSm8650SocDesc.apps_smmu_base, kSm8650SocDesc.apps_smmu_size)) {
        goto cleanup;
    }
    mappedWindows = true;

    ps = QcomCamPinSave{
        rd32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_reset)),
        rd32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_reset)),
        rd32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_vana)),
        rd32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_vana)),
    };

    sensorPowered = applyPowerSteps(s, s.power_up, s.power_up_count, true);
    if (!sensorPowered) goto cleanup;

    cciActive = cciTake(bus, s.gpio_sda, s.gpio_scl);
    if (!cciActive) goto cleanup;

    if (!qcom_cci_write_table(&bus.ops, s.slave_8bit, s.init_regs, s.init_count, nullptr) ||
        !qcom_cci_write_table(&bus.ops, s.slave_8bit, m.regs, m.reg_count, nullptr)) {
        goto cleanup;
    }
    if (m.frame_length_lines > 0u) {
        if (!qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_vts_hi,
                                  static_cast<uint8_t>((m.frame_length_lines >> 8) & 0xffu)) ||
            !qcom_cci_write_reg16(&bus.ops, s.slave_8bit, s.reg_vts_lo,
                                  static_cast<uint8_t>(m.frame_length_lines & 0xffu))) {
            goto cleanup;
        }
    }

    if (!camSmmuAttach(ctx.slotPa[0], ctx.slotBytes) || !camssClocksOn() || !cpasQchannelHandshake(true))
        goto cleanup;

    if (!csiphyOn(s.csiphy_index, settle, false))
        goto cleanup;

    {
        const uint32_t rxCfg0 = ((static_cast<uint32_t>(s.csiphy_index) + 1u) << 20) | (0x3210u << 4) | 3u;
        (void)camssStartRdi0Dma(ctx.slotPa[0], stride, m.height, frameBytes, rxCfg0, 0u);
        camssStarted = true;
    }

    (void)writeSensorExposure(bus, s, m, initExp, initGain, initVts);

    IOLockLock(ctx.lock);
    qcom_cam_ring_reset(&ctx.ring);
    ctx.activeSensor = sensorIdx;
    ctx.activeMode = modeIdx;
    ctx.width = m.width;
    ctx.height = m.height;
    ctx.stride = stride;
    ctx.frameBytes = frameBytes;
    ctx.minVts = m.frame_length_lines;
    ctx.lineNs = lineNs;
    ctx.bayer = m.cfa;
    ctx.gainUnity = s.gain_unity ? s.gain_unity : 256u;
    ctx.gainMax = s.gain_max ? s.gain_max : 3968u;
    ctx.curExp = ctx.nextExp = initExp;
    ctx.curGain = ctx.nextGain = initGain;
    ctx.curVts = ctx.nextVts = initVts;
    ctx.nextFromSeq = 0;
    ctx.askPending = false;
    ctx.askFocusPending = false;
    ctx.curFocusPos = 0;
    ctx.lastAcquireMs = nowMs();
    ctx.streaming = true;
    ctx.wantStart = false;
    ctx.wantStop = false;
    IOLockWakeup(ctx.lock, &ctx.startToken, false);
    IOLockUnlock(ctx.lock);

    if (!qcom_cci_write_table(&bus.ops, s.slave_8bit, s.stream_on_regs, s.stream_on_count, nullptr)) {
        goto cleanup;
    }
    cciStreaming = true;
    IOLog("QCOM_CAM stream start sensor=%u (%s) mode=%u %ux%u stride=%u minVts=%u lineNs=%u\n",
          sensorIdx, s.name, modeIdx, m.width, m.height, stride, m.frame_length_lines, lineNs);

    {
        uint64_t lastFrameMs = nowMs();
        uint64_t lastDoneSeen = 0;
        uint64_t lastSofMach = 0;
        uint64_t sofDeltaNs = 0;

        while (true) {
            IOSleep(2);
            const uint64_t now = nowMs();
            const uint32_t rdiIrq = rd32(gCam.csidLite0, QCOM_SM8650_CSID_RDI0_IRQ_STATUS);
            const uint32_t handled = rdiIrq & ((1u << 3) | (1u << 4));
            if (handled) {
                wr32(gCam.csidLite0, 0x0f4u, handled);
                wr32(gCam.csidLite0, 0x014u, 1u);
            }

            const bool eof = (rdiIrq & (1u << 3)) != 0u;
            const bool sof = (rdiIrq & (1u << 4)) != 0u;
            const uint64_t irqMach = (eof || sof) ? mach_absolute_time() : 0ULL;
            bool doAe = false;
            uint32_t aeExp = 0, aeGain = 0, aeVts = 0;
            bool doFocus = false;
            uint32_t focusPos = 0;
            bool shouldStop = false;

            IOLockLock(ctx.lock);
            if (eof && ctx.ring.writingSlot >= 0) {
                lastFrameMs = now;
                if (lastSofMach != 0ULL && irqMach >= lastSofMach) {
                    absolutetime_to_nanoseconds(irqMach - lastSofMach, &sofDeltaNs);
                } else {
                    sofDeltaNs = 0ULL;
                }
                if (ctx.nextFromSeq && (ctx.ring.framesDone + 1u) >= ctx.nextFromSeq) {
                    ctx.curExp = ctx.nextExp;
                    ctx.curGain = ctx.nextGain;
                    ctx.curVts = ctx.nextVts;
                    ctx.nextFromSeq = 0;
                }
                qcom_cam_ring_on_eof(&ctx.ring, irqMach, ctx.curExp, ctx.curGain, ctx.curVts);
                lastDoneSeen = ctx.ring.framesDone;
                IOLockWakeup(ctx.lock, &ctx.waitToken, false);
                if (ctx.askPending) {
                    doAe = true;
                    aeExp = ctx.askExp;
                    aeGain = ctx.askGain;
                    aeVts = ctx.askVts;
                    ctx.askPending = false;
                }
                if (ctx.askFocusPending) {
                    doFocus = true;
                    focusPos = ctx.askFocusPos;
                    ctx.askFocusPending = false;
                }
            }
            if (sof) {
                lastSofMach = irqMach;
                const int32_t pick = qcom_cam_ring_on_sof(&ctx.ring, irqMach);
                if (pick >= 0) {
                    const uint64_t pa = ctx.slotPa[pick];
                    wr32(gCam.csidLite0, QCOM_SM8650_VFE_LITE_WM0_ADDR, static_cast<uint32_t>(pa >> 8));
                    wr32(gCam.csidLite0, 0x1470u, static_cast<uint32_t>(pa & 0xffu));
                    wr32(gCam.csidLite0, 0x103cu, 0x4u);
                    wr32(gCam.csidLite0, 0x018u, 0x00100010u);
                }
            }
            bool ucOpenSnap = false;
            if (ctx.wantStop || (ctx.wantStart && (ctx.wantSensor != sensorIdx || ctx.wantMode != modeIdx)) ||
                (now - ctx.lastAcquireMs > 5000ULL) || (now - lastFrameMs > 2500ULL)) {
                shouldStop = true;
            }
            ucOpenSnap = ctx.ucOpen;
            IOLockUnlock(ctx.lock);

            if (gFlash.active) {
                if (ucOpenSnap && gFlash.mode == 1u && gFlash.lock) {
                    IOLockLock(gFlash.lock);
                    if (gFlash.active && gFlash.mode == 1u) gFlash.lastKeepaliveMs = now;
                    IOLockUnlock(gFlash.lock);
                }
                flashWatchdogCheck(ucOpenSnap, now);
            }

            if (eof && (lastDoneSeen == 1u || lastDoneSeen == 30u || lastDoneSeen == 60u)) {
                IOLog("QCOM_CAM_P0_TIMING sensor=%u f=%llu sof_to_eof_us=%llu\n",
                      sensorIdx, lastDoneSeen, sofDeltaNs / 1000ULL);
            }

            if (shouldStop) {
                if (now - lastFrameMs > 2500ULL) {
                    IOLog("QCOM_CAM stream timeout sensor=%u rdi=%08x rx=%08x err=%08x\n",
                          sensorIdx, rdiIrq, rd32(gCam.csidLite0, 0x09cu), rd32(gCam.csidLite0, 0x580u));
                }
                break;
            }

            if (doAe && writeSensorExposure(bus, s, m, aeExp, aeGain, aeVts)) {
                IOLockLock(ctx.lock);
                ctx.nextExp = aeExp;
                ctx.nextGain = aeGain;
                ctx.nextVts = aeVts;
                ctx.nextFromSeq = lastDoneSeen + 2u;
                IOLockUnlock(ctx.lock);
            }
            if (sensorIdx == 0u && doFocus && QCOM_MODEL_ACTUATOR0_SLAVE8 != 0u) {
                if (writeVcmPosition(bus, QCOM_MODEL_ACTUATOR0_SLAVE8, static_cast<uint16_t>(focusPos))) {
                    ctx.curFocusPos = focusPos;
                }
            }

            if (eof && (lastDoneSeen % 60u) == 0u) {
                const uint32_t gfsr = rd32(gCam.smmu, 0x48u);
                if (gfsr != 0u) {
                    IOLog("QCOM_CAM stream smmu gfsr=%08x\n", gfsr);
                    break;
                }
            }
        }
    }

cleanup:
    IOLockLock(ctx.lock);
    const bool wasStreaming = ctx.streaming;
    if (!wasStreaming) ++ctx.errors;
    ctx.streaming = false;
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        if (ctx.ring.state[i] != QCOM_CAM_SLOT_READING) ctx.ring.state[i] = QCOM_CAM_SLOT_FREE;
    }
    IOLockWakeup(ctx.lock, &ctx.waitToken, false);
    IOLockWakeup(ctx.lock, &ctx.startToken, false);
    IOLockUnlock(ctx.lock);

    if (sensorIdx == 0u && gFlash.active) {
        flashForceOff();
    }
    if (cciActive) {
        if (sensorIdx == 0u && ctx.curFocusPos != 0u && QCOM_MODEL_ACTUATOR0_SLAVE8 != 0u) {
            (void)writeVcmPosition(bus, QCOM_MODEL_ACTUATOR0_SLAVE8, 0u);
            ctx.curFocusPos = 0u;
        }
        if (cciStreaming) {
            (void)qcom_cci_write_table(&bus.ops, s.slave_8bit, s.stream_off_regs, s.stream_off_count, nullptr);
            IOSleep(35);
        }
        cciGiveBack(bus);
    }
    if (mappedWindows) {
        (void)applyPowerSteps(s, s.power_down, s.power_down_count, false);
        wr32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_reset), ps.rst_io & 2u);
        wr32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_reset), ps.rst_cfg);
        wr32(gCam.tlmm, qcom_tlmm_io_off(s.gpio_vana), ps.vana_io & 2u);
        wr32(gCam.tlmm, qcom_tlmm_ctl_off(s.gpio_vana), ps.vana_cfg);
        csiphyOff();
        if (camssStarted) camssStopRdi0Dma();
        if (gCam.cpasQchUp) (void)cpasQchannelHandshake(false);
        camssClocksOff();
        camSmmuDetach();
        unmapWindow(gCam.smmu);
        unmapWindow(gCam.csidLite0);
        unmapWindow(gCam.cpas);
    }
    if (subsysUp) camSubsysOff();
    IOLog("QCOM_CAM stream stop sensor=%u done=%llu given=%llu\n",
          sensorIdx, ctx.ring.framesDone, ctx.ring.framesGiven);
}

bool allocateRingSlots(CamStreamCtx &ctx, size_t slotBytes) {
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        ctx.slotMem[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            slotBytes,
            0x0000000ffffff000ULL);
        if (!ctx.slotMem[i]) goto fail;
        ctx.slotMem[i]->prepare();
        IOByteCount segLen = 0;
        ctx.slotPa[i] = ctx.slotMem[i]->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        ctx.slotVa[i] = static_cast<uint8_t *>(ctx.slotMem[i]->getBytesNoCopy());
        if (!ctx.slotPa[i] || segLen < slotBytes || !ctx.slotVa[i]) goto fail;
        memset(ctx.slotVa[i], 0x00, slotBytes);
        dcacheCleanInv(reinterpret_cast<uintptr_t>(ctx.slotVa[i]), slotBytes);
    }
    ctx.slotBytes = slotBytes;
    return true;

fail:
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        if (ctx.slotMem[i]) {
            ctx.slotMem[i]->complete();
            ctx.slotMem[i]->release();
            ctx.slotMem[i] = nullptr;
        }
        ctx.slotPa[i] = 0;
        ctx.slotVa[i] = nullptr;
    }
    ctx.slotBytes = 0;
    return false;
}

void runCameraService(CamHw &hw) {
    (void)hw;
    CamStreamCtx ctx{};
    ctx.lock = IOLockAlloc();
    if (!ctx.lock) return;

    if (!allocateRingSlots(ctx, kQcomCamSlotBytesMax) &&
        !allocateRingSlots(ctx, kQcomCamSlotBytesFallback)) {
        IOLog("QCOM_CAM ring alloc failed\n");
        IOLockFree(ctx.lock);
        return;
    }

    ctx.workerReady = true;
    gStream = &ctx;
    {
        void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!modHandle) {
            IOLog("QCOM_CAM preModLoad failed\n");
            goto fail_free;
        }
        qcom_camera_service_static_init();
        if (OSMetaClass::postModLoad(modHandle)) {
            IOLog("QCOM_CAM postModLoad failed\n");
            goto fail_free;
        }
    }
    qcom_camera_service_start();
    qcom_camera_stats[0] = 100u;
    IOLog("QCOM_CAM service ready slotBytes=%lu rear=%06x front=%04x\n",
          static_cast<unsigned long>(ctx.slotBytes), qcom_camera_stats[3], qcom_camera_stats[4]);

    while (true) {
        bool ucOpenSnap = false;
        IOLockLock(ctx.lock);
        while (!ctx.wantStart) {
            if (gFlash.active) {
                uint64_t deadline = 0;
                clock_interval_to_deadline(1000u, kMillisecondScale, &deadline);
                (void)IOLockSleepDeadline(ctx.lock, &ctx.startToken, deadline, THREAD_UNINT);
                ucOpenSnap = ctx.ucOpen;
                IOLockUnlock(ctx.lock);
                flashWatchdogCheck(ucOpenSnap, nowMs());
                IOLockLock(ctx.lock);
            } else {
                IOLockSleep(ctx.lock, &ctx.startToken, THREAD_UNINT);
            }
        }
        const uint32_t sensorIdx = ctx.wantSensor;
        const uint32_t modeIdx = ctx.wantMode;
        IOLockUnlock(ctx.lock);
        runContinuousSession(ctx, sensorIdx, modeIdx);
    }

fail_free:
    gStream = nullptr;
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        if (ctx.slotMem[i]) {
            ctx.slotMem[i]->complete();
            ctx.slotMem[i]->release();
            ctx.slotMem[i] = nullptr;
        }
    }
    IOLockFree(ctx.lock);
}

}  // namespace

extern "C" void qcom_cam_uc_open(void) {
    if (!gStream) return;
    IOLockLock(gStream->lock);
    gStream->ucOpen = true;
    IOLockUnlock(gStream->lock);
}

extern "C" void qcom_cam_uc_close(void) {
    if (gStream) {
        IOLockLock(gStream->lock);
        gStream->ucOpen = false;
        gStream->wantStart = false;
        gStream->wantStop = true;
        IOLockWakeup(gStream->lock, &gStream->startToken, false);
        IOLockWakeup(gStream->lock, &gStream->waitToken, false);
        IOLockUnlock(gStream->lock);
    }
    flashForceOff();
}

extern "C" IOBufferMemoryDescriptor *qcom_cam_uc_memory(uint32_t type) {
    if (!gStream || type >= kQcomCamRingSlots || !gStream->slotMem[type]) return nullptr;
    gStream->slotMem[type]->retain();
    return gStream->slotMem[type];
}

extern "C" int qcom_cam_uc_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[10]) {
    const QcomCamSensorSpec *spec = qcom_cam_sensor_by_index(sensorIdx);
    if (!gStream || !spec || modeIdx >= spec->mode_count) return QCOM_CAM_ERR_INVALID;
    IOLockLock(gStream->lock);
    const uint32_t prevErr = gStream->errors;
    gStream->wantSensor = sensorIdx;
    gStream->wantMode = modeIdx;
    gStream->wantStart = true;
    gStream->wantStop = gStream->streaming && (gStream->activeSensor != sensorIdx || gStream->activeMode != modeIdx);
    gStream->lastAcquireMs = nowMs();
    IOLockWakeup(gStream->lock, &gStream->startToken, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(5000u, kMillisecondScale, &deadline);
    while (!(gStream->streaming && gStream->activeSensor == sensorIdx &&
             gStream->activeMode == modeIdx && !gStream->wantStart)) {
        if (gStream->errors != prevErr) break;
        if (IOLockSleepDeadline(gStream->lock, &gStream->startToken, deadline, THREAD_INTERRUPTIBLE) != THREAD_AWAKENED)
            break;
    }
    const bool ok = gStream->streaming && gStream->activeSensor == sensorIdx &&
                    gStream->activeMode == modeIdx && !gStream->wantStart;
    if (ok) {
        out[0] = gStream->width;
        out[1] = gStream->height;
        out[2] = gStream->stride;
        out[3] = gStream->bayer;
        out[4] = gStream->minVts;
        out[5] = gStream->lineNs;
        out[6] = gStream->gainUnity;
        out[7] = gStream->gainMax;
        out[8] = gStream->slotBytes;
        out[9] = gStream->ring.generation;
    }
    IOLockUnlock(gStream->lock);
    return ok ? QCOM_CAM_OK : QCOM_CAM_ERR_IO;
}

extern "C" int qcom_cam_uc_stop(void) {
    if (!gStream) return QCOM_CAM_ERR_NOT_READY;
    IOLockLock(gStream->lock);
    gStream->wantStart = false;
    gStream->wantStop = true;
    IOLockWakeup(gStream->lock, &gStream->startToken, false);
    IOLockWakeup(gStream->lock, &gStream->waitToken, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(3000u, kMillisecondScale, &deadline);
    while (gStream->streaming) {
        if (IOLockSleepDeadline(gStream->lock, &gStream->startToken, deadline, THREAD_INTERRUPTIBLE) != THREAD_AWAKENED)
            break;
    }
    IOLockUnlock(gStream->lock);
    return QCOM_CAM_OK;
}

extern "C" int qcom_cam_uc_acquire_ex(uint32_t timeoutMs, uint32_t flags, uint64_t out[8]) {
    if (!gStream) return QCOM_CAM_ERR_NOT_READY;
    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs ? timeoutMs : 1u, kMillisecondScale, &deadline);
    IOLockLock(gStream->lock);
    gStream->lastAcquireMs = nowMs();
    int32_t best = -1;
    while (true) {
        if (!gStream->streaming) {
            IOLockUnlock(gStream->lock);
            return -1;
        }
        best = qcom_cam_ring_acquire_latest(&gStream->ring);
        if (best >= 0) break;
        const int r = IOLockSleepDeadline(gStream->lock, &gStream->waitToken, deadline, THREAD_INTERRUPTIBLE);
        if (r != THREAD_AWAKENED) {
            IOLockUnlock(gStream->lock);
            return 1;
        }
    }
    gStream->lastAcquireMs = nowMs();
    out[0] = static_cast<uint64_t>(best);
    out[1] = gStream->ring.seq[best];
    out[2] = gStream->ring.ts[best];
    out[3] = gStream->ring.exp[best];
    out[4] = gStream->ring.gain[best];
    out[5] = gStream->ring.vts[best];
    out[6] = gStream->activeSensor;
    out[7] = gStream->frameBytes;
    uint8_t *const va = gStream->slotVa[best];
    const size_t bytes = gStream->frameBytes;
    IOLockUnlock(gStream->lock);

    if ((flags & kQcomCamAcqFlagGpuOnly) == 0u) {
        dcacheCleanInv(reinterpret_cast<uintptr_t>(va), bytes);
    }
    return 0;
}

extern "C" int qcom_cam_uc_acquire(uint32_t timeoutMs, uint64_t out[8]) {
    return qcom_cam_uc_acquire_ex(timeoutMs, 0u, out);
}

extern "C" int qcom_cam_uc_pin_slot(uint32_t slotIdx, uint32_t generation) {
    if (!gStream || slotIdx >= kQcomCamRingSlots) return QCOM_CAM_ERR_INVALID;
    IOLockLock(gStream->lock);
    const bool ok = qcom_cam_ring_pin_slot_gen(&gStream->ring, slotIdx, generation);
    gStream->lastAcquireMs = nowMs();
    IOLockUnlock(gStream->lock);
    return ok ? QCOM_CAM_OK : QCOM_CAM_ERR_INVALID;
}

extern "C" int qcom_cam_uc_set_focus(uint32_t sensorIdx, uint32_t position) {
    if (!gStream || sensorIdx != 0u || QCOM_MODEL_ACTUATOR0_SLAVE8 == 0u) return QCOM_CAM_ERR_NOT_READY;
    const uint32_t maxPos = QCOM_MODEL_ACTUATOR0_MAX_POS ? QCOM_MODEL_ACTUATOR0_MAX_POS : 1023u;
    if (position > maxPos) position = maxPos;
    IOLockLock(gStream->lock);
    gStream->askFocusPos = position;
    gStream->askFocusPending = true;
    IOLockUnlock(gStream->lock);
    return QCOM_CAM_OK;
}

extern "C" int qcom_cam_uc_set_flash(uint32_t sensorIdx, uint32_t mode, uint32_t currentMa, uint32_t durationMs) {
    if (sensorIdx != 0u || !gFlash.ready || !gFlash.lock) return QCOM_CAM_ERR_NOT_READY;
    if (mode != 0u) {
        if (!gStream) return QCOM_CAM_ERR_NOT_READY;
        IOLockLock(gStream->lock);
        const bool clientOpen = gStream->ucOpen;
        IOLockUnlock(gStream->lock);
        if (!clientOpen) return QCOM_CAM_ERR_NOT_READY;
    }
    const uint64_t now = nowMs();
    IOLockLock(gFlash.lock);
    bool ok = true;
    if (mode == 0u) {
        ok = flashForceOffLocked();
        IOLog("QCOM_CAM flash off ok=%u\n", ok ? 1u : 0u);
    } else if (mode == 1u) {
        const uint32_t maxTorch = QCOM_MODEL_FLASH_MAX_TORCH_MA ? QCOM_MODEL_FLASH_MAX_TORCH_MA : 200u;
        uint32_t ma = currentMa;
        if (ma < 10u) ma = 10u;
        if (ma > maxTorch) ma = maxTorch;
        const uint32_t perCh = ma / 2u;
        const uint8_t itarg = static_cast<uint8_t>((perCh >= 5u ? (perCh / 5u - 1u) : 0u) & 0x7fu);
        ok = spmiFlashWrite8(0x4eu, 0x00u) &&
             spmiFlashWrite8(0x3eu, 0x00u) &&
             spmiFlashWrite8(0x3fu, 0x00u) &&
             spmiFlashWrite8(0x49u, 0x03u) &&
             spmiFlashWrite8(0x42u, itarg) &&
             spmiFlashWrite8(0x43u, itarg) &&
             spmiFlashWrite8(0x4au, 0x01u) &&
             spmiFlashWrite8(0x4bu, 0x01u) &&
             spmiFlashWrite8(0x46u, 0x80u) &&
             spmiFlashWrite8(0x4eu, gFlash.ledMask);
        gFlash.active = ok;
        gFlash.mode = ok ? 1u : 0u;
        if (ok) gFlash.lastKeepaliveMs = now;
        IOLog("QCOM_CAM flash torch ma=%u itarg=%u ok=%u\n", ma, itarg, ok ? 1u : 0u);
    } else if (mode == 2u) {
        if (gFlash.lastStrobeMs != 0ULL && now >= gFlash.lastStrobeMs && (now - gFlash.lastStrobeMs) < 500ULL) {
            IOLockUnlock(gFlash.lock);
            return QCOM_CAM_ERR_IO;
        }
        const uint32_t maxFlash = QCOM_MODEL_FLASH_MAX_FLASH_MA ? QCOM_MODEL_FLASH_MAX_FLASH_MA : 500u;
        uint32_t ma = currentMa;
        if (ma < 25u) ma = 25u;
        if (ma > maxFlash) ma = maxFlash;
        uint32_t ms = durationMs;
        if (ms < 50u) ms = 50u;
        if (ms > 500u) ms = 500u;
        const uint32_t perChUa = (ma * 1000u) / 2u;
        const uint8_t itarg = static_cast<uint8_t>((perChUa > 12500u ? (perChUa / 12500u - 1u) : 0u) & 0x7fu);
        const uint8_t timer = static_cast<uint8_t>(0x80u | ((ms / 10u) & 0x7fu));
        ok = spmiFlashWrite8(0x4eu, 0x00u) &&
             spmiFlashWrite8(0x3eu, timer) &&
             spmiFlashWrite8(0x3fu, timer) &&
             spmiFlashWrite8(0x49u, 0x00u) &&
             spmiFlashWrite8(0x42u, itarg) &&
             spmiFlashWrite8(0x43u, itarg) &&
             spmiFlashWrite8(0x4au, 0x01u) &&
             spmiFlashWrite8(0x4bu, 0x01u) &&
             spmiFlashWrite8(0x46u, 0x80u) &&
             spmiFlashWrite8(0x4eu, gFlash.ledMask);
        gFlash.active = ok;
        gFlash.mode = ok ? 2u : 0u;
        if (ok) {
            gFlash.lastStrobeMs = now;
            gFlash.lastKeepaliveMs = now;
        }
        IOLog("QCOM_CAM flash strobe ma=%u ms=%u ok=%u\n", ma, ms, ok ? 1u : 0u);
    } else {
        ok = false;
    }
    IOLockUnlock(gFlash.lock);
    return ok ? QCOM_CAM_OK : QCOM_CAM_ERR_IO;
}

extern "C" int qcom_cam_uc_release(uint32_t slotIdx, uint32_t generation) {
    if (!gStream || slotIdx >= kQcomCamRingSlots) return QCOM_CAM_ERR_INVALID;
    IOLockLock(gStream->lock);
    const bool ok = qcom_cam_ring_release_gen(&gStream->ring, slotIdx, generation);
    gStream->lastAcquireMs = nowMs();
    IOLockUnlock(gStream->lock);
    return ok ? QCOM_CAM_OK : QCOM_CAM_ERR_INVALID;
}

extern "C" int qcom_cam_uc_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines) {
    if (!gStream) return QCOM_CAM_ERR_NOT_READY;
    IOLockLock(gStream->lock);
    gStream->askExp = expLines;
    gStream->askGain = gain;
    gStream->askVts = frameLines;
    gStream->askPending = true;
    IOLockUnlock(gStream->lock);
    return QCOM_CAM_OK;
}

extern "C" void qcom_cam_uc_get_status(uint64_t out[8]) {
    if (!gStream) {
        for (unsigned i = 0; i < 8u; ++i) out[i] = 0u;
        return;
    }
    IOLockLock(gStream->lock);
    out[0] = qcom_cam_sensor_count();
    out[1] = gStream->activeSensor;
    out[2] = gStream->streaming ? 1u : 0u;
    out[3] = gStream->ring.framesDone;
    out[4] = gStream->ring.framesGiven;
    out[5] = gStream->errors;
    out[6] = gStream->activeMode;
    out[7] = gStream->slotBytes;
    IOLockUnlock(gStream->lock);
}

extern "C" void qcom_cam_uc_log(const char *msg) {
    if (!msg) return;
    IOLog("QCOM_CAM_U: %s\n", msg);
    kprintf("QCOM_CAM_U: %s\n", msg);
}

static void probeFlashSpmi(void) {
    Window core{}, cnfg{}, obs{};
    if (!mapWindow(core, 0x0c400000ULL, 0x3000ULL) || !mapWindow(cnfg, 0x0c42d000ULL, 0x4000ULL)) {
        unmapWindow(cnfg);
        unmapWindow(core);
        return;
    }
    const uint32_t ver = rd32(core, 0x00u);
    const uint32_t apids = rd32(core, 0x04u) & 0x7ffu;
    if (ver < 0x70000000u || ver >= 0x80000000u || apids == 0u || apids > 1024u) {
        IOLog("QCOM_CAM flash_spmi bad_arb ver=%08x apids=%u\n", ver, apids);
        unmapWindow(cnfg);
        unmapWindow(core);
        return;
    }
    const uint64_t obsSize = ((static_cast<uint64_t>(apids) * 0x20u) + 0xfffULL) & ~0xfffULL;
    if (!mapWindow(obs, 0x0c440000ULL, obsSize)) {
        unmapWindow(cnfg);
        unmapWindow(core);
        return;
    }
    int foundApid = -1, foundOwner = -1;
    for (uint32_t i = 0; i < apids; ++i) {
        const uint32_t map = rd32(core, 0x2000u + 4u * i);
        if (!map || ((map >> 8) & 0xfffu) != 0x1eeu) continue;
        const int owner = static_cast<int>(rd32(cnfg, 4u * i) & 7u);
        if (foundApid < 0 || owner == 0) {
            foundApid = static_cast<int>(i);
            foundOwner = owner;
        }
    }
    auto spmiRead8 = [&](int apid, uint8_t reg, uint8_t &val) -> bool {
        const uint32_t ch = 0x20u * static_cast<uint32_t>(apid);
        wr32(obs, ch + 0x00u, (1u << 27) | (static_cast<uint32_t>(reg) << 4));
        for (unsigned n = 0; n < 10000u; ++n) {
            const uint32_t st = rd32(obs, ch + 0x08u);
            if (st & 1u) {
                if (st & 0xeu) return false;
                val = static_cast<uint8_t>(rd32(obs, ch + 0x18u) & 0xffu);
                return true;
            }
        }
        return false;
    };
    if (foundApid >= 0) {
        uint8_t rMin = 0, rMaj = 0, pType = 0, pSub = 0, pSt = 0;
        const bool ok = spmiRead8(foundApid, 0x01u, rMin) &&
                        spmiRead8(foundApid, 0x02u, rMaj) &&
                        spmiRead8(foundApid, 0x04u, pType) &&
                        spmiRead8(foundApid, 0x05u, pSub) &&
                        spmiRead8(foundApid, 0x08u, pSt);
        IOLog("QCOM_CAM flash_spmi sid=1 base=0xee00 apid=%d owner=%d ok=%u type=0x%02x sub=0x%02x rev=%u.%u st=0x%02x\n",
              foundApid, foundOwner, ok ? 1u : 0u, pType, pSub, rMaj, rMin, pSt);
        if (ok && foundOwner == 0 && pType == 0x18u && pSub == 0x07u) {
            if (mapWindow(gFlash.chnl, 0x0c500000ULL + static_cast<uint64_t>(foundApid) * 0x1000ULL, 0x1000ULL)) {
                gFlash.lock = IOLockAlloc();
                gFlash.apid = foundApid;
                gFlash.ledMask = 0x03u;
                gFlash.ready = (gFlash.lock != nullptr);
                if (!gFlash.ready) unmapWindow(gFlash.chnl);
            }
        }
    } else {
        IOLog("QCOM_CAM flash_spmi sid=1 base=0xee00 not_found apids=%u\n", apids);
    }
    unmapWindow(obs);
    unmapWindow(cnfg);
    unmapWindow(core);
}

extern "C" void qcom_sm8650_run_worker(uint32_t bootMode);

extern "C" void qcom_cam_platform_run_worker(uint32_t bootMode) {
    qcom_sm8650_run_worker(bootMode);
}

extern "C" void qcom_sm8650_run_worker(uint32_t bootMode) {
    thread_set_thread_name(current_thread(), "qcom-camera");
    CamHw hw{};
    hw.mode = bootMode;
    gCamPtr = &hw;
    qcom_camera_stats[0] = 1u;
    qcom_camera_stats[1] = gCam.mode;

    uint32_t gpuSub = 0, gpuRet = 0;
    for (unsigned attempt = 0; attempt < 300u; ++attempt) {
        if (qcom_cam_gpu_fences(&gpuSub, &gpuRet) && gpuRet != 0u) break;
        IOSleep(100);
    }
    IOSleep(1500);

    if (!mapWindow(gCam.gcc, kSm8650SocDesc.gcc_base, kSm8650SocDesc.gcc_size) ||
        !mapWindow(gCam.tlmm, kSm8650SocDesc.tlmm_base, kSm8650SocDesc.tlmm_size) ||
        !mapWindow(gCam.camcc, kSm8650SocDesc.camcc_base, kSm8650SocDesc.camcc_size)) {
        qcom_camera_stats[2] = static_cast<uint32_t>(QCOM_CAM_ERR_NO_MEM);
        goto out;
    }
    qcom_camera_stats[0] = 2u;

    {
        bool dbOk = false;
        for (unsigned attempt = 0; attempt < 300u && !(dbOk = initCmdDb()); ++attempt) IOSleep(50);
        if (!dbOk) {
            qcom_camera_stats[2] = static_cast<uint32_t>(QCOM_CAM_ERR_TIMEOUT);
            kprintf("QCOM_CAM initCmdDb timeout\n");
            goto out;
        }
    }
    qcom_camera_stats[0] = 3u;
    probeFlashSpmi();

    if (!camSubsysOn()) {
        qcom_camera_stats[2] = static_cast<uint32_t>(QCOM_CAM_ERR_IO);
        goto out;
    }
    qcom_camera_stats[0] = 4u;

    {
        const QcomCamSensorSpec *s0 = qcom_cam_sensor_by_index(0u);
        const QcomCamSensorSpec *s1 = qcom_cam_sensor_by_index(1u);
        const bool rearOk = s0 ? probeSensor(*s0) : false;
        const bool frontOk = s1 ? probeSensor(*s1) : false;
        camSubsysOff();
        IOLog("QCOM_CAM probe done mode=%u rear=%u(id=%06x) front=%u(id=%04x) rails=%02x gdsc=%08x pll2=%08x\n",
              gCam.mode, rearOk ? 1u : 0u, qcom_camera_stats[3],
              frontOk ? 1u : 0u, qcom_camera_stats[4],
              qcom_camera_stats[7], qcom_camera_stats[8], qcom_camera_stats[9]);
        if (rearOk && frontOk) {
            qcom_camera_stats[0] = 100u;
            if (gCam.mode >= 5u) runCameraService(hw);
        } else {
            qcom_camera_stats[0] = 90u;
            qcom_camera_stats[2] = static_cast<uint32_t>(QCOM_CAM_ERR_IO);
        }
    }

out:
    camSubsysOff();
    unmapWindow(gCam.camcc);
    unmapWindow(gCam.tlmm);
    unmapWindow(gCam.gcc);
    gCamPtr = nullptr;
}
