/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_RING_H
#define QCOM_CAMERA_RING_H

#include <stdbool.h>
#include <stdint.h>
#include "QcomCameraAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum QcomCamSlotState {
    QCOM_CAM_SLOT_FREE = 0,
    QCOM_CAM_SLOT_WRITING = 1,
    QCOM_CAM_SLOT_READY = 2,
    QCOM_CAM_SLOT_READING = 3,
} QcomCamSlotState;

typedef struct QcomCamRing {
    uint8_t state[kQcomCamRingSlots];
    uint64_t seq[kQcomCamRingSlots];
    uint64_t ts[kQcomCamRingSlots];
    uint32_t exp[kQcomCamRingSlots];
    uint32_t gain[kQcomCamRingSlots];
    uint32_t vts[kQcomCamRingSlots];
    uint64_t framesDone;
    uint64_t framesGiven;
    uint32_t activeReaders;
    int32_t writingSlot;
    int32_t pendingSlot;
} QcomCamRing;

static inline void qcom_cam_ring_reset(QcomCamRing *r) {
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        r->state[i] = QCOM_CAM_SLOT_FREE;
        r->seq[i] = 0;
        r->ts[i] = 0;
        r->exp[i] = 0;
        r->gain[i] = 0;
        r->vts[i] = 0;
    }
    r->framesDone = 0;
    r->framesGiven = 0;
    r->activeReaders = 0;
    r->writingSlot = -1;
    r->pendingSlot = 0;
}

static inline void qcom_cam_ring_on_eof(
    QcomCamRing *r, uint64_t tsMach, uint32_t expLines, uint32_t gain, uint32_t vts) {
    if (r->writingSlot < 0 || (uint32_t)r->writingSlot >= kQcomCamRingSlots) return;
    uint32_t w = (uint32_t)r->writingSlot;
    ++r->framesDone;
    r->state[w] = QCOM_CAM_SLOT_READY;
    r->seq[w] = r->framesDone;
    r->ts[w] = tsMach;
    r->exp[w] = expLines;
    r->gain[w] = gain;
    r->vts[w] = vts;
}

/* On SOF: promote pendingSlot -> writingSlot and select next free/oldest non-reading slot. Returns >=0 slot to arm. */
static inline int32_t qcom_cam_ring_on_sof(QcomCamRing *r) {
    if (r->pendingSlot >= 0 && (uint32_t)r->pendingSlot < kQcomCamRingSlots) {
        r->writingSlot = r->pendingSlot;
        r->pendingSlot = -1;
    }
    if (r->writingSlot >= 0 && (uint32_t)r->writingSlot < kQcomCamRingSlots) {
        r->state[r->writingSlot] = QCOM_CAM_SLOT_WRITING;
    }
    int32_t pick = -1;
    int32_t base = r->writingSlot;
    for (uint32_t off = 1; off <= kQcomCamRingSlots; ++off) {
        int32_t c = (int32_t)(((uint32_t)(base + (int32_t)off)) % kQcomCamRingSlots);
        if (c == r->writingSlot || r->state[c] == QCOM_CAM_SLOT_READING) continue;
        if (r->state[c] == QCOM_CAM_SLOT_FREE) {
            pick = c;
            break;
        }
        if (pick < 0 || r->seq[c] < r->seq[pick]) {
            pick = c;
        }
    }
    if (pick >= 0) {
        r->pendingSlot = pick;
    }
    return pick;
}

static inline int32_t qcom_cam_ring_acquire_latest(QcomCamRing *r) {
    int32_t best = -1;
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        if (r->state[i] == QCOM_CAM_SLOT_READY && r->seq[i] > r->framesGiven) {
            if (best < 0 || r->seq[i] > r->seq[best]) {
                best = (int32_t)i;
            }
        }
    }
    if (best < 0) return -1;
    r->state[best] = QCOM_CAM_SLOT_READING;
    ++r->activeReaders;
    r->framesGiven = r->seq[best];
    return best;
}

static inline bool qcom_cam_ring_release(QcomCamRing *r, uint32_t slotIdx) {
    if (slotIdx >= kQcomCamRingSlots) return false;
    if (r->state[slotIdx] == QCOM_CAM_SLOT_READING) {
        r->state[slotIdx] = QCOM_CAM_SLOT_FREE;
        if (r->activeReaders > 0u) --r->activeReaders;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_RING_H */
