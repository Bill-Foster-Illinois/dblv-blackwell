/*
 * The key package: what a Sentry gives the host's driver in place of the
 * export master key, so that the host can run the GPU without the one key
 * the location check depends on. Blackwell only.
 *
 * From the export master key the host's driver derives, on Blackwell:
 *
 *   - a dozen keys named by a label, for its traffic with the GSP and SEC2;
 *   - one key pair for each copy-engine channel, from a seed chain: each new
 *     channel takes a pair from the current seed, and the seed moves on.
 *
 * The GPU's firmware derives the same keys itself. The host's copies are
 * used only on the CPU's side of each channel.
 *
 * A package holds the labelled keys, the key pairs of the channels keyed
 * before one chosen channel W, channel W's GPU-to-host key, and the seed
 * for channel W + 1. It does not hold channel W's host-to-GPU key, nor any
 * seed from which it follows. Without that key the host cannot read a
 * nonce the Sentry seals for channel W, so it cannot answer one without the
 * GPU. It keeps channel W's GPU-to-host key, because the driver reads its
 * own progress reports on the channel with it.
 *
 * The layout, little-endian, NV_KEY_PACKAGE_SIZE bytes in all:
 *
 *   0      magic, "DBLVKEY1"
 *   8      W, the withheld channel's place in the seed chain, from 0
 *   12     the number of labelled keys
 *   16     the seed for channel W + 1
 *   48     channel W's GPU-to-host key
 *   80     labelled keys: a label of up to 31 characters, zero-padded to 32
 *          bytes, then its key. Unused entries are zero.
 *   1104   key pairs of channels 0 to W - 1: host-to-GPU key, then
 *          GPU-to-host key. Unused entries are zero.
 *
 * Plain definitions only, so that the Sentry, the relay program and the
 * driver can all include this file.
 *
 * Part of the DBLV experiments, not of NVIDIA's driver.
 */

#ifndef NV_KEY_PACKAGE_H
#define NV_KEY_PACKAGE_H

#define NV_KEY_PACKAGE_MAGIC                "DBLVKEY1"
#define NV_KEY_PACKAGE_MAGIC_SIZE           8
#define NV_KEY_PACKAGE_KEY_SIZE             32
#define NV_KEY_PACKAGE_LABEL_SIZE           32
#define NV_KEY_PACKAGE_MAX_LABELS           16
#define NV_KEY_PACKAGE_MAX_CHANNELS         32      /* W is at most 31 */

#define NV_KEY_PACKAGE_OFFSET_WITHHELD      8
#define NV_KEY_PACKAGE_OFFSET_LABEL_COUNT   12
#define NV_KEY_PACKAGE_OFFSET_SEED_AFTER    16
#define NV_KEY_PACKAGE_OFFSET_WITHHELD_D2H  48
#define NV_KEY_PACKAGE_OFFSET_LABELS        80
#define NV_KEY_PACKAGE_LABEL_ENTRY_SIZE     (NV_KEY_PACKAGE_LABEL_SIZE + NV_KEY_PACKAGE_KEY_SIZE)
#define NV_KEY_PACKAGE_OFFSET_CHANNELS      (NV_KEY_PACKAGE_OFFSET_LABELS + \
                                             NV_KEY_PACKAGE_MAX_LABELS * NV_KEY_PACKAGE_LABEL_ENTRY_SIZE)
#define NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE   (2 * NV_KEY_PACKAGE_KEY_SIZE)
#define NV_KEY_PACKAGE_SIZE                 (NV_KEY_PACKAGE_OFFSET_CHANNELS + \
                                             NV_KEY_PACKAGE_MAX_CHANNELS * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE)

/*
 * What the host's driver puts in place of channel W's host-to-GPU key. It is
 * not the channel's key: the GPU fails anything the host encrypts with it.
 * Exactly 32 characters, so that the key is never all zeros, which the
 * driver refuses.
 */
#define NV_KEY_PACKAGE_WITHHELD_FILLER      "DBLV withheld; not the real key!"

#endif /* NV_KEY_PACKAGE_H */
