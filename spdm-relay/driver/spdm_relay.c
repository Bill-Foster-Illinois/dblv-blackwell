/*
 * The SPDM relay, on the side of the driver that knows the GPU.
 *
 * Normally this driver runs the SPDM session with the GPU itself, and so ends
 * up holding the secret that every confidential-computing key comes from.
 * With the registry key RmSpdmRelay=1 it does not. It waits instead, and
 * passes frames between a relay program and the GPU until a remote Sentry
 * has run the session. The driver sees only what passes through it: plain
 * SPDM messages, and then encrypted ones it cannot read.
 *
 * Where it fits. While the GPU's boot firmware waits, the stock driver does
 * three things in _kgspEstablishSpdmSession (kernel_gsp_gh100.c):
 *
 *     spdmEstablishSession            the session. spdmStart_IMPL does the work.
 *     confComputeDeriveSessionKeys    the keys. Calls spdmRetrieveExportSecret_IMPL.
 *     writes NV_SPDM_REQUESTER_SECRETS_DERIVED, and the GPU boots on.
 *
 * The installer adds one call at the top of spdmStart_IMPL, to
 * spdmRelaySession here, and one in spdmRetrieveExportSecret_IMPL, to
 * spdmRelayTakeExportMasterKey here.
 *
 * Two smaller modes go with it. Both leave the driver to run its own session
 * as usual, so the GPU starts as it would without the patch:
 *
 *   RmSpdmCapture=1    every frame and the GPU's answer go to the kernel
 *                      log, in hex. The installer adds a call at the start
 *                      of spdmMessageProcess_GH100, for the frame, and one
 *                      at the end, for the answer.
 *                      ../capture_from_log.py turns the log into a capture
 *                      file. Until the session is set up the frames are in
 *                      the clear, so the log shows what the GPU offered and
 *                      its certificates. After that they are encrypted.
 *   RmSpdmDelayMs=N    the session starts N milliseconds late. This finds
 *                      how long the GPU's boot firmware waits for the host,
 *                      which bounds how slow a Sentry may be.
 *
 * Nothing else in the driver changes.
 *
 * What the Sentry must send at the end. The driver cannot start the GPU
 * without keys. The Sentry may hand over the whole export master key, and
 * the driver carries on exactly as if it had run the session. That withholds
 * nothing, since every key comes from that one. Or, on Blackwell, it may hand
 * over a key package (nv_key_package.h): every key the driver derives, but
 * one copy-engine channel's host-to-GPU key. The installer then also adds
 * three hooks to the keystore, which take the keys from the package in place
 * of deriving them: spdmRelayLabelKey, spdmRelayChannelKeys, and
 * spdmRelayHasKeyPackage for the initial seed.
 *
 * Limits of this version:
 *   - one GPU
 *   - the relay runs only while the GPU's boot firmware waits. After that the
 *     driver reaches the GPU's SPDM responder another way, which is not
 *     relayed. So the Sentry cannot use its session once the GPU has booted.
 *   - the driver has no session of its own. Anything in it that later asks
 *     the GPU for measurements or certificates will fail.
 *
 * Written against NVIDIA open-gpu-kernel-modules 620.85.02. Compiled into
 * the driver against Linux 6.8 headers. Run on an RTX PRO 6000 on Verda, December 2026.
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#include "gpu/spdm/spdm.h"
#include "gpu/spdm/spdm_relay.h"
#include "spdm/rmspdmtransport.h"
#include "gpu/gpu.h"
#include "os/os.h"

#include "nv-spdm-relay.h"
#include "gpu/spdm/spdm_relay_package.h"

#define SPDM_RELAY_REG_ENABLE           "RmSpdmRelay"
#define SPDM_RELAY_REG_TIMEOUT_SEC      "RmSpdmRelayTimeoutSec"
#define SPDM_RELAY_DEFAULT_TIMEOUT_SEC  300
#define SPDM_RELAY_MAX_TIMEOUT_SEC      3600
#define SPDM_RELAY_KEY_SIZE_BYTES       32      /* CC_EXPORT_MASTER_KEY_SIZE_BYTES */
#define SPDM_RELAY_REG_CAPTURE          "RmSpdmCapture"
#define SPDM_RELAY_REG_DELAY_MS         "RmSpdmDelayMs"
#define SPDM_RELAY_MAX_DELAY_MS         (10 * 60 * 1000)
#define SPDM_CAPTURE_BYTES_PER_LINE     32

//
// The driver's INVALID_SESSION_ID. That name is in the SPDM library's headers,
// which only the files NVIDIA's build lists as part of the library can include.
//
#define SPDM_RELAY_NO_SESSION_ID        0

/*
 * A key package the Sentry handed over. Kept while the driver runs, since it
 * derives some keys only when it first needs them.
 */
static SPDM_RELAY_KEY_PACKAGE g_spdmRelayPackage;

/* The key the Sentry handed over, from the end of the relay until the driver takes it. */
static struct
{
    OBJGPU *pGpu;
    NvBool  bKeyValid;
    NvU8    key[SPDM_RELAY_KEY_SIZE_BYTES];
} g_spdmRelay;

NvBool
spdmRelayEnabled
(
    OBJGPU *pGpu
)
{
    NvU32 data = 0;

    return (osReadRegistryDword(pGpu, SPDM_RELAY_REG_ENABLE, &data) == NV_OK) && (data != 0);
}

/*
 * A frame from the relay program must be well formed before it goes to the
 * GPU: a whole header, the current version, a known type, and a size field
 * that accounts for every byte.
 */
static NvBool
_spdmRelayFrameIsValid
(
    const NvU8 *pFrame,
    NvU32       frameSize,
    NvU32       maxFrameSize
)
{
    NV_SPDM_DESC_HEADER header;

    if (frameSize <= sizeof(header) || frameSize > maxFrameSize)
    {
        return NV_FALSE;
    }

    portMemCopy(&header, sizeof(header), pFrame, sizeof(header));

    return (header.version == NV_SPDM_DESC_HEADER_VERSION_CURRENT) &&
           (header.msgType <= NV_SPDM_MESSAGE_TYPE_APPLICATION) &&
           (header.msgSizeByte == frameSize - sizeof(header));
}

/*
 * A secured frame starts with its session's id, in the clear. The driver
 * keeps it, because parts of the driver refuse to work without one.
 */
static void
_spdmRelayNoteSessionId
(
    const NvU8 *pFrame,
    NvU32       frameSize,
    NvU32      *pSessionId
)
{
    NV_SPDM_DESC_HEADER header;

    portMemCopy(&header, sizeof(header), pFrame, sizeof(header));

    if (header.msgType != NV_SPDM_MESSAGE_TYPE_NORMAL &&
        frameSize >= sizeof(header) + sizeof(NvU32))
    {
        portMemCopy(pSessionId, sizeof(NvU32), pFrame + sizeof(header), sizeof(NvU32));
    }
}

NV_STATUS
spdmRelaySession
(
    OBJGPU *pGpu,
    Spdm   *pSpdm
)
{
    NV_STATUS  status       = NV_OK;
    NvU8      *pRequest     = NULL;
    NvU8      *pResponse    = NULL;
    NvU32      bufferSize;
    NvU32      timeoutSec   = SPDM_RELAY_DEFAULT_TIMEOUT_SEC;
    NvU32      sessionId    = SPDM_RELAY_NO_SESSION_ID;
    NvU32      frameCount   = 0;
    NvBool     bDeviceOpen  = NV_FALSE;
    NvBool     bHaveKey     = NV_FALSE;
    NvBool     bDone        = NV_FALSE;

    if (pGpu == NULL || pSpdm == NULL)
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    bufferSize = pSpdm->payloadBufferSize;
    if (bufferSize <= sizeof(NV_SPDM_DESC_HEADER) || bufferSize < SPDM_RELAY_KEY_SIZE_BYTES)
    {
        return NV_ERR_INVALID_STATE;
    }

    if (osReadRegistryDword(pGpu, SPDM_RELAY_REG_TIMEOUT_SEC, &timeoutSec) != NV_OK ||
        timeoutSec == 0 || timeoutSec > SPDM_RELAY_MAX_TIMEOUT_SEC)
    {
        timeoutSec = SPDM_RELAY_DEFAULT_TIMEOUT_SEC;
    }

    portMemSet(&g_spdmRelay, 0, sizeof(g_spdmRelay));
    spdmRelayPackageClear(&g_spdmRelayPackage);

    pRequest  = portMemAllocNonPaged(bufferSize);
    pResponse = portMemAllocNonPaged(bufferSize);
    if (pRequest == NULL || pResponse == NULL)
    {
        status = NV_ERR_NO_MEMORY;
        goto exit;
    }

    status = os_spdm_relay_open(bufferSize);
    if (status != NV_OK)
    {
        NV_PRINTF(LEVEL_ERROR, "SPDM relay: cannot create the relay device, status 0x%x\n", status);
        goto exit;
    }
    bDeviceOpen = NV_TRUE;

    NV_PRINTF(LEVEL_ERROR,
              "SPDM relay: this driver will not run the GPU's SPDM session. "
              "Waiting up to %u s for a Sentry.\n", timeoutSec);

    while (!bDone)
    {
        NvU32 size  = 0;
        NvU32 event = 0;

        status = os_spdm_relay_wait(pRequest, bufferSize, &size, &event, timeoutSec * 1000);
        if (status != NV_OK)
        {
            NV_PRINTF(LEVEL_ERROR, "SPDM relay: gave up waiting after %u frames, status 0x%x\n",
                      frameCount, status);
            break;
        }

        switch (event)
        {
            case NV_SPDM_RELAY_EVENT_FRAME:
            {
                NvU32 responseSize = bufferSize;

                if (!_spdmRelayFrameIsValid(pRequest, size, bufferSize))
                {
                    // Not sent to the GPU, so the session is not disturbed. The relay goes on.
                    os_spdm_relay_reply(NULL, 0, NV_ERR_INVALID_DATA);
                    break;
                }

                _spdmRelayNoteSessionId(pRequest, size, &sessionId);

                status = spdmMessageProcess_HAL(pGpu, pSpdm, pRequest, size, pResponse, &responseSize);
                os_spdm_relay_reply(pResponse, responseSize, status);
                frameCount++;

                if (status != NV_OK)
                {
                    // The GPU did not answer. Both ends count messages, so the session is lost.
                    NV_PRINTF(LEVEL_ERROR, "SPDM relay: the GPU did not answer frame %u, status 0x%x\n",
                              frameCount, status);
                    bDone = NV_TRUE;
                }
                break;
            }

            case NV_SPDM_RELAY_EVENT_KEY:
            {
                if (size != SPDM_RELAY_KEY_SIZE_BYTES || sessionId == SPDM_RELAY_NO_SESSION_ID)
                {
                    // A key with no session behind it cannot be the session's key.
                    status = NV_ERR_INVALID_STATE;
                }
                else
                {
                    portMemCopy(g_spdmRelay.key, sizeof(g_spdmRelay.key), pRequest, size);
                    g_spdmRelay.pGpu      = pGpu;
                    g_spdmRelay.bKeyValid = NV_TRUE;
                    bHaveKey              = NV_TRUE;
                }
                os_spdm_relay_reply(NULL, 0, status);
                bDone = NV_TRUE;
                break;
            }

            case NV_SPDM_RELAY_EVENT_PACKAGE:
            {
                if (sessionId == SPDM_RELAY_NO_SESSION_ID)
                {
                    status = NV_ERR_INVALID_STATE;
                }
                else if (!spdmRelayPackageLoad(&g_spdmRelayPackage, pRequest, size))
                {
                    NV_PRINTF(LEVEL_ERROR, "SPDM relay: the Sentry's key package is not well formed\n");
                    status = NV_ERR_INVALID_DATA;
                }
                else
                {
                    // No export master key: the keystore asks the package instead. It gets zeros.
                    portMemSet(g_spdmRelay.key, 0, sizeof(g_spdmRelay.key));
                    g_spdmRelay.pGpu      = pGpu;
                    g_spdmRelay.bKeyValid = NV_TRUE;
                    bHaveKey              = NV_TRUE;
                    NV_PRINTF(LEVEL_ERROR,
                              "SPDM relay: a key package with %u labelled keys; copy-engine channel %u of the "
                              "seed chain is to get no host-to-GPU key\n",
                              g_spdmRelayPackage.labelCount, g_spdmRelayPackage.withheld);
                }
                os_spdm_relay_reply(NULL, 0, status);
                bDone = NV_TRUE;
                break;
            }

            case NV_SPDM_RELAY_EVENT_NO_KEY:
            {
                os_spdm_relay_reply(NULL, 0, NV_OK);
                status = NV_ERR_INSUFFICIENT_PERMISSIONS;
                bDone  = NV_TRUE;
                break;
            }

            default:
            {
                os_spdm_relay_reply(NULL, 0, NV_ERR_INVALID_COMMAND);
                status = NV_ERR_INVALID_COMMAND;
                bDone  = NV_TRUE;
                break;
            }
        }
    }

exit:
    if (bDeviceOpen)
    {
        os_spdm_relay_close();
    }

    // The request buffer may have held the key.
    if (pRequest != NULL)
    {
        portMemSet(pRequest, 0, bufferSize);
    }
    portMemFree(pRequest);
    portMemFree(pResponse);

    if (status == NV_OK && bHaveKey)
    {
        NV_PRINTF(LEVEL_ERROR,
                  "SPDM relay: a Sentry ran session 0x%x in %u frames and handed over a key. Going on.\n",
                  sessionId, frameCount);

        // What spdmStart_IMPL leaves behind when the driver runs the session itself.
        pSpdm->sessionId           = sessionId;
        pSpdm->bSessionEstablished = NV_TRUE;
        pSpdm->bUsePolling         = NV_FALSE;
        return NV_OK;
    }

    if (status == NV_OK)
    {
        status = NV_ERR_INVALID_STATE;
    }

    NV_PRINTF(LEVEL_ERROR,
              "SPDM relay: ended with no key after %u frames, status 0x%x. This GPU will not start.\n",
              frameCount, status);

    portMemSet(&g_spdmRelay, 0, sizeof(g_spdmRelay));
    spdmRelayPackageClear(&g_spdmRelayPackage);
    pSpdm->sessionId           = SPDM_RELAY_NO_SESSION_ID;
    pSpdm->bSessionEstablished = NV_FALSE;
    return status;
}

NV_STATUS
spdmRelayTakeExportMasterKey
(
    OBJGPU *pGpu,
    Spdm   *pSpdm,
    NvU32   keySize,
    NvU8   *pKeyOut
)
{
    if (pGpu == NULL || pSpdm == NULL || pKeyOut == NULL)
    {
        return NV_ERR_INVALID_ARGUMENT;
    }

    if (!g_spdmRelay.bKeyValid || g_spdmRelay.pGpu != pGpu || keySize != SPDM_RELAY_KEY_SIZE_BYTES)
    {
        NV_PRINTF(LEVEL_ERROR, "SPDM relay: no key from a Sentry is waiting for this GPU\n");
        return NV_ERR_NOT_READY;
    }

    portMemCopy(pKeyOut, keySize, g_spdmRelay.key, sizeof(g_spdmRelay.key));
    portMemSet(&g_spdmRelay, 0, sizeof(g_spdmRelay));

    // As spdmRetrieveExportSecret_IMPL: the key can be taken once.
    pSpdm->bExportSecretCleared = NV_TRUE;
    return NV_OK;
}

NvBool
spdmRelayHasKeyPackage(void)
{
    return g_spdmRelayPackage.bValid;
}

NvBool
spdmRelayLabelKey
(
    const char *pLabel,
    NvU8       *pKey,
    NvU32       keySize,
    NV_STATUS  *pStatus
)
{
    if (!g_spdmRelayPackage.bValid || pStatus == NULL)
    {
        return NV_FALSE;
    }

    if (spdmRelayPackageLabelKey(&g_spdmRelayPackage, pLabel, pKey, keySize))
    {
        *pStatus = NV_OK;
    }
    else
    {
        NV_PRINTF(LEVEL_ERROR, "SPDM relay: the Sentry's key package has no key for %s\n",
                  (pLabel != NULL) ? pLabel : "(no label)");
        *pStatus = NV_ERR_OBJECT_NOT_FOUND;
    }
    return NV_TRUE;
}

NvBool
spdmRelayChannelKeys
(
    NvU8  *pSeed,
    NvU32  seedSize,
    NvU8  *pHostToDevice,
    NvU8  *pDeviceToHost,
    NvU32  keySize,
    NvU32  channelId,
    NvU32  runlistId
)
{
    NvU32 place = g_spdmRelayPackage.channelsKeyed;

    if (!spdmRelayPackageChannelKeys(&g_spdmRelayPackage, pSeed, seedSize, pHostToDevice, pDeviceToHost, keySize))
    {
        return NV_FALSE;
    }

    if (place == g_spdmRelayPackage.withheld)
    {
        NV_PRINTF(LEVEL_ERROR,
                  "SPDM relay: channel %u on runlist %u, place %u in the seed chain, keyed without its "
                  "host-to-GPU key, as the Sentry chose\n", channelId, runlistId, place);
    }
    return NV_TRUE;
}

void
spdmRelayDelay
(
    OBJGPU *pGpu
)
{
    NvU32 delayMs = 0;

    if (osReadRegistryDword(pGpu, SPDM_RELAY_REG_DELAY_MS, &delayMs) != NV_OK || delayMs == 0)
    {
        return;
    }
    if (delayMs > SPDM_RELAY_MAX_DELAY_MS)
    {
        delayMs = SPDM_RELAY_MAX_DELAY_MS;
    }

    NV_PRINTF(LEVEL_ERROR, "SPDM relay: holding back the SPDM session for %u ms (RmSpdmDelayMs).\n", delayMs);
    osDelay(delayMs);
    NV_PRINTF(LEVEL_ERROR, "SPDM relay: %u ms have passed. The SPDM session starts now.\n", delayMs);
}

//
// One frame as lines of the kernel log:
//     SPDM capture: FRAME DIRECTION SIZE OFFSET HEX
// with at most SPDM_CAPTURE_BYTES_PER_LINE bytes on each line.
//
static void
_spdmRelayCaptureFrame
(
    NvU32       frame,
    char        direction,
    const NvU8 *pData,
    NvU32       size
)
{
    static const char digits[] = "0123456789abcdef";
    char  hex[2 * SPDM_CAPTURE_BYTES_PER_LINE + 1];
    NvU32 offset;
    NvU32 i;

    for (offset = 0; offset < size; offset += SPDM_CAPTURE_BYTES_PER_LINE)
    {
        NvU32 count = size - offset;

        if (count > SPDM_CAPTURE_BYTES_PER_LINE)
        {
            count = SPDM_CAPTURE_BYTES_PER_LINE;
        }
        for (i = 0; i < count; i++)
        {
            hex[2 * i]     = digits[pData[offset + i] >> 4];
            hex[2 * i + 1] = digits[pData[offset + i] & 0xf];
        }
        hex[2 * count] = '\0';

        NV_PRINTF(LEVEL_ERROR, "SPDM capture: %u %c %u %u %s\n", frame, direction, size, offset, hex);
    }
}

// The number of the frame most recently captured. Its answer takes the same number.
static NvU32 g_spdmCaptureFrame;

static NvBool
_spdmRelayCaptureEnabled
(
    OBJGPU *pGpu
)
{
    NvU32 enabled = 0;

    return (osReadRegistryDword(pGpu, SPDM_RELAY_REG_CAPTURE, &enabled) == NV_OK) && (enabled != 0);
}

void
spdmRelayCaptureRequest
(
    OBJGPU     *pGpu,
    const NvU8 *pRequest,
    NvU32       requestSize
)
{
    if (pRequest == NULL || !_spdmRelayCaptureEnabled(pGpu))
    {
        return;
    }

    g_spdmCaptureFrame++;
    _spdmRelayCaptureFrame(g_spdmCaptureFrame, '>', pRequest, requestSize);
}

void
spdmRelayCaptureResponse
(
    OBJGPU     *pGpu,
    const NvU8 *pResponse,
    NvU32       responseSize
)
{
    if (pResponse == NULL || g_spdmCaptureFrame == 0 || !_spdmRelayCaptureEnabled(pGpu))
    {
        return;
    }

    _spdmRelayCaptureFrame(g_spdmCaptureFrame, '<', pResponse, responseSize);
}
