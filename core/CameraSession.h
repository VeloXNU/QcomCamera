/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_SESSION_H
#define QCOM_CAMERA_SESSION_H

#include <stdint.h>
#include <stdbool.h>
#include "QcomCameraSensor.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline uint32_t qcom_cam_stride_raw10(uint32_t width) {
    uint32_t packed = (width * 10u) / 8u;
    return (packed + 15u) & ~15u;
}

static inline uint32_t qcom_cam_frame_bytes_raw10(uint32_t width, uint32_t height) {
    return qcom_cam_stride_raw10(width) * height;
}

static inline uint32_t qcom_cam_mode_line_ns(const QcomCamMode *m) {
    if (!m || !m->fps_milli || !m->frame_length_lines) return 10000u;
    uint64_t denom = (uint64_t)m->fps_milli * (uint64_t)m->frame_length_lines;
    return (uint32_t)((1000000000ULL * 1000ULL) / denom);
}

static inline uint32_t qcom_cam_vts_for_fps_milli(
    const QcomCamMode *m, uint32_t targetFpsMilli) {
    if (!m) return 0u;
    uint32_t minVts = m->frame_length_lines ? m->frame_length_lines : (m->height + 64u);
    if (targetFpsMilli == 0u || targetFpsMilli >= m->fps_milli) {
        return minVts;
    }
    uint32_t lineNs = qcom_cam_mode_line_ns(m);
    if (lineNs == 0u) return minVts;
    uint64_t vts = (1000000000ULL * 1000ULL) / ((uint64_t)targetFpsMilli * (uint64_t)lineNs);
    if (vts < minVts) vts = minVts;
    if (vts > 0xffe0ULL) vts = 0xffe0ULL;
    return (uint32_t)vts;
}

/*
 * Pick best hardware sensor mode that fits maxSlotBytes, meets requested targetFpsMilli
 * (or closest highest FPS if exact not achievable), and provides enough resolution.
 */
static inline uint32_t qcom_cam_select_mode(
    const QcomCamSensorSpec *spec,
    uint32_t reqW,
    uint32_t reqH,
    uint32_t targetFpsMilli,
    bool preferStillRes,
    uint32_t maxSlotBytes) {
    if (!spec || spec->mode_count == 0u) return 0u;
    uint32_t bestIdx = 0u;
    int64_t bestScore = -1000000000LL;

    for (uint32_t i = 0; i < spec->mode_count; ++i) {
        const QcomCamMode *m = &spec->modes[i];
        uint32_t bytes = qcom_cam_frame_bytes_raw10(m->width, m->height);
        if (maxSlotBytes > 0u && bytes > maxSlotBytes) continue;

        int64_t score = 0;
        if (m->fps_milli >= targetFpsMilli) {
            score += 100000000LL;
        } else {
            score += (int64_t)m->fps_milli * 1000LL;
        }
        if (m->width >= reqW && m->height >= reqH) {
            score += 10000000LL;
        }
        if (preferStillRes) {
            score += ((int64_t)m->width * (int64_t)m->height) / 100LL;
        } else {
            /* Prefer exact or smallest sensor mode >= target output + FPS for bandwidth efficiency */
            int64_t area = (int64_t)m->width * (int64_t)m->height;
            int64_t reqArea = (int64_t)reqW * (int64_t)reqH;
            int64_t excess = (area > reqArea) ? (area - reqArea) : (reqArea - area) * 4LL;
            score -= excess / 1000LL;
        }
        if (score > bestScore) {
            bestScore = score;
            bestIdx = i;
        }
    }
    return bestIdx;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_SESSION_H */
