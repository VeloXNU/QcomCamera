/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_IOKIT_CLIENT_H
#define QCOM_CAMERA_IOKIT_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool qcam_iokit_open(int maxWaitMs);
bool qcam_iokit_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[10]);
bool qcam_iokit_stop(void);
/* Returns 0 on frame, 1 on timeout, -1 on stream stopped / error. */
int qcam_iokit_acquire(uint32_t timeoutMs, uint64_t out[8]);
int qcam_iokit_acquire_ex(uint32_t timeoutMs, uint32_t flags, uint64_t out[8]);
bool qcam_iokit_pin_slot(uint32_t slotIdx);
bool qcam_iokit_pin_slot_gen(uint32_t slotIdx, uint32_t generation);
bool qcam_iokit_release(uint32_t slotIdx);
bool qcam_iokit_release_gen(uint32_t slotIdx, uint32_t generation);
bool qcam_iokit_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines);
bool qcam_iokit_set_focus(uint32_t sensorIdx, uint32_t position);
bool qcam_iokit_set_flash(uint32_t sensorIdx, uint32_t mode, uint32_t currentMa, uint32_t durationMs);
bool qcam_iokit_get_status(uint64_t out[8]);
uint8_t *qcam_iokit_slot_ptr(uint32_t slotIdx, size_t *outSize);
void qcam_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void qcam_klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void qcam_iokit_log_raw(const char *msg);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_IOKIT_CLIENT_H */
