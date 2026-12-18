/*
 * The key package a Sentry hands the driver in place of the export master
 * key (nv_key_package.h), and the two questions the driver asks of it.
 *
 * No calls into the rest of the driver or the C library, so that
 * ../../sentry/check_keys can compile this file as it is, next to NVIDIA's
 * own key derivation.
 *
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#ifndef SPDM_RELAY_PACKAGE_H
#define SPDM_RELAY_PACKAGE_H

#include "nvtypes.h"
#include "nv_key_package.h"

typedef struct
{
    NvBool bValid;
    NvU32  withheld;            /* W: the channel whose host-to-GPU key the host does not get */
    NvU32  labelCount;
    NvU32  channelsKeyed;       /* copy-engine channels keyed so far */
    NvU8   bytes[NV_KEY_PACKAGE_SIZE];
} SPDM_RELAY_KEY_PACKAGE;

/* Check a package and keep it. NV_FALSE, and nothing kept, if it is not well formed. */
NvBool spdmRelayPackageLoad(SPDM_RELAY_KEY_PACKAGE *pPackage, const NvU8 *pData, NvU32 size);

/* Overwrite it. */
void spdmRelayPackageClear(SPDM_RELAY_KEY_PACKAGE *pPackage);

/*
 * The key for a label (the driver's CC_GKEYID_GET_STR). NV_TRUE, and the key
 * in pKey, if the package holds one; NV_FALSE if not.
 */
NvBool spdmRelayPackageLabelKey(const SPDM_RELAY_KEY_PACKAGE *pPackage, const char *pLabel,
                                NvU8 *pKey, NvU32 keySize);

/*
 * The keys for the next copy-engine channel the driver keys, in the order it
 * keys them. NV_TRUE if the package supplies them: channels before W, and W
 * itself, whose host-to-GPU key is the filler; at W, pSeed also becomes the
 * seed for W + 1. NV_FALSE after W: the driver derives the keys from pSeed as
 * it always does.
 */
NvBool spdmRelayPackageChannelKeys(SPDM_RELAY_KEY_PACKAGE *pPackage, NvU8 *pSeed, NvU32 seedSize,
                                   NvU8 *pHostToDevice, NvU8 *pDeviceToHost, NvU32 keySize);

#endif /* SPDM_RELAY_PACKAGE_H */
