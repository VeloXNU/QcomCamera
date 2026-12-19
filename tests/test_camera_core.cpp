/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "AeAwbControl.h"
#include "AfControl.h"
#include "CameraRing.h"
#include "CameraSession.h"
#include "CciProtocol.h"
#include "QcomCamSmmu.h"
#include "SensorRegistry.h"
#include "ZoomController.h"

namespace {

void test_ring_state_machine() {
    QcomCamRing ring{};
    qcom_cam_ring_reset(&ring);
    assert(ring.writingSlot == -1);
    assert(ring.pendingSlot == 0);

    /* SOF 1: promote pending=0 -> writing=0, pick next=1 */
    int32_t next = qcom_cam_ring_on_sof(&ring, 100ULL);
    assert(ring.writingSlot == 0);
    assert(ring.state[0] == QCOM_CAM_SLOT_WRITING);
    assert(next == 1);

    /* EOF 1: complete slot 0 (keeps SOF timestamp 100ULL instead of EOF 1000ULL) */
    qcom_cam_ring_on_eof(&ring, 1000ULL, 500u, 256u, 3200u);
    assert(ring.framesDone == 1u);
    assert(ring.state[0] == QCOM_CAM_SLOT_READY);
    assert(ring.seq[0] == 1u);
    assert(ring.ts[0] == 100ULL);

    /* Consumer acquires slot 0 + ZSL pins it (refcount 2) */
    int32_t acq = qcom_cam_ring_acquire_latest(&ring);
    assert(acq == 0);
    assert(ring.state[0] == QCOM_CAM_SLOT_READING);
    assert(ring.readerCount[0] == 1u);
    assert(ring.activeReaders == 1u);
    assert(qcom_cam_ring_pin_slot(&ring, 0u));
    assert(ring.readerCount[0] == 2u);
    assert(qcom_cam_ring_acquire_latest(&ring) == -1);

    /* Preview releases its ref: slot 0 stays READING for ZSL worker until second release */
    assert(qcom_cam_ring_release(&ring, 0u));
    assert(ring.state[0] == QCOM_CAM_SLOT_READING);
    assert(ring.readerCount[0] == 1u);
    assert(ring.activeReaders == 1u);

    /* SOF 2..7 while slot 0 is still pinned READING: slot 0 must NOT be overwritten */
    next = qcom_cam_ring_on_sof(&ring, 200ULL);
    assert(ring.writingSlot == 1);
    assert(next == 2);
    qcom_cam_ring_on_eof(&ring, 2000ULL, 500u, 256u, 3200u);
    next = qcom_cam_ring_on_sof(&ring, 300ULL);
    assert(ring.writingSlot == 2);
    assert(next == 3);
    qcom_cam_ring_on_eof(&ring, 2500ULL, 500u, 256u, 3200u);
    next = qcom_cam_ring_on_sof(&ring, 400ULL);
    assert(ring.writingSlot == 3);
    assert(next == 4);
    assert(ring.state[0] == QCOM_CAM_SLOT_READING);

    /* Final release frees slot 0 */
    assert(qcom_cam_ring_release(&ring, 0u));
    assert(ring.state[0] == QCOM_CAM_SLOT_FREE);
    assert(ring.readerCount[0] == 0u);
    assert(ring.activeReaders == 0u);
    assert(!qcom_cam_ring_release(&ring, kQcomCamRingSlots));
    assert(!qcom_cam_ring_pin_slot(&ring, 0u));

    /* Latest frame (slot 3) acquired */
    qcom_cam_ring_on_eof(&ring, 3000ULL, 600u, 512u, 3200u);
    acq = qcom_cam_ring_acquire_latest(&ring);
    assert(acq == 3);
    assert(ring.seq[3] == 4u);
    assert(ring.exp[3] == 600u);
}

void test_session_and_fps() {
    assert(qcom_cam_stride_raw10(4208u) == 5264u);
    assert(qcom_cam_frame_bytes_raw10(4208u, 3120u) == 5264u * 3120u);
    assert(qcom_cam_frame_bytes_raw10(4208u, 3120u) <= kQcomCamSlotBytesMax);
    assert(qcom_cam_frame_bytes_raw10(2592u, 1944u) <= kQcomCamSlotBytesFallback);

    const QcomCamSensorSpec *rear = qcom_cam_sensor_by_index(0u);
    assert(rear != nullptr);

    /* Select 13MP for high-res photo if Max slot bytes permits */
    uint32_t mPhoto = qcom_cam_select_mode(rear, 4032u, 3024u, 30000u, true, kQcomCamSlotBytesMax);
    assert(rear->modes[mPhoto].width == 4208u && rear->modes[mPhoto].height == 3120u);

    /* Under fallback slot bytes, 13MP is excluded and 2104x1560 is chosen */
    uint32_t mFallback = qcom_cam_select_mode(rear, 4032u, 3024u, 30000u, true, kQcomCamSlotBytesFallback);
    assert(rear->modes[mFallback].width == 2104u && rear->modes[mFallback].height == 1560u);

    /* High FPS (60/120fps) video selection */
    uint32_t m60 = qcom_cam_select_mode(rear, 1920u, 1080u, 60000u, false, kQcomCamSlotBytesMax);
    assert(rear->modes[m60].fps_milli >= 60000u);
    assert(rear->modes[m60].width >= 1920u);

    uint32_t m120 = qcom_cam_select_mode(rear, 1280u, 720u, 120000u, false, kQcomCamSlotBytesMax);
    assert(rear->modes[m120].fps_milli >= 120000u);

    /* Photo vs Video mode separation on OV13B10 */
    uint32_t mVid1080p30 = qcom_cam_select_mode(rear, 1920u, 1080u, 30000u, false, kQcomCamSlotBytesMax);
    assert(mVid1080p30 == 1u && rear->modes[mVid1080p30].width == 2104u && rear->modes[mVid1080p30].height == 1560u);
    uint32_t mVid1080p60 = qcom_cam_select_mode(rear, 1920u, 1080u, 60000u, false, kQcomCamSlotBytesMax);
    assert(mVid1080p60 == 1u && rear->modes[mVid1080p60].width == 2104u && rear->modes[mVid1080p60].height == 1560u);
    uint32_t mVid4k30 = qcom_cam_select_mode(rear, 3840u, 2160u, 30000u, false, kQcomCamSlotBytesMax);
    assert(mVid4k30 == 0u && rear->modes[mVid4k30].width == 4208u && rear->modes[mVid4k30].height == 3120u);
    uint32_t mPhoto12m = qcom_cam_select_mode(rear, 4208u, 3120u, 30000u, true, kQcomCamSlotBytesMax);
    assert(mPhoto12m == 0u && rear->modes[mPhoto12m].width == 4208u && rear->modes[mPhoto12m].height == 3120u);

    /* VTS scaling for lower target FPS (e.g., 24fps on a 30fps or 60fps mode) */
    const QcomCamMode *mode = &rear->modes[1];
    uint32_t vts60 = qcom_cam_vts_for_fps_milli(mode, 60000u);
    uint32_t vts30 = qcom_cam_vts_for_fps_milli(mode, 30000u);
    uint32_t vts24 = qcom_cam_vts_for_fps_milli(mode, 24000u);
    assert(vts60 == mode->frame_length_lines);
    assert(vts30 > vts60);
    assert(vts24 > vts30);
    /* Approximate 2x VTS for half FPS */
    assert(vts30 >= vts60 * 2u - 10u && vts30 <= vts60 * 2u + 10u);
}

void test_ae_control() {
    uint32_t exp = 800u, gain = 512u, vts = 0u;
    qcom_cam_clamp_exposure(1600u, 0u, 256u, 3968u, &exp, &gain, &vts);
    assert(vts == 1600u);
    assert(exp == 800u && gain == 512u);

    /* Clamps huge exposure below vts - 40 */
    exp = 5000u;
    gain = 9999u;
    vts = 1000u;
    qcom_cam_clamp_exposure(1600u, vts, 256u, 3968u, &exp, &gain, &vts);
    assert(vts == 1600u);
    assert(exp == 1560u);
    assert(gain == 3968u);

    /* Dark image increases exposure/gain; bright decreases */
    uint32_t nextExp = 0, nextGain = 0, nextVts = 0;
    assert(qcom_cam_ae_step(30u, 400u, 256u, 1600u, 1600u, 256u, 3968u, &nextExp, &nextGain, &nextVts));
    assert(nextExp > 400u || nextGain > 256u);

    assert(qcom_cam_ae_step(800u, 800u, 512u, 1600u, 1600u, 256u, 3968u, &nextExp, &nextGain, &nextVts));
    assert(nextExp * nextGain < 800u * 512u);

    /* Mid-range already converged */
    assert(!qcom_cam_ae_step(160u, 400u, 256u, 1600u, 1600u, 256u, 3968u, &nextExp, &nextGain, &nextVts));
}

struct MockI2c {
    bool sdaOut = true;
    bool sclOut = true;
    bool prevSda = true;
    bool prevScl = true;
    bool forceSdaLowDuringRecover = false;
    int recoverClks = 0;
    uint8_t mem[65536]{};
    enum State { IDLE, ADDR_W, REG_HI, REG_LO, DATA_W, DATA_R } state = IDLE;
    uint16_t curReg = 0;
    uint8_t shift = 0;
    int bitIdx = 0;
    bool ackPending = false;
    bool ackPhase = false;
    bool ackDriveLow = false;
    uint8_t expectedSlave8 = 0x6cu;
    uint32_t sleeps = 0;
};

static void mock_set_sda(void *ctx, bool high) {
    auto *m = static_cast<MockI2c *>(ctx);
    m->prevSda = m->sdaOut;
    m->sdaOut = high;
    if (m->sclOut && m->prevSda != high) {
        if (!high) {
            /* START or repeated START */
            m->state = MockI2c::ADDR_W;
            m->bitIdx = 0;
            m->shift = 0;
            m->ackPending = false;
            m->ackPhase = false;
            m->ackDriveLow = false;
        } else {
            /* STOP */
            m->state = MockI2c::IDLE;
            m->bitIdx = 0;
            m->ackPending = false;
            m->ackPhase = false;
            m->ackDriveLow = false;
        }
    }
}

static void mock_set_scl(void *ctx, bool high) {
    auto *m = static_cast<MockI2c *>(ctx);
    m->prevScl = m->sclOut;
    m->sclOut = high;
    if (!m->prevScl && high) {
        if (m->forceSdaLowDuringRecover && m->state == MockI2c::IDLE) {
            ++m->recoverClks;
            if (m->recoverClks >= 3) m->forceSdaLowDuringRecover = false;
            return;
        }
        if (m->ackPhase || m->state == MockI2c::IDLE) return;
        if (m->state != MockI2c::DATA_R) {
            m->shift = static_cast<uint8_t>((m->shift << 1) | (m->sdaOut ? 1u : 0u));
            ++m->bitIdx;
            if (m->bitIdx == 8) {
                bool ack = true;
                switch (m->state) {
                case MockI2c::ADDR_W:
                    if (m->shift == (m->expectedSlave8 & ~1u)) {
                        m->state = MockI2c::REG_HI;
                    } else if (m->shift == (m->expectedSlave8 | 1u)) {
                        m->state = MockI2c::DATA_R;
                    } else {
                        ack = false;
                        m->state = MockI2c::IDLE;
                    }
                    break;
                case MockI2c::REG_HI:
                    m->curReg = static_cast<uint16_t>(m->shift) << 8;
                    m->state = MockI2c::REG_LO;
                    break;
                case MockI2c::REG_LO:
                    m->curReg |= m->shift;
                    m->state = MockI2c::DATA_W;
                    break;
                case MockI2c::DATA_W:
                    m->mem[m->curReg++] = m->shift;
                    break;
                default:
                    ack = false;
                    break;
                }
                m->ackPending = true;
                m->ackDriveLow = ack;
                m->bitIdx = 0;
                m->shift = 0;
            }
        }
    } else if (m->prevScl && !high) {
        if (m->ackPhase) {
            m->ackPhase = false;
            m->ackDriveLow = false;
        } else if (m->ackPending) {
            m->ackPhase = true;
            m->ackPending = false;
        } else if (m->state == MockI2c::DATA_R) {
            ++m->bitIdx;
            if (m->bitIdx == 8) {
                ++m->curReg;
                m->ackPhase = true;
                m->ackDriveLow = false;
                m->bitIdx = 0;
            }
        }
    }
}

static bool mock_get_sda(void *ctx) {
    auto *m = static_cast<MockI2c *>(ctx);
    if (m->forceSdaLowDuringRecover) return false;
    if (m->ackPhase && m->ackDriveLow) return false;
    if (m->state == MockI2c::DATA_R && !m->ackPhase) {
        uint8_t val = m->mem[m->curReg];
        int bit = 7 - m->bitIdx;
        if (bit < 0) bit = 0;
        return ((val >> bit) & 1u) != 0;
    }
    return m->sdaOut;
}
static bool mock_get_scl(void *ctx) { (void)ctx; return true; }
static void mock_half_bit(void *ctx) { (void)ctx; }
static void mock_msleep(void *ctx, uint32_t ms) { static_cast<MockI2c *>(ctx)->sleeps += ms; }

void test_cci_protocol() {
    MockI2c mock{};
    mock.forceSdaLowDuringRecover = true;
    mock.mem[0x300au] = 0x56u;
    mock.mem[0x300bu] = 0x0du;
    mock.mem[0x300cu] = 0x43u;

    QcomCciOps ops = {
        &mock, mock_set_sda, mock_set_scl, mock_get_sda, mock_get_scl, mock_half_bit, mock_msleep
    };
    assert(qcom_cci_recover_idle(&ops));
    assert(mock.recoverClks >= 3);

    uint8_t id[3]{};
    uint32_t ack = 0;
    assert(qcom_cci_read_regs16(&ops, 0x6cu, 0x300au, id, 3u, &ack));
    assert(ack == 0xfu);
    assert(id[0] == 0x56u && id[1] == 0x0du && id[2] == 0x43u);

    /* NACK on wrong slave address */
    assert(!qcom_cci_read_regs16(&ops, 0x20u, 0x300au, id, 2u, &ack));
    assert(ack == 0u);
    assert(qcom_cci_probe_addr(&ops, 0x6cu));
    assert(!qcom_cci_probe_addr(&ops, 0x20u));

    /* 8-bit register & direct 2-byte VCM write/read helpers */
    assert(qcom_cci_write_reg8(&ops, 0x6cu, 0x05u, 0xa7u));
    uint8_t vcmWr[2]{0x12u, 0xcdu};
    mock.curReg = 0u;
    assert(qcom_cci_write_raw2(&ops, 0x6cu, vcmWr[0], vcmWr[1]));
    uint8_t vcmRd[2]{};
    mock.curReg = (static_cast<uint16_t>(vcmWr[0]) << 8) | vcmWr[1];
    mock.mem[mock.curReg] = 0x33u;
    mock.mem[mock.curReg + 1u] = 0x44u;
    assert(qcom_cci_read_raw2(&ops, 0x6cu, vcmRd));
    assert(vcmRd[0] == 0x33u && vcmRd[1] == 0x44u);
    assert(!qcom_cci_read_raw2(&ops, 0x20u, vcmRd));

    const QcomCamReg seq[] = {
        {0x0103u, 0x01u, 0u},
        {0x380eu, 0x0cu, 2u},
        {0x380fu, 0x80u, 0u},
    };
    assert(qcom_cci_write_table(&ops, 0x6cu, seq, 3u, nullptr));
    assert(mock.mem[0x0103u] == 0x01u);
    assert(mock.mem[0x380eu] == 0x0cu);
    assert(mock.mem[0x380fu] == 0x80u);
    assert(mock.sleeps == 7u); /* 5ms implicit for SW reset 0x0103 + 2ms explicit */
}

struct MockSmmu {
    uint32_t regs[0xd0000u / 4u]{};
};

static uint32_t mock_smmu_rd(void *ctx, unsigned off) {
    auto *s = static_cast<MockSmmu *>(ctx);
    assert((off & 3u) == 0 && off < sizeof(s->regs));
    return s->regs[off / 4u];
}

static void mock_smmu_wr(void *ctx, unsigned off, uint32_t val) {
    auto *s = static_cast<MockSmmu *>(ctx);
    assert((off & 3u) == 0 && off < sizeof(s->regs));
    s->regs[off / 4u] = val;
}

void test_smmu_bypass() {
    std::vector<uint32_t> backing(0xd0000u / 4u, 0u);
    MockSmmu dummy{};
    (void)dummy;
    QcomCamSmmuIo io = {
        backing.data(),
        [](void *c, unsigned o) -> uint32_t { return static_cast<uint32_t *>(c)[o / 4u]; },
        [](void *c, unsigned o, uint32_t v) { static_cast<uint32_t *>(c)[o / 4u] = v; }
    };
    /* IDR0: AArch64 S1 supported (bit 30), 16 groups; IDR1: 4 pages (code=1 -> 1<<(1+1)), 8 banks; IDR2: 40-bit widths (code 2) */
    io.wr(io.ctx, 0x20u, (1u << 30) | 16u);
    io.wr(io.ctx, 0x24u, (1u << 28) | 8u);
    io.wr(io.ctx, 0x28u, (1u << 12) | 0x222u);

    /* Occupy slot 0 with non-conflicting unrelated stream on bank 0 */
    io.wr(io.ctx, 0x800u, 0x80000000u | 0x0100u);
    io.wr(io.ctx, 0xc00u, 0u);

    QcomCamSmmuPlan p0 = qcom_cam_smmu_plan_bypass(&io, 0x0800u, 0x80000000ULL, 0x01000000ULL);
    assert(p0.error == nullptr);
    assert(p0.slot == 1u);
    assert(p0.bank == 7u);
    assert(qcom_cam_smmu_configure_bypass(&io, &p0, 0x0800u) == nullptr);

    /* Second SID shares bank 7 cleanly */
    QcomCamSmmuPlan p1 = qcom_cam_smmu_plan_bypass(&io, 0x0820u, 0x80000000ULL, 0x01000000ULL);
    assert(p1.error == nullptr);
    assert(p1.slot == 2u);
    assert(p1.bank_ready == 1);
    assert(qcom_cam_smmu_configure_bypass(&io, &p1, 0x0820u) == nullptr);

    /* Planning already configured SID detects reuse */
    QcomCamSmmuPlan pReuse = qcom_cam_smmu_plan_bypass(&io, 0x0800u, 0x80000000ULL, 0x01000000ULL);
    assert(pReuse.error == nullptr && pReuse.reuse == 1 && pReuse.slot == 1u);

    /* Clean detach clears newly allocated slots but leaves pre-existing reuse intact */
    qcom_cam_smmu_clear_bypass_slot(&io, &p0);
    assert(io.rd(io.ctx, 0x800u + 4u * p0.slot) == 0u);
    qcom_cam_smmu_clear_bypass_slot(&io, &p1);
    assert(io.rd(io.ctx, 0x800u + 4u * p1.slot) == 0u);

    /* DMA beyond 40 bits is rejected */
    QcomCamSmmuPlan pBad = qcom_cam_smmu_plan_bypass(&io, 0x0800u, 1ULL << 41, 4096ULL);
    assert(pBad.error != nullptr);
    (void)mock_smmu_rd;
    (void)mock_smmu_wr;
}

void test_zoom_controller() {
    QcomZoomState z{};
    qcom_zoom_init(&z, 1.0f, 8.0f);
    assert(z.currentZoom == 1.0f && z.targetZoom == 1.0f);

    qcom_zoom_set_target(&z, 12.0f);
    assert(z.targetZoom == 8.0f);
    qcom_zoom_set_target(&z, 0.2f);
    assert(z.targetZoom == 1.0f);

    qcom_zoom_set_target(&z, 2.0f);
    float prev = z.currentZoom;
    for (int i = 0; i < 20; ++i) {
        float cur = qcom_zoom_step(&z);
        assert(cur >= prev && cur <= 2.0f);
        prev = cur;
    }
    assert(z.currentZoom > 1.99f);

    uint32_t cx = 1u, cy = 1u, cw = 1u, ch = 1u;
    qcom_zoom_compute_crop(4208u, 3120u, 1920u, 1080u, 2.0f, &cx, &cy, &cw, &ch);
    assert((cx & 1u) == 0u && (cy & 1u) == 0u && (cw & 1u) == 0u && (ch & 1u) == 0u);
    assert(cw == 2104u && ch < 1200u && cx > 0u && cy > 0u);
}

static uint32_t synth_sharpness(uint16_t dacPos, uint16_t truePeak) {
    int32_t d = static_cast<int32_t>(dacPos) - static_cast<int32_t>(truePeak);
    int64_t val = 100000LL - static_cast<int64_t>(d) * static_cast<int64_t>(d);
    return val > 100LL ? static_cast<uint32_t>(val) : 100u;
}

void test_af_control() {
    QcomAfState af{};
    qcom_af_init(&af, 100u, 700u, 1023u);
    assert(af.curPos == 100u && qcom_af_apple_status(&af) == 0);

    const uint16_t truePeak = 388u;
    qcom_af_trigger(&af);
    assert(af.state == QCOM_AF_COARSE_SCAN && qcom_af_apple_status(&af) == 1);

    for (int f = 0; f < 64 && af.state != QCOM_AF_LOCKED; ++f) {
        uint16_t np = 0u;
        uint32_t metric = synth_sharpness(af.curPos, truePeak);
        (void)qcom_af_step(&af, metric, &np);
    }
    assert(af.state == QCOM_AF_LOCKED && qcom_af_apple_status(&af) == 4);
    int32_t err = static_cast<int32_t>(af.curPos) - static_cast<int32_t>(truePeak);
    assert(err >= -8 && err <= 8);

    /* Continuous scene change triggers rescan when sharp metric drops >30% for 6 frames */
    bool retriggered = false;
    for (int f = 0; f < 10; ++f) {
        uint16_t np = 0u;
        if (qcom_af_step(&af, 20000u, &np)) {
            retriggered = true;
            break;
        }
    }
    assert(retriggered && af.state == QCOM_AF_COARSE_SCAN);

    /* Lock & manual override */
    qcom_af_set_locked(&af, true);
    uint16_t dummyPos = 0u;
    assert(!qcom_af_step(&af, 1000u, &dummyPos));
    uint16_t man = qcom_af_set_manual(&af, 0.5f);
    assert(man == 400u && qcom_af_lens_position(&af) > 0.49f && qcom_af_lens_position(&af) < 0.51f);
}

void test_zsl_ring() {
    QcomZslRing z{};
    qcom_zsl_init(&z, 99u);
    assert(z.cap == QCOM_ZSL_MAX_CAP);
    assert(z.count == 0u);

    if (QCOM_ZSL_MAX_CAP > 0u) {
        QcomZslEntry e1{};
        e1.slotIdx = 2u;
        e1.seq = 10u;
        e1.aeStable = false;
        uint32_t ev = 999u;
        assert(!qcom_zsl_push(&z, &e1, &ev));
        assert(z.count == 1u);

        QcomZslEntry picked{};
        assert(qcom_zsl_pick_best(&z, 0u, &picked));
        assert(picked.slotIdx == 2u && picked.seq == 10u);
        assert(!qcom_zsl_pick_best(&z, 10u, &picked));

        QcomZslEntry e2{};
        e2.slotIdx = 3u;
        e2.seq = 11u;
        e2.aeStable = true;
        bool evicted = qcom_zsl_push(&z, &e2, &ev);
        if (QCOM_ZSL_MAX_CAP == 1u) {
            assert(evicted && ev == 2u);
        }
        assert(qcom_zsl_pick_best(&z, 10u, &picked));
        assert(picked.slotIdx == 3u && picked.seq == 11u && picked.aeStable);

        uint32_t drained[8]{};
        uint32_t n = qcom_zsl_clear(&z, drained, 8u);
        assert(n == z.cap && z.count == 0u);
        assert(drained[n - 1u] == 3u);
    }

    /* Multi-entry ring behavior (synthetic cap=2 test verifying aeStable preference) */
    QcomZslRing z2{};
    z2.cap = 2u;
    z2.head = 0u;
    z2.count = 0u;
    QcomZslEntry entries[2]{};
    if (sizeof(z2.entries) / sizeof(z2.entries[0]) >= 2u) {
        entries[0].slotIdx = 0u; entries[0].seq = 5u; entries[0].aeStable = true;
        entries[1].slotIdx = 1u; entries[1].seq = 6u; entries[1].aeStable = false;
        uint32_t ev = 0u;
        assert(!qcom_zsl_push(&z2, &entries[0], &ev));
        assert(!qcom_zsl_push(&z2, &entries[1], &ev));
        QcomZslEntry picked{};
        assert(qcom_zsl_pick_best(&z2, 0u, &picked));
        assert(picked.slotIdx == 0u && picked.seq == 5u);
    }
}

void test_ring_p0_safety() {
    QcomCamRing ring{};
    qcom_cam_ring_reset(&ring);
    const uint32_t g1 = ring.generation;
    assert(g1 >= 1u);

    /* P0-2: Slot 0 is PENDING immediately after reset and cannot be pinned or acquired. */
    assert(ring.state[0] == QCOM_CAM_SLOT_PENDING);
    assert(!qcom_cam_ring_pin_slot_gen(&ring, 0u, g1));
    assert(qcom_cam_ring_acquire_latest(&ring) == -1);

    /* SOF timestamp accuracy: frame 1 gets SOF1, frame 2 gets SOF2, frame 3 gets SOF3. */
    int32_t p1 = qcom_cam_ring_on_sof(&ring, 111ULL);
    assert(ring.writingSlot == 0 && p1 == 1);
    assert(ring.state[1] == QCOM_CAM_SLOT_PENDING);
    assert(!qcom_cam_ring_pin_slot_gen(&ring, 1u, g1));
    qcom_cam_ring_on_eof(&ring, 9000ULL, 500u, 256u, 3200u);
    assert(ring.state[0] == QCOM_CAM_SLOT_READY);
    assert(ring.ts[0] == 111ULL);

    int32_t p2 = qcom_cam_ring_on_sof(&ring, 222ULL);
    assert(ring.writingSlot == 1 && p2 == 2);
    assert(ring.state[2] == QCOM_CAM_SLOT_PENDING);
    assert(!qcom_cam_ring_pin_slot_gen(&ring, 2u, g1));
    qcom_cam_ring_on_eof(&ring, 9100ULL, 500u, 256u, 3200u);
    assert(ring.state[1] == QCOM_CAM_SLOT_READY);
    assert(ring.ts[1] == 222ULL);

    int32_t p3 = qcom_cam_ring_on_sof(&ring, 333ULL);
    assert(ring.writingSlot == 2 && p3 == 3);
    qcom_cam_ring_on_eof(&ring, 9200ULL, 500u, 256u, 3200u);
    assert(ring.state[2] == QCOM_CAM_SLOT_READY);
    assert(ring.ts[2] == 333ULL);

    /* P0-1: Pin max readers (kQcomCamRingSlots - 2 = 3 distinct slots). */
    assert(QCOM_CAM_MAX_READERS == 3u);
    assert(qcom_cam_ring_pin_slot_gen(&ring, 0u, g1));
    assert(qcom_cam_ring_pin_slot_gen(&ring, 1u, g1));
    assert(qcom_cam_ring_pin_slot_gen(&ring, 2u, g1));
    assert(ring.activeReaders == 3u);

    /* Already-pinned slot accepts additional refcount without increasing activeReaders. */
    assert(qcom_cam_ring_pin_slot_gen(&ring, 0u, g1));
    assert(ring.readerCount[0] == 2u && ring.activeReaders == 3u);
    assert(qcom_cam_ring_release_gen(&ring, 0u, g1));
    assert(ring.readerCount[0] == 1u && ring.activeReaders == 3u);

    /* Run 20 SOF/EOF cycles while 3 slots are READING: NONE may be overwritten, 4th acquire fails. */
    for (int i = 0; i < 20; ++i) {
        int32_t pk = qcom_cam_ring_on_sof(&ring, 1000ULL + (uint64_t)i);
        assert(pk != 0 && pk != 1 && pk != 2);
        assert(ring.writingSlot != 0 && ring.writingSlot != 1 && ring.writingSlot != 2);
        qcom_cam_ring_on_eof(&ring, 20000ULL + (uint64_t)i, 500u, 256u, 3200u);
        assert(ring.state[0] == QCOM_CAM_SLOT_READING && ring.readerCount[0] == 1u);
        assert(ring.state[1] == QCOM_CAM_SLOT_READING && ring.readerCount[1] == 1u);
        assert(ring.state[2] == QCOM_CAM_SLOT_READING && ring.readerCount[2] == 1u);
        assert(ring.activeReaders == 3u);
        assert(qcom_cam_ring_acquire_latest(&ring) == -1);
    }
    /* Release all 3 readers cleanly -> zero leaked activeReaders. */
    assert(qcom_cam_ring_release_gen(&ring, 0u, g1));
    assert(qcom_cam_ring_release_gen(&ring, 1u, g1));
    assert(qcom_cam_ring_release_gen(&ring, 2u, g1));
    assert(ring.activeReaders == 0u);

    /* P0-6: Stale generation pin/release must be rejected without touching new generation. */
    qcom_cam_ring_reset(&ring);
    const uint32_t g2 = ring.generation;
    assert(g2 == g1 + 1u);
    assert(qcom_cam_ring_on_sof(&ring, 500ULL) == 1);
    qcom_cam_ring_on_eof(&ring, 5000ULL, 500u, 256u, 3200u);
    assert(qcom_cam_ring_acquire_latest(&ring) == 0);
    assert(ring.state[0] == QCOM_CAM_SLOT_READING && ring.readerCount[0] == 1u);
    assert(!qcom_cam_ring_release_gen(&ring, 0u, g1));
    assert(!qcom_cam_ring_pin_slot_gen(&ring, 0u, g1));
    assert(ring.state[0] == QCOM_CAM_SLOT_READING && ring.readerCount[0] == 1u);
    assert(ring.activeReaders == 1u);
    assert(qcom_cam_ring_release_gen(&ring, 0u, g2));
    assert(ring.state[0] == QCOM_CAM_SLOT_FREE && ring.activeReaders == 0u);
}

}  // namespace

int main() {
    test_ring_state_machine();
    test_ring_p0_safety();
    test_zsl_ring();
    test_session_and_fps();
    test_ae_control();
    test_cci_protocol();
    test_smmu_bypass();
    test_zoom_controller();
    test_af_control();
    printf("PASS test_camera_core\n");
    return 0;
}
