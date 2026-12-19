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
    QCOM_CAM_SLOT_PENDING = 4,
} QcomCamSlotState;

/* Always reserve 2 slots for DMA (1 writing + 1 pending) so readers can never starve or be overwritten. */
#define QCOM_CAM_MAX_READERS ((kQcomCamRingSlots > 2u) ? (kQcomCamRingSlots - 2u) : 0u)

typedef struct QcomCamRing {
    uint8_t state[kQcomCamRingSlots];
    uint32_t readerCount[kQcomCamRingSlots];
    uint64_t seq[kQcomCamRingSlots];
    uint64_t ts[kQcomCamRingSlots];
    uint64_t sofTs[kQcomCamRingSlots];
    uint32_t exp[kQcomCamRingSlots];
    uint32_t gain[kQcomCamRingSlots];
    uint32_t vts[kQcomCamRingSlots];
    uint64_t framesDone;
    uint64_t framesGiven;
    uint32_t activeReaders;
    uint32_t generation;
    int32_t writingSlot;
    int32_t pendingSlot;
    uint64_t pendingSofMach;
} QcomCamRing;

static inline void qcom_cam_ring_reset(QcomCamRing *r) {
    ++r->generation;
    if (r->generation == 0u) r->generation = 1u;
    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
        r->state[i] = QCOM_CAM_SLOT_FREE;
        r->readerCount[i] = 0;
        r->seq[i] = 0;
        r->ts[i] = 0;
        r->sofTs[i] = 0;
        r->exp[i] = 0;
        r->gain[i] = 0;
        r->vts[i] = 0;
    }
    r->framesDone = 0;
    r->framesGiven = 0;
    r->activeReaders = 0;
    r->writingSlot = -1;
    r->pendingSlot = 0;
    r->pendingSofMach = 0;
    if (kQcomCamRingSlots > 0u) {
        r->state[0] = QCOM_CAM_SLOT_PENDING;
    }
}

static inline void qcom_cam_ring_on_eof(
    QcomCamRing *r, uint64_t eofMach, uint32_t expLines, uint32_t gain, uint32_t vts) {
    if (r->writingSlot < 0 || (uint32_t)r->writingSlot >= kQcomCamRingSlots) return;
    uint32_t w = (uint32_t)r->writingSlot;
    if (r->state[w] != QCOM_CAM_SLOT_WRITING || r->readerCount[w] != 0u) return;
    ++r->framesDone;
    r->state[w] = QCOM_CAM_SLOT_READY;
    r->seq[w] = r->framesDone;
    /* Prefer SOF timestamp recorded when exposure/readout started; fall back to EOF if SOF missing. */
    r->ts[w] = r->sofTs[w] ? r->sofTs[w] : eofMach;
    r->sofTs[w] = 0u;
    r->exp[w] = expLines;
    r->gain[w] = gain;
    r->vts[w] = vts;
}

/* On SOF: promote pendingSlot -> writingSlot, stamp SOF time right as writing begins, pick next PENDING slot. */
static inline int32_t qcom_cam_ring_on_sof(QcomCamRing *r, uint64_t sofMach) {
    if (r->pendingSlot >= 0 && (uint32_t)r->pendingSlot < kQcomCamRingSlots) {
        uint32_t p = (uint32_t)r->pendingSlot;
        r->pendingSlot = -1;
        if (r->state[p] == QCOM_CAM_SLOT_PENDING && r->readerCount[p] == 0u) {
            r->writingSlot = (int32_t)p;
            r->state[p] = QCOM_CAM_SLOT_WRITING;
            r->sofTs[p] = sofMach;
        }
    } else if (r->writingSlot >= 0 && (uint32_t)r->writingSlot < kQcomCamRingSlots) {
        uint32_t w = (uint32_t)r->writingSlot;
        if (r->state[w] == QCOM_CAM_SLOT_READING || r->readerCount[w] > 0u) {
            r->writingSlot = -1;
        } else {
            r->state[w] = QCOM_CAM_SLOT_WRITING;
            r->sofTs[w] = sofMach;
        }
    }
    r->pendingSofMach = sofMach;

    int32_t pick = -1;
    int32_t base = (r->writingSlot >= 0) ? r->writingSlot : 0;
    for (uint32_t off = 1; off <= kQcomCamRingSlots; ++off) {
        int32_t c = (int32_t)(((uint32_t)(base + (int32_t)off)) % kQcomCamRingSlots);
        if (c == r->writingSlot || r->readerCount[c] > 0u) {
            continue;
        }
        uint8_t st = r->state[c];
        if (st == QCOM_CAM_SLOT_READING || st == QCOM_CAM_SLOT_PENDING || st == QCOM_CAM_SLOT_WRITING) {
            continue;
        }
        if (st == QCOM_CAM_SLOT_FREE) {
            pick = c;
            break;
        }
        if (pick < 0 || r->seq[c] < r->seq[pick]) {
            pick = c;
        }
    }
    if (pick >= 0) {
        r->pendingSlot = pick;
        r->state[pick] = QCOM_CAM_SLOT_PENDING;
        r->sofTs[pick] = 0u;
    }
    return pick;
}

static inline int32_t qcom_cam_ring_acquire_latest(QcomCamRing *r) {
    if (r->activeReaders >= QCOM_CAM_MAX_READERS) return -1;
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
    r->readerCount[best] = 1u;
    ++r->activeReaders;
    r->framesGiven = r->seq[best];
    return best;
}

static inline bool qcom_cam_ring_pin_slot_gen(QcomCamRing *r, uint32_t slotIdx, uint32_t gen) {
    if (slotIdx >= kQcomCamRingSlots) return false;
    if (gen != 0u && gen != r->generation) return false;
    if (r->state[slotIdx] == QCOM_CAM_SLOT_READING) {
        ++r->readerCount[slotIdx];
        return true;
    }
    if (r->state[slotIdx] == QCOM_CAM_SLOT_READY) {
        if (r->activeReaders >= QCOM_CAM_MAX_READERS) return false;
        r->state[slotIdx] = QCOM_CAM_SLOT_READING;
        r->readerCount[slotIdx] = 1u;
        ++r->activeReaders;
        return true;
    }
    return false;
}

static inline bool qcom_cam_ring_pin_slot(QcomCamRing *r, uint32_t slotIdx) {
    return qcom_cam_ring_pin_slot_gen(r, slotIdx, 0u);
}

static inline bool qcom_cam_ring_release_gen(QcomCamRing *r, uint32_t slotIdx, uint32_t gen) {
    if (slotIdx >= kQcomCamRingSlots) return false;
    if (gen != 0u && gen != r->generation) return false;
    if (r->state[slotIdx] == QCOM_CAM_SLOT_READING) {
        if (r->readerCount[slotIdx] > 1u) {
            --r->readerCount[slotIdx];
            return true;
        }
        r->readerCount[slotIdx] = 0u;
        r->state[slotIdx] = QCOM_CAM_SLOT_FREE;
        if (r->activeReaders > 0u) --r->activeReaders;
    }
    return true;
}

static inline bool qcom_cam_ring_release(QcomCamRing *r, uint32_t slotIdx) {
    return qcom_cam_ring_release_gen(r, slotIdx, 0u);
}

/*
 * Reserve 4 slots for DMA (1 writing + 1 pending) + active preview (1) + spare (1)
 * so pinned ZSL history can never starve live capture.
 */
#define QCOM_ZSL_MAX_CAP ((kQcomCamRingSlots > 4u) ? (kQcomCamRingSlots - 4u) : 0u)

typedef struct QcomZslEntry {
    uint32_t slotIdx;
    uint32_t generation;
    uint32_t frameBytes;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t srcStride;
    uint8_t bayer;
    uint64_t seq;
    uint64_t tsMach;
    uint32_t expLines;
    uint32_t gain;
    uint32_t lineNs;
    uint32_t gainUnity;
    double fpsVal;
    bool aeStable;
} QcomZslEntry;

typedef struct QcomZslRing {
    QcomZslEntry entries[QCOM_ZSL_MAX_CAP > 0u ? QCOM_ZSL_MAX_CAP : 1u];
    uint32_t cap;
    uint32_t head;
    uint32_t count;
} QcomZslRing;

static inline void qcom_zsl_init(QcomZslRing *z, uint32_t cap) {
    if (!z) return;
    if (cap > QCOM_ZSL_MAX_CAP) cap = QCOM_ZSL_MAX_CAP;
    z->cap = cap;
    z->head = 0u;
    z->count = 0u;
}

/* Pushes entry into ZSL history. Returns true and writes evicted slot index if full. */
static inline bool qcom_zsl_push(QcomZslRing *z, const QcomZslEntry *entry, uint32_t *outEvictedSlot) {
    if (!z || !entry || z->cap == 0u) return false;
    if (z->count < z->cap) {
        uint32_t idx = (z->head + z->count) % z->cap;
        z->entries[idx] = *entry;
        ++z->count;
        return false;
    }
    if (outEvictedSlot) *outEvictedSlot = z->entries[z->head].slotIdx;
    z->entries[z->head] = *entry;
    z->head = (z->head + 1u) % z->cap;
    return true;
}

/* Picks newest AE-stable entry with seq > minSeqExclusive, falling back to newest entry > minSeqExclusive. */
static inline bool qcom_zsl_pick_best(const QcomZslRing *z, uint64_t minSeqExclusive, QcomZslEntry *outEntry) {
    if (!z || z->cap == 0u || z->count == 0u) return false;
    bool haveFallback = false;
    QcomZslEntry fallback;
    for (uint32_t i = z->count; i > 0u; --i) {
        uint32_t idx = (z->head + i - 1u) % z->cap;
        const QcomZslEntry *e = &z->entries[idx];
        if (e->seq <= minSeqExclusive) continue;
        if (e->aeStable) {
            if (outEntry) *outEntry = *e;
            return true;
        }
        if (!haveFallback) {
            fallback = *e;
            haveFallback = true;
        }
    }
    if (haveFallback) {
        if (outEntry) *outEntry = fallback;
        return true;
    }
    return false;
}

static inline uint32_t qcom_zsl_clear(QcomZslRing *z, uint32_t *outSlots, uint32_t maxOut) {
    if (!z) return 0u;
    uint32_t drained = 0u;
    for (uint32_t i = 0u; i < z->count; ++i) {
        uint32_t idx = (z->head + i) % (z->cap ? z->cap : 1u);
        if (outSlots && drained < maxOut) {
            outSlots[drained] = z->entries[idx].slotIdx;
        }
        ++drained;
    }
    z->head = 0u;
    z->count = 0u;
    return drained;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_RING_H */
