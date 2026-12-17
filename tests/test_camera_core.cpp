/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "AeAwbControl.h"
#include "CameraRing.h"
#include "CameraSession.h"
#include "CciProtocol.h"
#include "QcomCamSmmu.h"
#include "SensorRegistry.h"

namespace {

void test_ring_state_machine() {
    QcomCamRing ring{};
    qcom_cam_ring_reset(&ring);
    assert(ring.writingSlot == -1);
    assert(ring.pendingSlot == 0);

    /* SOF 1: promote pending=0 -> writing=0, pick next=1 */
    int32_t next = qcom_cam_ring_on_sof(&ring);
    assert(ring.writingSlot == 0);
    assert(ring.state[0] == QCOM_CAM_SLOT_WRITING);
    assert(next == 1);

    /* EOF 1: complete slot 0 */
    qcom_cam_ring_on_eof(&ring, 1000ULL, 500u, 256u, 3200u);
    assert(ring.framesDone == 1u);
    assert(ring.state[0] == QCOM_CAM_SLOT_READY);
    assert(ring.seq[0] == 1u);

    /* Consumer acquires slot 0 */
    int32_t acq = qcom_cam_ring_acquire_latest(&ring);
    assert(acq == 0);
    assert(ring.state[0] == QCOM_CAM_SLOT_READING);
    assert(ring.activeReaders == 1u);
    assert(qcom_cam_ring_acquire_latest(&ring) == -1);

    /* SOF 2 & 3 while slot 0 is still READING: slot 0 must NOT be overwritten */
    next = qcom_cam_ring_on_sof(&ring);
    assert(ring.writingSlot == 1);
    assert(next == 2);
    qcom_cam_ring_on_eof(&ring, 2000ULL, 500u, 256u, 3200u);
    next = qcom_cam_ring_on_sof(&ring);
    assert(ring.writingSlot == 2);
    /* Only slots 1 (READY) and 0 (READING) exist; pick must avoid slot 0 */
    assert(next == 1);
    assert(ring.state[0] == QCOM_CAM_SLOT_READING);

    /* Release slot 0 */
    assert(qcom_cam_ring_release(&ring, 0u));
    assert(ring.state[0] == QCOM_CAM_SLOT_FREE);
    assert(ring.activeReaders == 0u);
    assert(!qcom_cam_ring_release(&ring, kQcomCamRingSlots));

    /* Latest frame (slot 2) acquired */
    qcom_cam_ring_on_eof(&ring, 3000ULL, 600u, 512u, 3200u);
    acq = qcom_cam_ring_acquire_latest(&ring);
    assert(acq == 2);
    assert(ring.seq[2] == 3u);
    assert(ring.exp[2] == 600u);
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

}  // namespace

int main() {
    test_ring_state_machine();
    test_session_and_fps();
    test_ae_control();
    test_cci_protocol();
    test_smmu_bypass();
    printf("PASS test_camera_core\n");
    return 0;
}
