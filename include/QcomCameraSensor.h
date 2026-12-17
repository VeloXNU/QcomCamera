/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_SENSOR_H
#define QCOM_CAMERA_SENSOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__APPLE__) && defined(KERNEL)
#define QCAM_CONST_SEC __attribute__((section("__TEXT,__const")))
#else
#define QCAM_CONST_SEC
#endif

typedef enum QcomCamBayerOrder {
    QCOM_CAM_BAYER_BGGR = 0,
    QCOM_CAM_BAYER_GBRG = 1,
    QCOM_CAM_BAYER_GRBG = 2,
    QCOM_CAM_BAYER_RGGB = 3,
} QcomCamBayerOrder;

typedef enum QcomCamPowerSeqType {
    QCOM_CAM_PWR_MCLK = 0,
    QCOM_CAM_PWR_VDIG = 2,
    QCOM_CAM_PWR_VIO = 3,
    QCOM_CAM_PWR_VAF = 4,
    QCOM_CAM_PWR_RESET = 8,
    QCOM_CAM_PWR_CUSTOM1 = 10,
} QcomCamPowerSeqType;

typedef struct {
    uint16_t addr;
    uint8_t value;
    uint8_t delay_ms;
} QcomCamReg;

typedef struct {
    uint32_t seq_type;
    uint32_t value;
    uint32_t delay_ms;
} QcomCamPowerStep;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bpp;
    uint32_t line_length_pclk;
    uint32_t frame_length_lines;
    uint32_t output_pclk;
    uint32_t fps_milli;
    uint32_t lanes;
    uint32_t settle;
    uint32_t cfa;
    const QcomCamReg *regs;
    uint32_t reg_count;
} QcomCamMode;

typedef struct {
    const char *name;
    uint32_t sensor_index;
    uint8_t slave_8bit;
    uint8_t cci_master;
    uint8_t csiphy_index;
    uint8_t mclk_index;
    uint8_t gpio_mclk;
    uint8_t gpio_reset;
    uint8_t gpio_vana;
    uint8_t gpio_sda;
    uint8_t gpio_scl;
    uint8_t id_addr_bytes;
    uint8_t id_data_bytes;
    uint8_t exp_20bit;       /* 1 if sensor uses 0x3500[3:0] high nibble (e.g. OV20B40), 0 for 16-bit */
    uint16_t id_addr;
    uint32_t expected_id;
    uint32_t expected_id_mask;
    uint32_t black_level;
    uint32_t gain_unity;     /* typically 0x100 */
    uint32_t gain_max;       /* typically 0x0f80 */
    uint16_t reg_vts_hi;     /* 0x380e */
    uint16_t reg_vts_lo;     /* 0x380f */
    uint16_t reg_exp_hi;     /* 0x3500 (if exp_20bit) */
    uint16_t reg_exp_mid;    /* 0x3501 */
    uint16_t reg_exp_lo;     /* 0x3502 */
    uint16_t reg_gain_hi;    /* 0x3508 */
    uint16_t reg_gain_lo;    /* 0x3509 */
    const QcomCamPowerStep *power_up;
    uint32_t power_up_count;
    const QcomCamPowerStep *power_down;
    uint32_t power_down_count;
    const QcomCamReg *init_regs;
    uint32_t init_count;
    const QcomCamReg *stream_on_regs;
    uint32_t stream_on_count;
    const QcomCamReg *stream_off_regs;
    uint32_t stream_off_count;
    const QcomCamReg *grp_on_regs;
    uint32_t grp_on_count;
    const QcomCamReg *grp_off_regs;
    uint32_t grp_off_count;
    const QcomCamMode *modes;
    uint32_t mode_count;
} QcomCamSensorSpec;

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_SENSOR_H */
