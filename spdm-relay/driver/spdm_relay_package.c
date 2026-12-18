/*
 * The key package: see spdm_relay_package.h and nv_key_package.h.
 *
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#include "gpu/spdm/spdm_relay_package.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

static void _copy(NvU8 *pTo, const NvU8 *pFrom, NvU32 size)
{
    NvU32 i;

    for (i = 0; i < size; i++)
        pTo[i] = pFrom[i];
}

static void _wipe(NvU8 *pData, NvU32 size)
{
    volatile NvU8 *p = pData;
    NvU32 i;

    for (i = 0; i < size; i++)
        p[i] = 0;
}

static NvBool _allZero(const NvU8 *pData, NvU32 size)
{
    NvU32 i;

    for (i = 0; i < size; i++)
    {
        if (pData[i] != 0)
            return NV_FALSE;
    }
    return NV_TRUE;
}

static NvU32 _readLe32(const NvU8 *p)
{
    return (NvU32)p[0] | ((NvU32)p[1] << 8) | ((NvU32)p[2] << 16) | ((NvU32)p[3] << 24);
}

/* A label in the package: zero-terminated within its 32 bytes, and not empty. */
static NvBool _labelIsValid(const NvU8 *pLabel)
{
    NvU32 i;

    if (pLabel[0] == 0)
        return NV_FALSE;
    for (i = 0; i < NV_KEY_PACKAGE_LABEL_SIZE; i++)
    {
        if (pLabel[i] == 0)
            return _allZero(pLabel + i, NV_KEY_PACKAGE_LABEL_SIZE - i);
    }
    return NV_FALSE;
}

NvBool spdmRelayPackageLoad(SPDM_RELAY_KEY_PACKAGE *pPackage, const NvU8 *pData, NvU32 size)
{
    const char *magic = NV_KEY_PACKAGE_MAGIC;
    NvU32 withheld, labelCount, i;

    if (pPackage == NULL)
        return NV_FALSE;
    spdmRelayPackageClear(pPackage);

    if (pData == NULL || size != NV_KEY_PACKAGE_SIZE)
        return NV_FALSE;
    for (i = 0; i < NV_KEY_PACKAGE_MAGIC_SIZE; i++)
    {
        if (pData[i] != (NvU8)magic[i])
            return NV_FALSE;
    }

    withheld   = _readLe32(pData + NV_KEY_PACKAGE_OFFSET_WITHHELD);
    labelCount = _readLe32(pData + NV_KEY_PACKAGE_OFFSET_LABEL_COUNT);
    if (withheld >= NV_KEY_PACKAGE_MAX_CHANNELS || labelCount > NV_KEY_PACKAGE_MAX_LABELS)
        return NV_FALSE;

    // The driver refuses an all-zero key, and an all-zero seed would mean no seed.
    if (_allZero(pData + NV_KEY_PACKAGE_OFFSET_SEED_AFTER, NV_KEY_PACKAGE_KEY_SIZE) ||
        _allZero(pData + NV_KEY_PACKAGE_OFFSET_WITHHELD_D2H, NV_KEY_PACKAGE_KEY_SIZE))
        return NV_FALSE;

    for (i = 0; i < NV_KEY_PACKAGE_MAX_LABELS; i++)
    {
        const NvU8 *pEntry = pData + NV_KEY_PACKAGE_OFFSET_LABELS + i * NV_KEY_PACKAGE_LABEL_ENTRY_SIZE;

        if (i < labelCount)
        {
            if (!_labelIsValid(pEntry) || _allZero(pEntry + NV_KEY_PACKAGE_LABEL_SIZE, NV_KEY_PACKAGE_KEY_SIZE))
                return NV_FALSE;
        }
        else if (!_allZero(pEntry, NV_KEY_PACKAGE_LABEL_ENTRY_SIZE))
        {
            return NV_FALSE;
        }
    }

    for (i = 0; i < NV_KEY_PACKAGE_MAX_CHANNELS; i++)
    {
        const NvU8 *pEntry = pData + NV_KEY_PACKAGE_OFFSET_CHANNELS + i * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE;

        if (i < withheld)
        {
            if (_allZero(pEntry, NV_KEY_PACKAGE_KEY_SIZE) ||
                _allZero(pEntry + NV_KEY_PACKAGE_KEY_SIZE, NV_KEY_PACKAGE_KEY_SIZE))
                return NV_FALSE;
        }
        else if (!_allZero(pEntry, NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE))
        {
            return NV_FALSE;
        }
    }

    _copy(pPackage->bytes, pData, NV_KEY_PACKAGE_SIZE);
    pPackage->withheld      = withheld;
    pPackage->labelCount    = labelCount;
    pPackage->channelsKeyed = 0;
    pPackage->bValid        = NV_TRUE;
    return NV_TRUE;
}

void spdmRelayPackageClear(SPDM_RELAY_KEY_PACKAGE *pPackage)
{
    if (pPackage != NULL)
        _wipe((NvU8 *)pPackage, sizeof(*pPackage));
}

NvBool spdmRelayPackageLabelKey(const SPDM_RELAY_KEY_PACKAGE *pPackage, const char *pLabel,
                                NvU8 *pKey, NvU32 keySize)
{
    NvU32 i, j;

    if (pPackage == NULL || !pPackage->bValid || pLabel == NULL || pKey == NULL ||
        keySize != NV_KEY_PACKAGE_KEY_SIZE)
        return NV_FALSE;

    for (i = 0; i < pPackage->labelCount; i++)
    {
        const NvU8 *pEntry = pPackage->bytes + NV_KEY_PACKAGE_OFFSET_LABELS + i * NV_KEY_PACKAGE_LABEL_ENTRY_SIZE;

        for (j = 0; j < NV_KEY_PACKAGE_LABEL_SIZE; j++)
        {
            if (pEntry[j] != (NvU8)pLabel[j])
                break;
            if (pLabel[j] == 0)
            {
                _copy(pKey, pEntry + NV_KEY_PACKAGE_LABEL_SIZE, NV_KEY_PACKAGE_KEY_SIZE);
                return NV_TRUE;
            }
        }
    }
    return NV_FALSE;
}

NvBool spdmRelayPackageChannelKeys(SPDM_RELAY_KEY_PACKAGE *pPackage, NvU8 *pSeed, NvU32 seedSize,
                                   NvU8 *pHostToDevice, NvU8 *pDeviceToHost, NvU32 keySize)
{
    const char *filler = NV_KEY_PACKAGE_WITHHELD_FILLER;
    NvU32 n, i;

    if (pPackage == NULL || !pPackage->bValid || pSeed == NULL || pHostToDevice == NULL ||
        pDeviceToHost == NULL || seedSize != NV_KEY_PACKAGE_KEY_SIZE || keySize != NV_KEY_PACKAGE_KEY_SIZE)
        return NV_FALSE;

    n = pPackage->channelsKeyed;
    if (n > pPackage->withheld)
        return NV_FALSE;            // after W: from the seed, as usual

    if (n < pPackage->withheld)
    {
        const NvU8 *pEntry = pPackage->bytes + NV_KEY_PACKAGE_OFFSET_CHANNELS + n * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE;

        _copy(pHostToDevice, pEntry, NV_KEY_PACKAGE_KEY_SIZE);
        _copy(pDeviceToHost, pEntry + NV_KEY_PACKAGE_KEY_SIZE, NV_KEY_PACKAGE_KEY_SIZE);
    }
    else
    {
        // W itself: not its host-to-GPU key. And from here on, the seed chain from W + 1.
        for (i = 0; i < NV_KEY_PACKAGE_KEY_SIZE; i++)
            pHostToDevice[i] = (NvU8)filler[i];
        _copy(pDeviceToHost, pPackage->bytes + NV_KEY_PACKAGE_OFFSET_WITHHELD_D2H, NV_KEY_PACKAGE_KEY_SIZE);
        _copy(pSeed, pPackage->bytes + NV_KEY_PACKAGE_OFFSET_SEED_AFTER, NV_KEY_PACKAGE_KEY_SIZE);
    }

    pPackage->channelsKeyed = n + 1;
    return NV_TRUE;
}
