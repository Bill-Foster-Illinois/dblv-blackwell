/*
 * The meeting point between the two halves of the SPDM relay.
 *
 * NVIDIA's driver is built in two parts. One knows the GPU and nothing of
 * Linux. The other knows Linux. spdm_relay.c is in the first and calls these
 * four functions. nv-spdm-relay.c is in the second and supplies them.
 *
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#ifndef NV_SPDM_RELAY_H
#define NV_SPDM_RELAY_H

#include "nvtypes.h"
#include "nvstatus.h"
#include "nv-kernel-interface-api.h"

/* What the relay program has handed in. */
#define NV_SPDM_RELAY_EVENT_FRAME    1      /* a frame for the GPU */
#define NV_SPDM_RELAY_EVENT_KEY      2      /* the end: a key for the driver */
#define NV_SPDM_RELAY_EVENT_NO_KEY   3      /* the end: no key */
#define NV_SPDM_RELAY_EVENT_PACKAGE  4      /* the end: a key package (nv_key_package.h) */

/* Create /dev/nvidia-spdm-relay. From now on the driver is waiting for a Sentry. */
NV_STATUS NV_API_CALL os_spdm_relay_open(NvU32 maxFrameSize);

/*
 * Sleep until the relay program hands something in, or timeoutMs passes.
 * On NV_OK, *pEvent says what it is and pBuffer holds *pSize bytes of it.
 * Every NV_OK must be followed by one os_spdm_relay_reply.
 */
NV_STATUS NV_API_CALL os_spdm_relay_wait(NvU8 *pBuffer, NvU32 bufferSize,
                                         NvU32 *pSize, NvU32 *pEvent, NvU32 timeoutMs);

/* Give the relay program its answer: for a frame, the GPU's frame. status says whether it worked. */
void NV_API_CALL os_spdm_relay_reply(const NvU8 *pBuffer, NvU32 size, NV_STATUS status);

/* Remove the device. */
void NV_API_CALL os_spdm_relay_close(void);

#endif /* NV_SPDM_RELAY_H */
