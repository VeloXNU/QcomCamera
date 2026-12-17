/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_FORMAT_CATALOG_H
#define QCOM_CAMERA_FORMAT_CATALOG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomCamFormatSpec {
    uint32_t sensorW;
    uint32_t sensorH;
    uint32_t cropW;
    uint32_t cropH;
    uint32_t preGdcW;
    uint32_t preGdcH;
    uint32_t postGdcW;
    uint32_t postGdcH;
    uint32_t hqW;
    uint32_t hqH;
    uint32_t outW;
    uint32_t outH;
    uint32_t maxFps;
    uint32_t minFps;
    bool binned;
    bool sifr;
    bool gdcSupported;
    int32_t afSystem;
    int32_t centerOffsetY;
} QcomCamFormatSpec;

static const QcomCamFormatSpec kQcomRearFormats[] = {
    /* Photo / 12MP 4:3 30fps (SIFR) */
    {4224u, 3168u, 4032u, 3024u, 4032u, 3024u, 4032u, 3024u, 4032u, 3024u, 4032u, 3024u, 30u, 2u, false, true, false, 2, 0},
    /* Video-4by3-60 / 12MP 60fps */
    {4224u, 3176u, 4032u, 3024u, 4032u, 3024u, 4032u, 3024u, 0u, 0u, 4032u, 3024u, 60u, 2u, false, false, false, 2, 0},
    /* Video-4by3-30 */
    {4224u, 3168u, 4032u, 3024u, 4032u, 3024u, 4032u, 3024u, 0u, 0u, 4032u, 3024u, 30u, 2u, false, true, false, 2, 0},
    /* Video-60 (16:9 4K/1080p60) */
    {4224u, 2376u, 4224u, 2376u, 4224u, 2376u, 4224u, 2376u, 0u, 0u, 4224u, 2376u, 60u, 2u, false, false, false, 2, 0},
    /* Video-FullSensor-30 (16:9 4K/1080p30/24) */
    {4224u, 3168u, 4224u, 2376u, 4224u, 2376u, 4224u, 2376u, 0u, 0u, 4224u, 2376u, 30u, 2u, false, true, false, 2, 0},
    /* Video-Binned-120 (720p/1080p high-FPS) */
    {2112u, 1588u, 2016u, 1512u, 2016u, 1512u, 2016u, 1512u, 0u, 0u, 2016u, 1512u, 120u, 2u, true, false, false, 0, 0},
};

static const QcomCamFormatSpec kQcomFrontFormats[] = {
    /* Photo (non-GDC) */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 2936u, 2202u, 3744u, 3024u, 30u, 2u, false, true, true, 0, -156},
    /* Photo_GDC */
    {3744u, 3024u, 3744u, 3024u, 3096u, 2590u, 4008u, 3006u, 0u, 0u, 4008u, 3006u, 30u, 2u, false, true, true, 0, -156},
    /* Video-4by3-Low-Resolution */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 2936u, 2202u, 2936u, 2202u, 60u, 2u, false, false, true, 0, -156},
    /* Video-4by3-Low-Resolution_GDC & 1920x1440-60_GDC */
    {3744u, 3024u, 3744u, 3024u, 3096u, 2592u, 4008u, 3006u, 0u, 0u, 4008u, 3006u, 60u, 2u, false, false, true, 0, -156},
    /* Video-FullSensor-30 */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3200u, 1800u, 3200u, 1800u, 30u, 2u, false, true, true, 0, -156},
    /* Video-FullSensor-30_GDC */
    {3744u, 3024u, 3744u, 3024u, 3096u, 1742u, 4448u, 2502u, 0u, 0u, 4448u, 2502u, 30u, 2u, false, true, true, 0, -156},
    /* Video-FullSensor-60 */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3200u, 1800u, 3200u, 1800u, 60u, 2u, false, false, true, 0, -156},
    /* Video-FullSensor-60_GDC */
    {3744u, 3024u, 3744u, 3024u, 3096u, 1742u, 4448u, 2502u, 0u, 0u, 4448u, 2502u, 60u, 2u, false, false, true, 0, -156},
    /* Video-FullFOV-30 */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 0u, 0u, 3744u, 3024u, 30u, 2u, false, true, true, 0, 0},
    /* Video-FullFOV-60 */
    {3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 3744u, 3024u, 0u, 0u, 3744u, 3024u, 60u, 2u, false, false, true, 0, 0},
    /* LowPower-Binned-1440x1080 */
    {1856u, 1512u, 1856u, 1512u, 1856u, 1512u, 1856u, 1512u, 1464u, 1098u, 1464u, 1098u, 60u, 2u, true, false, true, 0, -78},
    /* LowPower-Binned-1440x1080_GDC */
    {1856u, 1512u, 1856u, 1512u, 1548u, 1296u, 1984u, 1488u, 0u, 0u, 1984u, 1488u, 60u, 2u, true, false, true, 0, -78},
    /* Video-60-Binned */
    {1856u, 1512u, 1856u, 1512u, 1856u, 1512u, 1856u, 1512u, 1600u, 900u, 1600u, 900u, 60u, 2u, true, false, true, 0, -78},
    /* Video-60-Binned_GDC */
    {1856u, 1512u, 1856u, 1512u, 1548u, 1296u, 1984u, 1116u, 0u, 0u, 1984u, 1116u, 60u, 2u, true, false, true, 0, -78},
};

static inline uint32_t qcom_cam_rear_format_count(void) {
    return (uint32_t)(sizeof(kQcomRearFormats) / sizeof(kQcomRearFormats[0]));
}

static inline uint32_t qcom_cam_front_format_count(void) {
    return (uint32_t)(sizeof(kQcomFrontFormats) / sizeof(kQcomFrontFormats[0]));
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_FORMAT_CATALOG_H */
