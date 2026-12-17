/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Kernel entry point dispatching to SoC camera platform worker thread. */

#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

#include "QcomCamera.h"

extern "C" void qcom_sm8650_run_worker(uint32_t bootMode);

namespace {
uint32_t gCamStarted = 0;
uint32_t gCamMode = 0;

void cameraWorkerEntry(void *, wait_result_t) {
    qcom_sm8650_run_worker(gCamMode);
}
}  // namespace

extern "C" void qcom_camera_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("cam", &mode, sizeof(mode)) || !mode) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gCamStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    gCamMode = mode;
    thread_t th = nullptr;
    if (kernel_thread_start(cameraWorkerEntry, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        qcom_camera_stats[2] = static_cast<uint32_t>(QCOM_CAM_ERR_NOT_READY);
    }
}
