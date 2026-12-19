/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure C11 userspace IOKit client opening QcomCamera zero-copy DMA ring & scalar controls. */

#include "QCamIokitClient.h"
#include "QcomCameraAbi.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static os_log_t gOsLog = NULL;
static pthread_mutex_t gIoLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gLogLock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic io_connect_t gConn = MACH_PORT_NULL;
static uint8_t *gRingPtrs[kQcomCamRingSlots];
static mach_vm_size_t gRingSizes[kQcomCamRingSlots];
static int gEnvKlog = -1;

static void ensure_log_handle(void) {
    if (!gOsLog) {
        gOsLog = os_log_create("org.veloxnu.qcom.camera", "bridge");
    }
    if (gEnvKlog < 0) {
        const char *v = getenv("QCAM_KLOG");
        gEnvKlog = (v && v[0] == '1') ? 1 : 0;
    }
}

static bool ensure_open_locked(int maxWaitMs) {
    ensure_log_handle();
    if (atomic_load_explicit(&gConn, memory_order_acquire) != MACH_PORT_NULL) return true;

    const int stepMs = 200;
    int waited = 0;
    while (waited <= maxWaitMs) {
        CFMutableDictionaryRef match = IOServiceMatching(kQcomCamServiceName);
        if (match) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
            if (svc != IO_OBJECT_NULL) {
                io_connect_t c = MACH_PORT_NULL;
                kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
                IOObjectRelease(svc);
                if (kr == KERN_SUCCESS && c != MACH_PORT_NULL) {
                    bool mappedOk = true;
                    for (uint32_t i = 0; i < kQcomCamRingSlots; ++i) {
                        mach_vm_address_t addr = 0;
                        mach_vm_size_t sz = 0;
                        kr = IOConnectMapMemory(c, i, mach_task_self(), &addr, &sz, kIOMapAnywhere);
                        if (kr != KERN_SUCCESS || addr == 0 || sz < kQcomCamSlotBytesFallback) {
                            mappedOk = false;
                            break;
                        }
                        gRingPtrs[i] = (uint8_t *)(uintptr_t)addr;
                        gRingSizes[i] = sz;
                    }
                    if (mappedOk) {
                        atomic_store_explicit(&gConn, c, memory_order_release);
                        qcam_klog("IOKIT_OPEN ok slots=%u", kQcomCamRingSlots);
                        return true;
                    }
                    IOServiceClose(c);
                } else if (gOsLog) {
                    os_log_error(gOsLog, "QcomCamera IOServiceOpen failed kr=0x%x", kr);
                }
            }
        }
        if (waited >= maxWaitMs) break;
        usleep((useconds_t)stepMs * 1000u);
        waited += stepMs;
    }
    if (gOsLog) {
        os_log_error(gOsLog, "QcomCamera service unavailable");
    }
    return false;
}

static kern_return_t call_scalar(uint32_t sel,
                                 const uint64_t *in,
                                 uint32_t inCnt,
                                 uint64_t *out,
                                 uint32_t *outCnt) {
    io_connect_t c = atomic_load_explicit(&gConn, memory_order_acquire);
    if (c == MACH_PORT_NULL) {
        pthread_mutex_lock(&gIoLock);
        if (!ensure_open_locked(500)) {
            pthread_mutex_unlock(&gIoLock);
            return kIOReturnNotReady;
        }
        c = atomic_load_explicit(&gConn, memory_order_acquire);
        pthread_mutex_unlock(&gIoLock);
    }
    return IOConnectCallScalarMethod(c, sel, in, inCnt, out, outCnt);
}

static void emit_log_msg(const char *msg, bool sendKlog) {
    pthread_mutex_lock(&gLogLock);
    ensure_log_handle();
    if (gOsLog) {
        os_log(gOsLog, "%{public}s", msg);
    }
    io_connect_t c = (sendKlog || gEnvKlog == 1)
        ? atomic_load_explicit(&gConn, memory_order_acquire)
        : MACH_PORT_NULL;
    if (c != MACH_PORT_NULL) {
        char buf[240];
        size_t n = strnlen(msg, sizeof(buf) - 1);
        memcpy(buf, msg, n);
        buf[n] = '\0';
        IOConnectCallStructMethod(c, kQcomCamSelLog, buf, n + 1, NULL, NULL);
    }
    pthread_mutex_unlock(&gLogLock);
}

void qcam_log(const char *fmt, ...) {
    char msg[236];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    emit_log_msg(msg, false);
}

void qcam_klog(const char *fmt, ...) {
    char msg[236];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    emit_log_msg(msg, true);
}

void qcam_iokit_log_raw(const char *msg) {
    io_connect_t c = atomic_load_explicit(&gConn, memory_order_acquire);
    if (!msg || c == MACH_PORT_NULL) return;
    char buf[240];
    size_t n = strnlen(msg, sizeof(buf) - 1);
    memcpy(buf, msg, n);
    buf[n] = '\0';
    IOConnectCallStructMethod(c, kQcomCamSelLog, buf, n + 1, NULL, NULL);
}

bool qcam_iokit_open(int maxWaitMs) {
    pthread_mutex_lock(&gIoLock);
    bool ok = ensure_open_locked(maxWaitMs);
    pthread_mutex_unlock(&gIoLock);
    return ok;
}

bool qcam_iokit_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[10]) {
    uint64_t in[2] = {sensorIdx, modeIdx};
    uint32_t outCnt = 10u;
    kern_return_t kr = call_scalar(kQcomCamSelStart, in, 2u, out, &outCnt);
    if (kr == KERN_SUCCESS && outCnt == 9u) {
        out[9] = 0u;
        return true;
    }
    return kr == KERN_SUCCESS && outCnt >= 10u;
}

bool qcam_iokit_stop(void) {
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelStop, NULL, 0u, NULL, &outCnt) == KERN_SUCCESS;
}

int qcam_iokit_acquire_ex(uint32_t timeoutMs, uint32_t flags, uint64_t out[8]) {
    uint64_t in[2] = {timeoutMs, flags};
    uint32_t outCnt = 8u;
    kern_return_t kr = call_scalar(kQcomCamSelAcquireFrame, in, 2u, out, &outCnt);
    if (kr == KERN_SUCCESS && outCnt >= 8u) return 0;
    if (kr == kIOReturnTimeout) return 1;
    return -1;
}

int qcam_iokit_acquire(uint32_t timeoutMs, uint64_t out[8]) {
    return qcam_iokit_acquire_ex(timeoutMs, 0u, out);
}

bool qcam_iokit_pin_slot_gen(uint32_t slotIdx, uint32_t generation) {
    uint64_t in[2] = {slotIdx, generation};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelPinSlot, in, 2u, NULL, &outCnt) == KERN_SUCCESS;
}

bool qcam_iokit_pin_slot(uint32_t slotIdx) {
    return qcam_iokit_pin_slot_gen(slotIdx, 0u);
}

bool qcam_iokit_release_gen(uint32_t slotIdx, uint32_t generation) {
    uint64_t in[2] = {slotIdx, generation};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelReleaseFrame, in, 2u, NULL, &outCnt) == KERN_SUCCESS;
}

bool qcam_iokit_release(uint32_t slotIdx) {
    return qcam_iokit_release_gen(slotIdx, 0u);
}

bool qcam_iokit_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines) {
    uint64_t in[3] = {expLines, gain, frameLines};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelSetExposure, in, 3u, NULL, &outCnt) == KERN_SUCCESS;
}

bool qcam_iokit_set_focus(uint32_t sensorIdx, uint32_t position) {
    uint64_t in[2] = {sensorIdx, position};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelSetFocus, in, 2u, NULL, &outCnt) == KERN_SUCCESS;
}

bool qcam_iokit_set_flash(uint32_t sensorIdx, uint32_t mode, uint32_t currentMa, uint32_t durationMs) {
    uint64_t in[4] = {sensorIdx, mode, currentMa, durationMs};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelSetFlash, in, 4u, NULL, &outCnt) == KERN_SUCCESS;
}

bool qcam_iokit_get_status(uint64_t out[8]) {
    uint32_t outCnt = 8u;
    kern_return_t kr = call_scalar(kQcomCamSelGetStatus, NULL, 0u, out, &outCnt);
    return kr == KERN_SUCCESS && outCnt >= 8u;
}

uint8_t *qcam_iokit_slot_ptr(uint32_t slotIdx, size_t *outSize) {
    if (slotIdx >= kQcomCamRingSlots) return NULL;
    if (atomic_load_explicit(&gConn, memory_order_acquire) == MACH_PORT_NULL) {
        pthread_mutex_lock(&gIoLock);
        (void)ensure_open_locked(0);
        pthread_mutex_unlock(&gIoLock);
    }
    if (outSize) *outSize = (size_t)gRingSizes[slotIdx];
    return gRingPtrs[slotIdx];
}
