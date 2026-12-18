/*
 * The SPDM relay: a remote Sentry runs the GPU's SPDM session in place of
 * this driver. See spdm_relay.c.
 *
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#ifndef SPDM_RELAY_H
#define SPDM_RELAY_H

#include "gpu/gpu.h"
#include "gpu/spdm/spdm.h"

/* True when the driver was started with RmSpdmRelay=1. */
NvBool spdmRelayEnabled(OBJGPU *pGpu);

/* In place of the driver's own session: pass a Sentry's frames to the GPU until the Sentry is done. */
NV_STATUS spdmRelaySession(OBJGPU *pGpu, Spdm *pSpdm);

/* In place of asking libspdm: the export master key the Sentry handed over. It can be taken once. */
NV_STATUS spdmRelayTakeExportMasterKey(OBJGPU *pGpu, Spdm *pSpdm, NvU32 keySize, NvU8 *pKeyOut);

/*
 * With a key package from the Sentry in place of the key (nv_key_package.h).
 * The driver then has no export master key: the three hooks the installer
 * adds to the keystore ask these instead. Each returns NV_FALSE when there
 * is no package, and the driver goes on as usual.
 */
NvBool spdmRelayHasKeyPackage(void);

/* A labelled key (GSP, SEC2). With a package, *pStatus says whether it held one. */
NvBool spdmRelayLabelKey(const char *pLabel, NvU8 *pKey, NvU32 keySize, NV_STATUS *pStatus);

/* The next copy-engine channel's keys, and at the withheld channel, the seed after it. */
NvBool spdmRelayChannelKeys(NvU8 *pSeed, NvU32 seedSize, NvU8 *pHostToDevice, NvU8 *pDeviceToHost,
                            NvU32 keySize, NvU32 channelId, NvU32 runlistId);

/* With RmSpdmDelayMs=N: wait N milliseconds before the SPDM session starts. */
void spdmRelayDelay(OBJGPU *pGpu);

/*
 * With RmSpdmCapture=1: write each frame and the GPU's answer to the kernel
 * log. spdmMessageProcess_GH100 calls the first as it starts and the second
 * as it ends, for every frame, whoever sent it. The two calls are needed
 * because the stock driver sends and receives through one buffer: by the
 * end, the GPU's answer has overwritten the frame.
 */
void spdmRelayCaptureRequest(OBJGPU *pGpu, const NvU8 *pRequest, NvU32 requestSize);
void spdmRelayCaptureResponse(OBJGPU *pGpu, const NvU8 *pResponse, NvU32 responseSize);

#endif /* SPDM_RELAY_H */
