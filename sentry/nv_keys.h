/*
 * The key schedule that NVIDIA's driver runs after its SPDM session with the
 * GPU. The Sentry runs the same schedule, so that it holds the same keys as
 * the GPU.
 *
 * Written from the source of NVIDIA open-gpu-kernel-modules 620.85.02:
 *
 *   conf_compute.c                     confComputeDeriveSessionKeys_KERNEL
 *   conf_compute_keystore_gh100.c      confComputeKeyStoreDeriveKey_GH100,
 *                                      confComputeKeyStoreUpdateKey_GH100
 *   conf_compute_keystore_gb100.c      confComputeDeriveInitialKeySeed_GB100,
 *                                      confComputeGetAndUpdateCurrentKeySeed_GB100,
 *                                      confComputeKeyStoreDeriveViaChannel_GB100
 *   cc_keystore.h                      the labels
 *
 * check_keys/ compiles those driver functions and compares their output with
 * this file's. What the GPU's own firmware derives is not open source, and is
 * assumed to match the driver.
 *
 * This file has no dependencies. It carries its own SHA-256.
 */

#ifndef NV_KEYS_H
#define NV_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NV_KEY_SIZE 32

/* ---- primitives ---- */

void nv_sha256(const uint8_t *data, size_t size, uint8_t digest[32]);

void nv_hmac_sha256(const uint8_t *key, size_t key_size,
                    const uint8_t *data, size_t data_size,
                    uint8_t mac[32]);

/* RFC 5869 HKDF-Expand with SHA-256. False if out_size is over 255 * 32. */
bool nv_hkdf_sha256_expand(const uint8_t *prk, size_t prk_size,
                           const uint8_t *info, size_t info_size,
                           uint8_t *out, size_t out_size);

/* ---- the export master key ---- */

/*
 * The driver keeps the first 32 bytes of the SPDM export master secret. With
 * SHA-384 that secret is 48 bytes. False if fewer than 32 bytes are given.
 */
bool nv_export_master_key(const uint8_t *spdm_export_master_secret, size_t size,
                          uint8_t export_master_key[NV_KEY_SIZE]);

/* ---- keys named by a label (Hopper, and GSP and SEC2 keys on Blackwell) ---- */

/* key = HKDF-Expand(export master key, label), 32 bytes. */
bool nv_derive_key(const uint8_t export_master_key[NV_KEY_SIZE],
                   const char *label,
                   uint8_t key[NV_KEY_SIZE]);

/* Key rotation: key = HKDF-Expand(SHA-256(key), label), in place. */
bool nv_update_key(uint8_t key[NV_KEY_SIZE], const char *label);

typedef enum
{
    NV_HOST_TO_DEVICE,      /* the host encrypts, the GPU decrypts */
    NV_DEVICE_TO_HOST,      /* the GPU encrypts, the host decrypts */
} nv_direction_t;

typedef enum
{
    NV_KEY_USER,
    NV_KEY_KERNEL,
    NV_KEY_P2P,
} nv_key_class_t;

/*
 * The label of a copy-engine key, such as "Lce02_h2d_kernel". The engine is
 * named as the driver prints it: 0 to 7 and 10 to 17. False if the engine or
 * the buffer is not valid.
 */
bool nv_lce_label(char *label, size_t label_size,
                  unsigned engine, nv_direction_t direction, nv_key_class_t key_class);

/* ---- one key pair per channel (copy-engine channels on Blackwell) ---- */

/*
 * The driver keeps a seed. Each new copy-engine channel takes a key pair from
 * the current seed, and the seed moves on. The keys a channel gets therefore
 * depend on how many copy-engine channels were made before it.
 *
 * Anyone who holds a seed can compute every later seed and key pair, and no
 * earlier one.
 */
typedef struct
{
    uint8_t seed[NV_KEY_SIZE];
    uint32_t channels_keyed;
} nv_channel_seed_t;

bool nv_channel_seed_init(nv_channel_seed_t *state,
                          const uint8_t export_master_key[NV_KEY_SIZE]);

/* Keys for the next channel. Moves the seed on. */
bool nv_channel_keys_next(nv_channel_seed_t *state,
                          uint8_t host_to_device_key[NV_KEY_SIZE],
                          uint8_t device_to_host_key[NV_KEY_SIZE]);

/* ---- the key package (nv_key_package.h): every key the host needs but one ---- */

#include "nv_key_package.h"

/*
 * The labels of the keys the driver derives by name on Blackwell: those for
 * its traffic with the GSP and SEC2, of releases 580 to 620. A package holds
 * a key for each.
 */
extern const char *const nv_package_labels[];
extern const size_t nv_package_label_count;

/*
 * Build a package that withholds the host-to-GPU key of the copy-engine
 * channel at place `withheld` in the seed chain (0 to 31). That key is put in
 * withheld_h2d, for the Sentry's own use; it is not in the package.
 */
bool nv_key_package_make(const uint8_t export_master_key[NV_KEY_SIZE], uint32_t withheld,
                         uint8_t package[NV_KEY_PACKAGE_SIZE], uint8_t withheld_h2d[NV_KEY_SIZE]);

/* Overwrite secrets, in a way the compiler will not remove. */
void nv_wipe(void *data, size_t size);

#endif /* NV_KEYS_H */
