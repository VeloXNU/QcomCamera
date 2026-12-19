/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef QCOM_CAMERA_CMCAPTURE_PROFILE_H
#define QCOM_CAMERA_CMCAPTURE_PROFILE_H

#include <CoreVideo/CoreVideo.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QCamHookDescriptor {
    const char *name;
    const char *className;
    const char *selName;
    bool isClassMethod;
    uint8_t minIos;
    uint8_t maxIos;
    bool optional;
    IMP replacement;
    IMP *origOut;
} QCamHookDescriptor;

uint8_t qcam_detect_ios_major(void);
size_t qcam_install_hook_table(const QCamHookDescriptor *table, size_t count, uint8_t iosMajor);

/* Shared 64-byte aligned IOSurface-backed CVPixelBufferPool helper (metal2adreno zero-shadow compliant). */
CVPixelBufferPoolRef qcam_create_64b_pool(uint32_t w, uint32_t h, OSType pf);
CVPixelBufferRef qcam_acquire_pooled_surface(CVPixelBufferPoolRef *poolPtr,
                                             uint32_t *cachedW,
                                             uint32_t *cachedH,
                                             uint32_t w,
                                             uint32_t h,
                                             OSType pf);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_CAMERA_CMCAPTURE_PROFILE_H */
