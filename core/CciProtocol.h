/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_CCI_PROTOCOL_H
#define QCOM_CAMERA_CCI_PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>
#include "QcomCameraSensor.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomCciOps {
    void *ctx;
    void (*set_sda)(void *ctx, bool high);
    void (*set_scl)(void *ctx, bool high);
    bool (*get_sda)(void *ctx);
    bool (*get_scl)(void *ctx);
    void (*half_bit_delay)(void *ctx);
    void (*msleep)(void *ctx, uint32_t ms);
} QcomCciOps;

static inline void qcom_cci_start(const QcomCciOps *ops) {
    ops->set_sda(ops->ctx, true);
    ops->set_scl(ops->ctx, true);
    ops->half_bit_delay(ops->ctx);
    ops->set_sda(ops->ctx, false);
    ops->half_bit_delay(ops->ctx);
    ops->set_scl(ops->ctx, false);
    ops->half_bit_delay(ops->ctx);
}

static inline void qcom_cci_stop(const QcomCciOps *ops) {
    ops->set_sda(ops->ctx, false);
    ops->half_bit_delay(ops->ctx);
    ops->set_scl(ops->ctx, true);
    ops->half_bit_delay(ops->ctx);
    ops->set_sda(ops->ctx, true);
    ops->half_bit_delay(ops->ctx);
}

static inline bool qcom_cci_bit(const QcomCciOps *ops, bool out) {
    ops->set_sda(ops->ctx, out);
    ops->half_bit_delay(ops->ctx);
    ops->set_scl(ops->ctx, true);
    for (unsigned stretch = 0; !ops->get_scl(ops->ctx) && stretch < 100u; ++stretch) {
        ops->half_bit_delay(ops->ctx);
    }
    ops->half_bit_delay(ops->ctx);
    bool in = ops->get_sda(ops->ctx);
    ops->set_scl(ops->ctx, false);
    return in;
}

static inline bool qcom_cci_write_byte(const QcomCciOps *ops, uint8_t byte) {
    for (int bit = 7; bit >= 0; --bit) {
        qcom_cci_bit(ops, ((byte >> bit) & 1u) != 0);
    }
    return !qcom_cci_bit(ops, true);
}

static inline uint8_t qcom_cci_read_byte(const QcomCciOps *ops, bool more) {
    uint8_t v = 0;
    for (int bit = 7; bit >= 0; --bit) {
        v = (uint8_t)(((unsigned)v << 1) | (qcom_cci_bit(ops, true) ? 1u : 0u));
    }
    qcom_cci_bit(ops, !more);
    return v;
}

static inline bool qcom_cci_recover_idle(const QcomCciOps *ops) {
    ops->set_sda(ops->ctx, true);
    ops->set_scl(ops->ctx, true);
    ops->half_bit_delay(ops->ctx);
    if (!ops->get_sda(ops->ctx)) {
        for (unsigned clk = 0; clk < 9u; ++clk) {
            ops->set_scl(ops->ctx, false);
            ops->half_bit_delay(ops->ctx);
            ops->set_scl(ops->ctx, true);
            ops->half_bit_delay(ops->ctx);
            if (ops->get_sda(ops->ctx)) break;
        }
        qcom_cci_stop(ops);
    }
    return ops->get_sda(ops->ctx) && ops->get_scl(ops->ctx);
}

static inline bool qcom_cci_probe_addr(const QcomCciOps *ops, uint8_t slave8) {
    qcom_cci_start(ops);
    bool ack = qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u));
    qcom_cci_stop(ops);
    return ack;
}

static inline bool qcom_cci_read_reg8(
    const QcomCciOps *ops, uint8_t slave8, uint8_t reg, uint8_t *valOut) {
    bool ok = false;
    qcom_cci_start(ops);
    if (qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u)) &&
        qcom_cci_write_byte(ops, reg)) {
        qcom_cci_start(ops);
        if (qcom_cci_write_byte(ops, (uint8_t)(slave8 | 1u))) {
            *valOut = qcom_cci_read_byte(ops, false);
            ok = true;
        }
    }
    qcom_cci_stop(ops);
    return ok;
}

static inline bool qcom_cci_write_reg8(
    const QcomCciOps *ops, uint8_t slave8, uint8_t reg, uint8_t val) {
    qcom_cci_start(ops);
    bool ok = qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u)) &&
              qcom_cci_write_byte(ops, reg) &&
              qcom_cci_write_byte(ops, val);
    qcom_cci_stop(ops);
    return ok;
}

/* Direct 2-byte VCM actuator write/read (DW9714 / CN3927 family at 0x18). */
static inline bool qcom_cci_write_raw2(
    const QcomCciOps *ops, uint8_t slave8, uint8_t b0, uint8_t b1) {
    qcom_cci_start(ops);
    bool ok = qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u)) &&
              qcom_cci_write_byte(ops, b0) &&
              qcom_cci_write_byte(ops, b1);
    qcom_cci_stop(ops);
    return ok;
}

static inline bool qcom_cci_read_raw2(
    const QcomCciOps *ops, uint8_t slave8, uint8_t out[2]) {
    if (!out) return false;
    qcom_cci_start(ops);
    bool ok = qcom_cci_write_byte(ops, (uint8_t)(slave8 | 1u));
    if (ok) {
        out[0] = qcom_cci_read_byte(ops, true);
        out[1] = qcom_cci_read_byte(ops, false);
    }
    qcom_cci_stop(ops);
    return ok;
}

static inline bool qcom_cci_read_regs16(
    const QcomCciOps *ops, uint8_t slave8, uint16_t reg, uint8_t *buf, unsigned count, uint32_t *ackMask) {
    uint32_t mask = 0;
    bool ok = true;
    qcom_cci_start(ops);
    if (!qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u))) { ok = false; goto done; }
    mask |= 1u;
    if (!qcom_cci_write_byte(ops, (uint8_t)(reg >> 8))) { ok = false; goto done; }
    mask |= 2u;
    if (!qcom_cci_write_byte(ops, (uint8_t)(reg & 0xffu))) { ok = false; goto done; }
    mask |= 4u;
    qcom_cci_start(ops);
    if (!qcom_cci_write_byte(ops, (uint8_t)(slave8 | 1u))) { ok = false; goto done; }
    mask |= 8u;
    for (unsigned i = 0; i < count; ++i) {
        buf[i] = qcom_cci_read_byte(ops, i + 1u < count);
    }
done:
    qcom_cci_stop(ops);
    if (ackMask) *ackMask = mask;
    return ok;
}

static inline bool qcom_cci_write_reg16(
    const QcomCciOps *ops, uint8_t slave8, uint16_t reg, uint8_t val) {
    for (unsigned attempt = 0; attempt < 2u; ++attempt) {
        qcom_cci_start(ops);
        bool ok = qcom_cci_write_byte(ops, (uint8_t)(slave8 & ~1u)) &&
                  qcom_cci_write_byte(ops, (uint8_t)(reg >> 8)) &&
                  qcom_cci_write_byte(ops, (uint8_t)(reg & 0xffu)) &&
                  qcom_cci_write_byte(ops, val);
        qcom_cci_stop(ops);
        if (ok) return true;
        ops->half_bit_delay(ops->ctx);
    }
    return false;
}

static inline bool qcom_cci_write_table(
    const QcomCciOps *ops, uint8_t slave8, const QcomCamReg *regs, uint32_t count, uint32_t *failIdx) {
    for (uint32_t i = 0; i < count; ++i) {
        if (!qcom_cci_write_reg16(ops, slave8, regs[i].addr, regs[i].value)) {
            if (failIdx) *failIdx = i;
            return false;
        }
        if (regs[i].delay_ms && ops->msleep) {
            ops->msleep(ops->ctx, regs[i].delay_ms);
        } else if (regs[i].addr == 0x0103u && (regs[i].value & 1u) && ops->msleep) {
            ops->msleep(ops->ctx, 5u);
        }
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_CCI_PROTOCOL_H */
