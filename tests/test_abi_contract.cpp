/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "QcomCamera.h"
#include "QcomCameraAbi.h"
#include "QcomCameraPlatform.h"
#include "platform/qcom/QcomCamRpmh.h"
#include "platform/qcom/QcomCamTlmmCci.h"
#include "platform/sm8550/Sm8550Camss.h"
#include "platform/sm8650/Sm8650Camss.h"

int main() {
    assert(strcmp(kQcomCamServiceName, "QcomCamera") == 0);
    assert(strcmp(kQcomCamUserClientClass, "QcomCameraUserClient") == 0);
    assert(kQcomCamRingSlots == 5u);
    assert(kQcomCamSlotBytesMax == 17u * 1024u * 1024u);
    assert(kQcomCamSlotBytesFallback == 6656u * 1024u);

    assert(kQcomCamSelStart == 0);
    assert(kQcomCamSelStop == 1);
    assert(kQcomCamSelAcquireFrame == 2);
    assert(kQcomCamSelReleaseFrame == 3);
    assert(kQcomCamSelSetExposure == 4);
    assert(kQcomCamSelGetStatus == 5);
    assert(kQcomCamSelLog == 6);
    assert(kQcomCamSelSetFocus == 7);
    assert(kQcomCamSelSetFlash == 8);
    assert(kQcomCamSelPinSlot == 9);

    assert(QCOM_CAM_OK == 0);
    assert(QCOM_CAM_ERR_INVALID < 0 && QCOM_CAM_ERR_IO < 0);

    assert(qcom_cam_vrm_payload(0x80000708u) == 0x708u);
    assert(qcom_tlmm_func(1u) == 4u);
    assert(qcom_tlmm_ctl_off(101u) == 0x65000u);
    assert(qcom_tlmm_io_off(101u) == 0x65004u);

    QcomCamSocDesc sm8550 = qcom_sm8550_default_soc_desc();
    assert(strcmp(sm8550.soc_name, "sm8550") == 0);
    assert(sm8550.smmu_ife_sids[0] == 0x0800u && sm8550.smmu_ife_sids[1] == 0x0820u);

    assert(QCOM_SM8650_CAMCC_BASE == 0x0ade0000ULL);
    assert(QCOM_SM8650_CSID_LITE0_BASE == 0x0accb000ULL);
    assert(QCOM_SM8650_APPS_SMMU_BASE == 0x15000000ULL);

    printf("PASS test_abi_contract\n");
    return 0;
}
