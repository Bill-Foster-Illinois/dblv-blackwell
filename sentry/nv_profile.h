/*
 * What a Sentry needs to talk to one kind of real NVIDIA GPU: a profile.
 *
 * nvidia_profile/extract_nvidia_profile.py writes one folder per chip, taken
 * from NVIDIA's driver source. nvidia_profile/make_test_profiles.sh writes
 * folders of the same shape for the tests, with keys made for the purpose.
 *
 *     l1.der, l2.der, l3.der   NVIDIA's root, then one certificate for the GPU
 *                              family, then one for the chip.
 *     requester.der            Mutual authentication only: the bytes the
 *                              driver offers as its certificate.
 *     requester.key.pem        Mutual authentication only: the key it signs with.
 *     profile.txt              "chip NAME" and "mutual_auth yes|no", one per line.
 *
 * The GPU sends only the last two certificates of its chain. NVIDIA's driver
 * puts l1, l2 and l3 in front of them and checks the five together
 * (spdmBuildCertChainDer_IMPL). So does the Sentry. The driver then hands
 * the chain to a remote verifier. The Sentry is that verifier, and refuses a
 * chain that does not check.
 */

#ifndef NV_PROFILE_H
#define NV_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NV_PROFILE_MAX_GPU_CERTS 8

typedef struct
{
    char chip[16];
    bool mutual_auth;

    uint8_t *root;                  /* l1 */
    size_t root_size;
    uint8_t *intermediates;         /* l2 then l3 */
    size_t intermediates_size;

    uint8_t *requester_cert;        /* NULL without mutual authentication */
    size_t requester_cert_size;
    char requester_key_path[512];
} nv_profile_t;

/* What the check of a GPU's chain found. */
typedef struct
{
    unsigned gpu_cert_count;        /* certificates the GPU sent */
    size_t gpu_cert_size[NV_PROFILE_MAX_GPU_CERTS];
    const char *root_hash;          /* what the chain's root-hash field is the hash of */
    char reason[200];               /* why it was refused */
} nv_chain_report_t;

/* On failure, error says why. */
bool nv_profile_load(nv_profile_t *profile, const char *folder, char *error, size_t error_size);

void nv_profile_free(nv_profile_t *profile);

/*
 * Check a certificate chain in the form the GPU sends it: SPDM's 4-byte
 * header, a root hash, then the certificates. base_hash_algo is the hash the
 * connection negotiated. Returns true if the GPU's certificates, with the
 * profile's three in front, form a valid chain from the profile's root.
 */
bool nv_profile_check_chain(const nv_profile_t *profile, uint32_t base_hash_algo,
                            const uint8_t *chain, size_t chain_size, nv_chain_report_t *report);

/* Check the profile on its own: l1 signs l2, l2 signs l3, and the requester key loads. */
bool nv_profile_check_self(const nv_profile_t *profile, char *error, size_t error_size);

#endif /* NV_PROFILE_H */
