/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* IOKit IOService + IOUserClient exposing QcomCamera zero-copy DMA ring & controls to cameracaptured. */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <stdint.h>
#include <string.h>

#include "QcomCameraAbi.h"

class QcomCamera : public IOService {
    OSDeclareDefaultStructors(QcomCamera)
public:
    bool publishService() {
        setProperty("NativeSandboxGrantProcess", "cameracaptured,mediaserverd");
        setProperty("IOUserClientClass", kQcomCamUserClientClass);
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(QcomCamera, IOService)

class QcomCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(QcomCameraUserClient)
public:
    bool start(IOService *provider) override {
        if (!OSDynamicCast(QcomCamera, provider) || !IOUserClient::start(provider)) return false;
        qcom_cam_uc_open();
        return true;
    }

    IOReturn clientClose() override {
        qcom_cam_uc_close();
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = qcom_cam_uc_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector,
                            IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch,
                            OSObject *target,
                            void *reference) override {
        (void)dispatch;
        (void)target;
        (void)reference;
        if (!args) return kIOReturnBadArgument;

        switch (selector) {
        case kQcomCamSelStart: {
            if (args->scalarInputCount < 2 || args->scalarOutputCount < 9) return kIOReturnBadArgument;
            uint64_t out[10]{};
            const int rc = qcom_cam_uc_start(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1]),
                out);
            if (rc != 0) return kIOReturnIOError;
            const unsigned nOut = (args->scalarOutputCount >= 10) ? 10u : 9u;
            for (unsigned i = 0; i < nOut; ++i) args->scalarOutput[i] = out[i];
            return kIOReturnSuccess;
        }
        case kQcomCamSelStop:
            (void)qcom_cam_uc_stop();
            return kIOReturnSuccess;

        case kQcomCamSelAcquireFrame: {
            if (args->scalarInputCount < 1 || args->scalarOutputCount < 8) return kIOReturnBadArgument;
            uint64_t out[8]{};
            const uint32_t flags =
                (args->scalarInputCount >= 2) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            const int rc = qcom_cam_uc_acquire_ex(static_cast<uint32_t>(args->scalarInput[0]), flags, out);
            if (rc == 1) return kIOReturnTimeout;
            if (rc != 0) return kIOReturnNotReady;
            for (unsigned i = 0; i < 8u; ++i) args->scalarOutput[i] = out[i];
            return kIOReturnSuccess;
        }
        case kQcomCamSelReleaseFrame: {
            if (args->scalarInputCount < 1) return kIOReturnBadArgument;
            const uint32_t gen =
                (args->scalarInputCount >= 2) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            return qcom_cam_uc_release(static_cast<uint32_t>(args->scalarInput[0]), gen) == 0
                ? kIOReturnSuccess
                : kIOReturnBadArgument;
        }

        case kQcomCamSelSetExposure:
            if (args->scalarInputCount < 3) return kIOReturnBadArgument;
            return qcom_cam_uc_set_exposure(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1]),
                static_cast<uint32_t>(args->scalarInput[2])) == 0
                ? kIOReturnSuccess
                : kIOReturnNotReady;

        case kQcomCamSelSetFocus:
            if (args->scalarInputCount < 2) return kIOReturnBadArgument;
            return qcom_cam_uc_set_focus(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1])) == 0
                ? kIOReturnSuccess
                : kIOReturnUnsupported;

        case kQcomCamSelSetFlash:
            if (args->scalarInputCount < 4) return kIOReturnBadArgument;
            return qcom_cam_uc_set_flash(
                static_cast<uint32_t>(args->scalarInput[0]),
                static_cast<uint32_t>(args->scalarInput[1]),
                static_cast<uint32_t>(args->scalarInput[2]),
                static_cast<uint32_t>(args->scalarInput[3])) == 0
                ? kIOReturnSuccess
                : kIOReturnUnsupported;

        case kQcomCamSelPinSlot: {
            if (args->scalarInputCount < 1) return kIOReturnBadArgument;
            const uint32_t gen =
                (args->scalarInputCount >= 2) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            return qcom_cam_uc_pin_slot(static_cast<uint32_t>(args->scalarInput[0]), gen) == 0
                ? kIOReturnSuccess
                : kIOReturnBadArgument;
        }

        case kQcomCamSelGetStatus: {
            if (args->scalarOutputCount < 8) return kIOReturnBadArgument;
            uint64_t out[8]{};
            qcom_cam_uc_get_status(out);
            for (unsigned i = 0; i < 8u; ++i) args->scalarOutput[i] = out[i];
            return kIOReturnSuccess;
        }
        case kQcomCamSelLog: {
            if (!args->structureInput || args->structureInputSize == 0 || args->structureInputSize > 240) {
                return kIOReturnBadArgument;
            }
            char msg[241]{};
            memcpy(msg, args->structureInput, args->structureInputSize);
            msg[args->structureInputSize] = '\0';
            qcom_cam_uc_log(msg);
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(QcomCameraUserClient, IOUserClient)

extern "C" void qcom_camera_service_start(void) {
    QcomCamera *svc = OSTypeAlloc(QcomCamera);
    if (!svc || !svc->init() || !svc->attach(IOService::getPlatform())) {
        if (svc) svc->release();
        return;
    }
    if (!svc->start(IOService::getPlatform()) || !svc->publishService()) {
        svc->detach(IOService::getPlatform());
        svc->release();
        return;
    }
    svc->release();
}
