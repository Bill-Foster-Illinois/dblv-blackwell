/*
 * Stand-ins for the few parts of NVIDIA's driver that spdm_relay.c uses, so
 * that the file can run in an ordinary program. See harness.c.
 *
 * The types, status codes and frame header are NVIDIA's own, read from the
 * driver source at build time.
 */

#ifndef RM_STUBS_H
#define RM_STUBS_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvtypes.h"
#include "nvstatus.h"

#define INVALID_SESSION_ID 0        /* as in the driver's copy of libspdm */

typedef struct OBJGPU { int unused; } OBJGPU;

/* The fields of the driver's Spdm object that the relay touches. */
typedef struct Spdm
{
    NvU32  payloadBufferSize;
    NvU32  sessionId;
    NvBool bSessionEstablished;
    NvBool bUsePolling;
    NvBool bExportSecretCleared;
} Spdm;

/* Supplied by harness.c. */
NV_STATUS osReadRegistryDword(OBJGPU *pGpu, const char *name, NvU32 *pData);
NV_STATUS spdmMessageProcess_HAL(OBJGPU *pGpu, Spdm *pSpdm, NvU8 *pRequest, NvU32 requestSize,
                                 NvU8 *pResponse, NvU32 *pResponseSize);
NV_STATUS osDelay(NvU32 milliseconds);

#define LEVEL_ERROR 0
/* The driver's log. harness.c prints each line with "driver: " in front, and counts the capture lines. */
void harness_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
#define NV_PRINTF(level, ...)           harness_log(__VA_ARGS__)

#define portMemAllocNonPaged(size)      malloc(size)
#define portMemFree(pointer)            free(pointer)
#define portMemSet(data, value, size)   memset((data), (value), (size))
#define portMemCopy(to, room, from, size) memcpy((to), (from), (size))

#endif /* RM_STUBS_H */
