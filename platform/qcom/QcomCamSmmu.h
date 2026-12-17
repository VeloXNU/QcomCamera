/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Self-contained Qualcomm APPS SMMU bypass planner & detach helper for camera DMA streams. */
#ifndef QCOM_CAMERA_PLATFORM_QCOM_SMMU_H
#define QCOM_CAMERA_PLATFORM_QCOM_SMMU_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QcomCamSmmuIo {
    void *ctx;
    uint32_t (*rd)(void *ctx, unsigned offset);
    void (*wr)(void *ctx, unsigned offset, uint32_t value);
} QcomCamSmmuIo;

typedef struct QcomCamSmmuPlan {
    unsigned slot;
    unsigned bank;
    unsigned pages;
    int reuse;
    int bank_ready;
    const char *error;
} QcomCamSmmuPlan;

static inline unsigned qcom_cam_smmu_bits(unsigned code) {
    switch (code) {
    case 0: return 32u;
    case 1: return 36u;
    case 2: return 40u;
    case 3: return 42u;
    case 4: return 44u;
    case 5: return 48u;
    default: return 0u;
    }
}

static inline QcomCamSmmuPlan qcom_cam_smmu_plan_bypass(const QcomCamSmmuIo *io,
                                                         uint16_t stream,
                                                         uint64_t dma,
                                                         uint64_t bytes) {
    QcomCamSmmuPlan p = {0xffffffffu, 0u, 0u, 0, 0, 0};
    if (!io || !io->rd || !io->wr) {
        p.error = "missing SMMU I/O callbacks";
        return p;
    }
    const uint32_t idr0 = io->rd(io->ctx, 0x20u);
    const uint32_t idr1 = io->rd(io->ctx, 0x24u);
    const uint32_t idr2 = io->rd(io->ctx, 0x28u);
    unsigned count = idr0 & 255u;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) {
        p.error = "SMMU AArch64 stage 1 unsupported";
        return p;
    }
    for (unsigned shift = 0; shift <= 8; shift += 4) {
        const unsigned bits = qcom_cam_smmu_bits((idr2 >> shift) & 15u);
        if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
            p.error = "DMA exceeds SMMU address width";
            return p;
        }
    }
    const unsigned banks = idr1 & 255u;
    p.pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !count || p.pages > 128u || banks < 2u || banks > 128u ||
        (p.pages + banks) * 4096u > 0xd0000u) {
        p.error = "unsupported SMMU geometry";
        return p;
    }
    if (count > 128u) count = 128u;
    p.bank = banks - 1u;
    unsigned matches = 0u, sharing = 0u;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t smr = io->rd(io->ctx, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) {
            if (p.slot == 0xffffffffu) p.slot = i;
            continue;
        }
        const uint32_t s2cr = io->rd(io->ctx, 0xc00u + 4u * i);
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        const int our_bank = (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 255u) == p.bank);
        if (((smr ^ stream) & 0xffffu & ~mask) == 0u) {
            if (++matches > 1u || mask || !our_bank) {
                p.slot = i;
                p.error = "conflicting stream mapping";
                return p;
            }
            p.reuse = 1;
            p.slot = i;
        } else if (our_bank) {
            ++sharing;
        }
    }
    const uint32_t sctlr = io->rd(io->ctx, (p.pages + p.bank) * 4096u);
    const uint32_t cbar = io->rd(io->ctx, 0x1000u + 4u * p.bank);
    const uint32_t cba2r = io->rd(io->ctx, 0x1800u + 4u * p.bank);
    p.bank_ready = (sctlr == 0u && cbar == 0x10000u && (cba2r & ~1u) == 0u && (cba2r & 1u) != 0u);
    if ((sctlr & 1u) || ((sharing || p.reuse) && !p.bank_ready)) {
        p.error = "reserved context bank is not a bypass bank";
        return p;
    }
    if (p.slot == 0xffffffffu) p.error = "no free stream-match group";
    return p;
}

static inline const char *qcom_cam_smmu_configure_bypass(const QcomCamSmmuIo *io,
                                                         const QcomCamSmmuPlan *p,
                                                         uint16_t stream) {
    if (!p) return "null SMMU plan";
    if (p->error) return p->error;
    const unsigned cb = (p->pages + p->bank) * 4096u;
    if (!p->bank_ready) {
        io->wr(io->ctx, cb, 0u);
        io->wr(io->ctx, 0x1800u + 4u * p->bank, 1u);
        io->wr(io->ctx, 0x1000u + 4u * p->bank, 0x10000u);
    }
    if (io->rd(io->ctx, cb) != 0u ||
        io->rd(io->ctx, 0x1800u + 4u * p->bank) != 1u ||
        io->rd(io->ctx, 0x1000u + 4u * p->bank) != 0x10000u) {
        return "SMMU bypass bank readback";
    }
    if (!p->reuse) {
        io->wr(io->ctx, 0xc00u + 4u * p->slot, p->bank);
        if (io->rd(io->ctx, 0xc00u + 4u * p->slot) != p->bank) {
            return "SMMU stream context readback";
        }
        io->wr(io->ctx, 0x800u + 4u * p->slot, 0x80000000u | stream);
    }
    if (io->rd(io->ctx, 0x800u + 4u * p->slot) != (0x80000000u | stream) ||
        io->rd(io->ctx, 0xc00u + 4u * p->slot) != p->bank) {
        return "SMMU stream mapping readback";
    }
    return 0;
}

static inline void qcom_cam_smmu_clear_bypass_slot(const QcomCamSmmuIo *io,
                                                   const QcomCamSmmuPlan *p) {
    if (!io || !io->wr || !p || p->slot == 0xffffffffu || p->reuse) return;
    io->wr(io->ctx, 0x800u + 4u * p->slot, 0u);
    io->wr(io->ctx, 0xc00u + 4u * p->slot, 0u);
}

#ifdef KERNEL
bool sm8550_apps_smmu_lock(void) __attribute__((weak_import));
void sm8550_apps_smmu_unlock(void) __attribute__((weak_import));
#endif

#ifdef __cplusplus
}

#ifdef KERNEL
class QcomCamSmmuLock {
    bool held_;
public:
    QcomCamSmmuLock()
        : held_(sm8550_apps_smmu_lock && sm8550_apps_smmu_unlock && sm8550_apps_smmu_lock()) {}
    ~QcomCamSmmuLock() {
        if (held_) sm8550_apps_smmu_unlock();
    }
    bool ready() const { return held_ || !sm8550_apps_smmu_lock; }
    QcomCamSmmuLock(const QcomCamSmmuLock &) = delete;
    QcomCamSmmuLock &operator=(const QcomCamSmmuLock &) = delete;
};
#endif

#endif

#endif /* QCOM_CAMERA_PLATFORM_QCOM_SMMU_H */
