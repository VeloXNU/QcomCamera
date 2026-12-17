/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userspace IOKit client opening QcomCamera zero-copy DMA ring & scalar controls. */

#include "QCamIokitClient.h"
#include "QcomCameraAbi.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <os/log.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace {

static os_log_t gOsLog = nullptr;
static pthread_mutex_t gIoLock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t gConn = MACH_PORT_NULL;
static uint8_t *gRingPtrs[kQcomCamRingSlots] = {nullptr, nullptr, nullptr};
static mach_vm_size_t gRingSizes[kQcomCamRingSlots] = {0, 0, 0};

static void ensure_log_handle(void) {
    if (!gOsLog) {
        gOsLog = os_log_create("org.veloxnu.qcom.camera", "bridge");
    }
}

static void qcam_log_locked(const char *msg) {
    ensure_log_handle();
    if (gOsLog) {
        os_log(gOsLog, "%{public}s", msg);
    }
    if (gConn != MACH_PORT_NULL) {
        char buf[240];
        size_t n = strnlen(msg, sizeof(buf) - 1);
        memcpy(buf, msg, n);
        buf[n] = '\0';
        IOConnectCallStructMethod(gConn, kQcomCamSelLog, buf, n + 1, nullptr, nullptr);
    }
}

static bool ensure_open_locked(int maxWaitMs) {
    ensure_log_handle();
    if (gConn != MACH_PORT_NULL) return true;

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
                        gRingPtrs[i] = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(addr));
                        gRingSizes[i] = sz;
                    }
                    if (mappedOk) {
                        gConn = c;
                        qcam_log_locked("IOKIT_OPEN ok");
                        return true;
                    }
                    IOServiceClose(c);
                } else if (gOsLog) {
                    os_log_error(gOsLog, "QcomCamera IOServiceOpen failed kr=0x%x", kr);
                }
            }
        }
        if (waited >= maxWaitMs) break;
        usleep(static_cast<useconds_t>(stepMs) * 1000u);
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
    pthread_mutex_lock(&gIoLock);
    if (!ensure_open_locked(500)) {
        pthread_mutex_unlock(&gIoLock);
        return kIOReturnNotReady;
    }
    kern_return_t kr = IOConnectCallScalarMethod(gConn, sel, in, inCnt, out, outCnt);
    pthread_mutex_unlock(&gIoLock);
    return kr;
}

}  // namespace

extern "C" void qcam_log(const char *fmt, ...) {
    char msg[236];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&gIoLock);
    qcam_log_locked(msg);
    pthread_mutex_unlock(&gIoLock);
}

extern "C" void qcam_iokit_log_raw(const char *msg) {
    if (!msg || gConn == MACH_PORT_NULL) return;
    char buf[240];
    size_t n = strnlen(msg, sizeof(buf) - 1);
    memcpy(buf, msg, n);
    buf[n] = '\0';
    IOConnectCallStructMethod(gConn, kQcomCamSelLog, buf, n + 1, nullptr, nullptr);
}

extern "C" bool qcam_iokit_open(int maxWaitMs) {
    pthread_mutex_lock(&gIoLock);
    bool ok = ensure_open_locked(maxWaitMs);
    pthread_mutex_unlock(&gIoLock);
    return ok;
}

extern "C" bool qcam_iokit_start(uint32_t sensorIdx, uint32_t modeIdx, uint64_t out[9]) {
    uint64_t in[2] = {sensorIdx, modeIdx};
    uint32_t outCnt = 9u;
    kern_return_t kr = call_scalar(kQcomCamSelStart, in, 2u, out, &outCnt);
    return kr == KERN_SUCCESS && outCnt >= 9u;
}

extern "C" bool qcam_iokit_stop(void) {
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelStop, nullptr, 0u, nullptr, &outCnt) == KERN_SUCCESS;
}

extern "C" int qcam_iokit_acquire(uint32_t timeoutMs, uint64_t out[8]) {
    uint64_t in[1] = {timeoutMs};
    uint32_t outCnt = 8u;
    kern_return_t kr = call_scalar(kQcomCamSelAcquireFrame, in, 1u, out, &outCnt);
    if (kr == KERN_SUCCESS && outCnt >= 8u) return 0;
    if (kr == kIOReturnTimeout) return 1;
    return -1;
}

extern "C" bool qcam_iokit_release(uint32_t slotIdx) {
    uint64_t in[1] = {slotIdx};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelReleaseFrame, in, 1u, nullptr, &outCnt) == KERN_SUCCESS;
}

extern "C" bool qcam_iokit_set_exposure(uint32_t expLines, uint32_t gain, uint32_t frameLines) {
    uint64_t in[3] = {expLines, gain, frameLines};
    uint32_t outCnt = 0u;
    return call_scalar(kQcomCamSelSetExposure, in, 3u, nullptr, &outCnt) == KERN_SUCCESS;
}

extern "C" bool qcam_iokit_get_status(uint64_t out[8]) {
    uint32_t outCnt = 8u;
    kern_return_t kr = call_scalar(kQcomCamSelGetStatus, nullptr, 0u, out, &outCnt);
    return kr == KERN_SUCCESS && outCnt >= 8u;
}

extern "C" uint8_t *qcam_iokit_slot_ptr(uint32_t slotIdx, size_t *outSize) {
    if (slotIdx >= kQcomCamRingSlots) return nullptr;
    pthread_mutex_lock(&gIoLock);
    uint8_t *p = gRingPtrs[slotIdx];
    mach_vm_size_t sz = gRingSizes[slotIdx];
    pthread_mutex_unlock(&gIoLock);
    if (outSize) *outSize = static_cast<size_t>(sz);
    return p;
}
