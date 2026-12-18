/* What the test programs share. See test_support.c and sentry_walk.c. */

#ifndef TEST_SUPPORT_H
#define TEST_SUPPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nv_keys.h"
#include "sentry_spdm.h"

/* ---- test_support.c: used by the Sentry tests and by the mock GPU ---- */

/* From libspdm's sample device-secret library: DMTF's sample certificates, read from the current directory. */
bool libspdm_read_responder_public_certificate_chain(uint32_t base_hash_algo, uint32_t base_asym_algo,
                                                     void **data, size_t *size,
                                                     void **hash, size_t *hash_size);
bool libspdm_read_requester_public_certificate_chain(uint32_t base_hash_algo, uint16_t req_base_asym_alg,
                                                     void **data, size_t *size,
                                                     void **hash, size_t *hash_size);
bool libspdm_read_requester_root_public_certificate(uint32_t base_hash_algo, uint16_t req_base_asym_alg,
                                                    void **data, size_t *size,
                                                    void **hash, size_t *hash_size);

/* That library reads its files through this function, which the program must supply. */
bool libspdm_read_input_file(const char *file_name, void **file_data, size_t *file_size);

/*
 * From now on, when that library asks for the sample file name, give it the
 * file at path instead. This is how a profile's key replaces DMTF's sample
 * key without changing the library.
 */
bool test_redirect_file(const char *name, const char *path);

void test_print_hex(const char *name, const uint8_t *data, size_t size);

/*
 * Derive four keys from an export master key with NVIDIA's schedule and print
 * a fingerprint of each: the first 8 bytes of its SHA-256. Two parties that
 * print the same lines hold the same secret, and no key is shown.
 */
bool test_print_key_fingerprints(const uint8_t export_master_key[NV_KEY_SIZE]);

/* ---- sentry_walk.c: one whole session, used by the two Sentry tests ---- */

typedef struct
{
    bool mutual_auth;           /* offer the sample requester certificate chain */
    bool wrong_root;            /* trust a root that did not sign the GPU's chain */
    bool check_ct_exponent;     /* refuse a CT exponent other than 31 */
    bool skip_measurements;     /* do not ask for measurements */
    bool skip_heartbeat;        /* do not send a heartbeat */
    bool nvidia_extras;         /* also send an NVIDIA command and update the keys */
    bool leave_session_open;    /* do not end the session. A GPU's keys live only as long as it does. */
    bool show_secret;           /* print the export master key. For one test only. */

    /*
     * TEST-ONLY: a file to write the export master key to, readable by its
     * owner only, for dblv_nonce, the Sentry's half of the nonce experiment.
     * A real Sentry would keep the key in one process. NULL for none.
     */
    const char *key_out;

    /*
     * A real GPU's profile (nv_profile.h): the folder to read it from. NULL
     * for DMTF's sample chain. With a profile, mutual authentication follows
     * the profile, as it follows the chip in NVIDIA's driver.
     */
    const char *profile_dir;

    /*
     * The Sentry's last word to a relay, after it has taken the key. At most
     * one of the two is set. Each returns true when the relay confirms.
     */
    bool (*give_host_key)(const uint8_t key[NV_KEY_SIZE]);
    bool (*give_no_key)(void);

    /*
     * Or a key package that withholds the host-to-GPU key of the copy-engine
     * channel at place withhold_channel in the seed chain (nv_key_package.h).
     * Blackwell only.
     */
    bool (*give_key_package)(const uint8_t package[NV_KEY_PACKAGE_SIZE]);
    unsigned withhold_channel;
} test_options_t;

/*
 * Connect, open a session, read measurements, and so on to the end of the
 * session, printing each step. The transport must already be open.
 * Prints PASS and returns 0, or prints FAIL and returns 1.
 * Returns 2 if the sample certificates cannot be read.
 */
int test_sentry_walk(const sentry_transport_t *transport, const test_options_t *options);

#endif /* TEST_SUPPORT_H */
