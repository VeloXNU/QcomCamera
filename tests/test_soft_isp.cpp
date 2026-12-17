/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <vector>

#include "CameraSession.h"
#include "QcomCameraIsp.h"

namespace {

void pack_raw10_gradient(uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride,
                         uint16_t rVal, uint16_t gVal, uint16_t bVal) {
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *row = buf + (size_t)y * stride;
        for (uint32_t x = 0; x < w; x += 4u) {
            uint16_t p[4]{};
            for (uint32_t k = 0; k < 4u; ++k) {
                uint32_t xx = x + k;
                /* BGGR Bayer pattern */
                if ((y & 1u) == 0u) {
                    p[k] = ((xx & 1u) == 0u) ? bVal : gVal;
                } else {
                    p[k] = ((xx & 1u) == 0u) ? gVal : rVal;
                }
                p[k] = (uint16_t)(p[k] + ((xx + y) & 0x1fu));
                if (p[k] > 1023u) p[k] = 1023u;
            }
            size_t bi = (x / 4u) * 5u;
            row[bi + 0] = (uint8_t)(p[0] >> 2);
            row[bi + 1] = (uint8_t)(p[1] >> 2);
            row[bi + 2] = (uint8_t)(p[2] >> 2);
            row[bi + 3] = (uint8_t)(p[3] >> 2);
            row[bi + 4] = (uint8_t)(((p[0] & 3u) << 0) |
                                    ((p[1] & 3u) << 2) |
                                    ((p[2] & 3u) << 4) |
                                    ((p[3] & 3u) << 6));
        }
    }
}

}  // namespace

int main() {
    uint32_t cx = 0, cy = 0, cw = 0, ch = 0;
    /* 4208x3120 (wider than 4:3) -> crops slightly horizontally to 4160x3120 */
    qcom_isp_compute_aspect_crop(4208u, 3120u, 1920u, 1440u, &cx, &cy, &cw, &ch);
    assert(cy == 0u && ch == 3120u && cw <= 4208u && cw >= 4158u);
    assert((cx & 1u) == 0u && (cy & 1u) == 0u);

    /* 16:9 output from 4:3 sensor -> crops vertically */
    qcom_isp_compute_aspect_crop(1920u, 1440u, 1920u, 1080u, &cx, &cy, &cw, &ch);
    assert(cx == 0u && cw == 1920u && ch == 1080u && cy == 180u);

    /* Square crop from 4:3 -> crops horizontally */
    qcom_isp_compute_aspect_crop(1920u, 1440u, 1080u, 1080u, &cx, &cy, &cw, &ch);
    assert(cy == 0u && ch == 1440u && cw == 1440u && cx == 240u);

    const uint32_t srcW = 320u, srcH = 240u;
    const uint32_t stride = qcom_cam_stride_raw10(srcW);
    std::vector<uint8_t> raw(stride * srcH, 0u);
    pack_raw10_gradient(raw.data(), srcW, srcH, stride, 280u, 440u, 220u);

    QcomIspState st{};
    qcom_isp_init(&st);
    assert(st.initialized);

    qcom_isp_update_stats_raw10(raw.data(), srcW, srcH, stride, 0u, 64u, &st);
    assert(st.avgGreen10 > 200u);
    assert(st.rGain > 0.5f && st.bGain > 0.5f);

    const uint32_t dstW = 160u, dstH = 120u;
    std::vector<uint8_t> yPlane(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 0u);

    qcom_isp_process_nv12(raw.data(), srcW, srcH, stride, 0u, 64u,
                          yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st, false);
    uint64_t ySum = 0;
    for (uint8_t v : yPlane) ySum += v;
    assert(ySum > (uint64_t)dstW * dstH * 30u);

    std::vector<uint8_t> yPlaneHq(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlaneHq(dstW * (dstH / 2u), 0u);
    qcom_isp_process_nv12(raw.data(), srcW, srcH, stride, 0u, 64u,
                          yPlaneHq.data(), dstW, uvPlaneHq.data(), dstW, dstW, dstH, &st, true);
    uint64_t yHqSum = 0;
    for (uint8_t v : yPlaneHq) yHqSum += v;
    assert(yHqSum > (uint64_t)dstW * dstH * 30u);

    std::vector<uint8_t> bgra(dstW * 4u * dstH, 0u);
    qcom_isp_process_bgra(raw.data(), srcW, srcH, stride, 0u, 64u,
                          bgra.data(), dstW * 4u, dstW, dstH, &st);
    for (size_t i = 0; i < (size_t)dstW * dstH; ++i) {
        assert(bgra[i * 4u + 3u] == 255u);
    }

    uint32_t outExp = 0, outGain = 0, outVts = 0;
    (void)qcom_isp_ae_update(&st, 800u, 512u, 1600u, 1600u, 256u, 3968u, &outExp, &outGain, &outVts);

    printf("PASS test_soft_isp\n");
    return 0;
}
