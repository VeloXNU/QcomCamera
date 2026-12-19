/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_AF_CONTROL_H
#define QCOM_CAMERA_AF_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum QcomAfStateCode {
    QCOM_AF_IDLE = 0,
    QCOM_AF_COARSE_SCAN = 1,
    QCOM_AF_FINE_SCAN = 2,
    QCOM_AF_LOCKED = 3,
    QCOM_AF_FAILED = 4,
};

enum {
    QCOM_AF_COARSE_STEPS = 8u,
    QCOM_AF_FINE_STEPS = 5u,
    QCOM_AF_FINE_STEP_DAC = 24u,
    QCOM_AF_SETTLE_FRAMES = 2u,
    QCOM_AF_SCENE_TRIG_FRAMES = 6u,
};

typedef struct QcomAfState {
    uint8_t state;
    bool continuous;
    bool locked;
    bool manualMode;
    uint16_t infPos;
    uint16_t macroPos;
    uint16_t maxPos;
    uint16_t curPos;
    uint16_t bestPos;
    uint32_t bestMetric;
    uint16_t scanPos;
    uint8_t scanStep;
    uint8_t fineIdx;
    int32_t fineStart;
    uint32_t fineMetrics[QCOM_AF_FINE_STEPS];
    uint16_t finePositions[QCOM_AF_FINE_STEPS];
    uint8_t settleLeft;
    uint16_t stableFrames;
    uint32_t lastMetric;
    uint8_t sceneChangeCnt;
} QcomAfState;

static inline uint16_t qcom_af_clamp_pos(const QcomAfState *af, int32_t pos) {
    int32_t lo = (int32_t)af->infPos;
    int32_t hi = (int32_t)(af->macroPos > af->infPos ? af->macroPos : af->maxPos);
    if (pos < lo) pos = lo;
    if (pos > hi) pos = hi;
    if (af->maxPos > 0u && pos > (int32_t)af->maxPos) pos = (int32_t)af->maxPos;
    return (uint16_t)pos;
}

static inline void qcom_af_init(QcomAfState *af, uint16_t infPos, uint16_t macroPos, uint16_t maxPos) {
    if (!af) return;
    if (maxPos == 0u) maxPos = 1023u;
    if (macroPos <= infPos) macroPos = maxPos;
    if (macroPos > maxPos) macroPos = maxPos;
    af->state = QCOM_AF_IDLE;
    af->continuous = true;
    af->locked = false;
    af->manualMode = false;
    af->infPos = infPos;
    af->macroPos = macroPos;
    af->maxPos = maxPos;
    af->curPos = infPos;
    af->bestPos = infPos;
    af->bestMetric = 0u;
    af->scanPos = infPos;
    af->scanStep = 0u;
    af->fineIdx = 0u;
    af->fineStart = (int32_t)infPos;
    for (uint32_t i = 0; i < QCOM_AF_FINE_STEPS; ++i) {
        af->fineMetrics[i] = 0u;
        af->finePositions[i] = infPos;
    }
    af->settleLeft = 0u;
    af->stableFrames = 0u;
    af->lastMetric = 0u;
    af->sceneChangeCnt = 0u;
}

static inline uint16_t qcom_af_coarse_pos(const QcomAfState *af, uint8_t stepIdx) {
    if (stepIdx >= (QCOM_AF_COARSE_STEPS - 1u)) return af->macroPos;
    uint32_t span = (uint32_t)(af->macroPos - af->infPos);
    uint32_t off = (span * (uint32_t)stepIdx) / (QCOM_AF_COARSE_STEPS - 1u);
    return (uint16_t)(af->infPos + off);
}

static inline void qcom_af_trigger(QcomAfState *af) {
    if (!af || af->maxPos == 0u) return;
    af->manualMode = false;
    af->locked = false;
    af->state = QCOM_AF_COARSE_SCAN;
    af->scanStep = 0u;
    af->scanPos = af->infPos;
    af->curPos = af->infPos;
    af->bestPos = af->infPos;
    af->bestMetric = 0u;
    af->fineIdx = 0u;
    af->settleLeft = QCOM_AF_SETTLE_FRAMES;
    af->sceneChangeCnt = 0u;
    af->stableFrames = 0u;
}

static inline uint16_t qcom_af_set_manual(QcomAfState *af, float lensPos01) {
    if (!af) return 0u;
    if (lensPos01 < 0.0f) lensPos01 = 0.0f;
    if (lensPos01 > 1.0f) lensPos01 = 1.0f;
    int32_t span = (int32_t)(af->macroPos - af->infPos);
    uint16_t target = qcom_af_clamp_pos(af, (int32_t)af->infPos + (int32_t)(lensPos01 * (float)span + 0.5f));
    af->manualMode = true;
    af->state = QCOM_AF_LOCKED;
    af->curPos = target;
    af->bestPos = target;
    af->scanPos = target;
    return target;
}

static inline void qcom_af_set_locked(QcomAfState *af, bool locked) {
    if (!af) return;
    af->locked = locked;
    if (locked && af->state != QCOM_AF_IDLE) {
        af->state = QCOM_AF_LOCKED;
    }
}

static inline void qcom_af_set_continuous(QcomAfState *af, bool cont) {
    if (!af) return;
    af->continuous = cont;
    if (cont) {
        af->manualMode = false;
        af->locked = false;
    }
}

/* Advances CDAF state machine on each frame sharpness sample; returns true if VCM should move to *outNewPos. */
static inline bool qcom_af_step(QcomAfState *af, uint32_t focusMetric, uint16_t *outNewPos) {
    if (!af) return false;
    if (af->manualMode || af->locked) {
        af->lastMetric = focusMetric;
        return false;
    }

    if (af->state == QCOM_AF_IDLE || af->state == QCOM_AF_LOCKED || af->state == QCOM_AF_FAILED) {
        if (af->continuous && af->lastMetric > 0u) {
            uint32_t diff = focusMetric > af->lastMetric
                ? (focusMetric - af->lastMetric)
                : (af->lastMetric - focusMetric);
            if (diff * 10u > af->lastMetric * 3u) {
                if (++af->sceneChangeCnt >= QCOM_AF_SCENE_TRIG_FRAMES) {
                    qcom_af_trigger(af);
                    if (outNewPos) *outNewPos = af->curPos;
                    af->lastMetric = focusMetric;
                    return true;
                }
                return false;
            }
            af->sceneChangeCnt = 0u;
            ++af->stableFrames;
        }
        if (af->lastMetric == 0u && focusMetric > 0u && af->continuous && af->state == QCOM_AF_IDLE) {
            qcom_af_trigger(af);
            if (outNewPos) *outNewPos = af->curPos;
            af->lastMetric = focusMetric;
            return true;
        }
        af->lastMetric = focusMetric;
        return false;
    }

    if (af->settleLeft > 0u) {
        --af->settleLeft;
        af->lastMetric = focusMetric;
        return false;
    }

    if (af->state == QCOM_AF_COARSE_SCAN) {
        if (focusMetric >= af->bestMetric) {
            af->bestMetric = focusMetric;
            af->bestPos = af->curPos;
        }
        if (af->scanStep + 1u < QCOM_AF_COARSE_STEPS) {
            ++af->scanStep;
            af->scanPos = qcom_af_coarse_pos(af, af->scanStep);
            af->curPos = af->scanPos;
            af->settleLeft = QCOM_AF_SETTLE_FRAMES;
            if (outNewPos) *outNewPos = af->curPos;
            af->lastMetric = focusMetric;
            return true;
        }

        /* Transition to 5-point fine scan centered around coarse peak. */
        af->state = QCOM_AF_FINE_SCAN;
        af->fineIdx = 0u;
        af->fineStart = (int32_t)af->bestPos - 2 * (int32_t)QCOM_AF_FINE_STEP_DAC;
        uint16_t firstFine = qcom_af_clamp_pos(af, af->fineStart);
        af->finePositions[0] = firstFine;
        af->curPos = firstFine;
        af->scanPos = firstFine;
        af->settleLeft = QCOM_AF_SETTLE_FRAMES;
        if (outNewPos) *outNewPos = af->curPos;
        af->lastMetric = focusMetric;
        return true;
    }

    if (af->state == QCOM_AF_FINE_SCAN) {
        uint8_t idx = af->fineIdx;
        if (idx < QCOM_AF_FINE_STEPS) {
            af->fineMetrics[idx] = focusMetric;
            af->finePositions[idx] = af->curPos;
            ++af->fineIdx;
        }
        if (af->fineIdx < QCOM_AF_FINE_STEPS) {
            int32_t rawNext = af->fineStart + (int32_t)af->fineIdx * (int32_t)QCOM_AF_FINE_STEP_DAC;
            uint16_t nextPos = qcom_af_clamp_pos(af, rawNext);
            af->curPos = nextPos;
            af->scanPos = nextPos;
            af->settleLeft = QCOM_AF_SETTLE_FRAMES;
            if (outNewPos) *outNewPos = af->curPos;
            af->lastMetric = focusMetric;
            return true;
        }

        uint8_t peakIdx = 0u;
        uint32_t peakVal = 0u;
        for (uint8_t i = 0u; i < QCOM_AF_FINE_STEPS; ++i) {
            if (af->fineMetrics[i] >= peakVal) {
                peakVal = af->fineMetrics[i];
                peakIdx = i;
            }
        }
        int32_t refined = (int32_t)af->finePositions[peakIdx];
        if (peakIdx >= 1u && peakIdx + 1u < QCOM_AF_FINE_STEPS) {
            int64_t yL = (int64_t)af->fineMetrics[peakIdx - 1u];
            int64_t yC = (int64_t)af->fineMetrics[peakIdx];
            int64_t yR = (int64_t)af->fineMetrics[peakIdx + 1u];
            int64_t denom = 2LL * (yL - 2LL * yC + yR);
            if (denom < 0LL) {
                int64_t num = (yL - yR) * (int64_t)QCOM_AF_FINE_STEP_DAC;
                int64_t delta = num / denom;
                if (delta > (int64_t)QCOM_AF_FINE_STEP_DAC) delta = (int64_t)QCOM_AF_FINE_STEP_DAC;
                if (delta < -(int64_t)QCOM_AF_FINE_STEP_DAC) delta = -(int64_t)QCOM_AF_FINE_STEP_DAC;
                refined += (int32_t)delta;
            }
        }
        uint16_t finalPos = qcom_af_clamp_pos(af, refined);
        af->curPos = finalPos;
        af->bestPos = finalPos;
        af->bestMetric = peakVal;
        af->state = (peakVal > 0u) ? QCOM_AF_LOCKED : QCOM_AF_FAILED;
        af->stableFrames = 0u;
        af->sceneChangeCnt = 0u;
        if (outNewPos) *outNewPos = finalPos;
        af->lastMetric = focusMetric;
        return true;
    }

    af->lastMetric = focusMetric;
    return false;
}

static inline int32_t qcom_af_apple_status(const QcomAfState *af) {
    if (!af) return 0;
    switch (af->state) {
    case QCOM_AF_COARSE_SCAN:
    case QCOM_AF_FINE_SCAN:
        return 1; /* kFigCaptureStreamAFStatus_Focusing */
    case QCOM_AF_LOCKED:
        return 4; /* kFigCaptureStreamAFStatus_Focused */
    case QCOM_AF_FAILED:
        return 2; /* kFigCaptureStreamAFStatus_ReachedBounds */
    default:
        return 0; /* Idle */
    }
}

static inline float qcom_af_lens_position(const QcomAfState *af) {
    if (!af || af->macroPos <= af->infPos) return 0.0f;
    if (af->curPos <= af->infPos) return 0.0f;
    if (af->curPos >= af->macroPos) return 1.0f;
    return (float)(af->curPos - af->infPos) / (float)(af->macroPos - af->infPos);
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_AF_CONTROL_H */
