/*
 * One whole session, step by step, as the two Sentry tests run it.
 *
 * Run from libspdm's unit_test/sample_key directory, where DMTF's sample
 * certificates and keys are.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "test_support.h"

/* NVIDIA's application messages start with a 4-byte command type (rmspdmvendordef.h). */
#define NV_COMMAND_KEYMGR_NVLE  0x00000000u
#define NV_ANSWER_SUCCESS       0x80000000u

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int test_sentry_walk(const sentry_transport_t *transport, const test_options_t *options)
{
    static sentry_t sentry;
    static uint8_t record[SENTRY_MAX_MEASUREMENT_SIZE];
    sentry_config_t config;
    uint8_t export_master_key[NV_KEY_SIZE], again[NV_KEY_SIZE];
    uint32_t record_size = sizeof(record);
    uint8_t block_count = 0;
    void *requester_chain = NULL;
    void *root_cert = NULL;
    size_t requester_chain_size = 0;
    static nv_profile_t profile;
    char error[200];

    memset(&config, 0, sizeof(config));
    config.transport = transport;
    config.check_ct_exponent = options->check_ct_exponent;

    if (options->profile_dir != NULL) {
        /* A real GPU's profile: NVIDIA's root and intermediates, and the driver's requester identity. */
        if (options->wrong_root || !nv_profile_load(&profile, options->profile_dir, error, sizeof(error))) {
            fprintf(stderr, "error: %s\n", options->wrong_root ? "--wrong-root does not go with a profile" : error);
            return 2;
        }
        config.profile = &profile;
        printf("profile %s: a root and two intermediates, mutual authentication %s\n",
               profile.chip, profile.mutual_auth ? (options->mutual_auth ? "yes" : "yes, but switched off") : "no");

        /* As the driver: these bytes as they are, and the key the driver signs with. */
        if (profile.mutual_auth && options->mutual_auth) {
            if (!test_redirect_file("rsa3072/end_requester.key", profile.requester_key_path)) {
                fprintf(stderr, "error: cannot use %s\n", profile.requester_key_path);
                return 2;
            }
            config.requester_cert_chain = profile.requester_cert;
            config.requester_cert_chain_size = profile.requester_cert_size;
        }
    }
    /* DMTF's sample root. With wrong_root, a root that did not sign the GPU's chain. */
    else if (!libspdm_read_input_file(options->wrong_root ? "ecp384/ca1.cert.der" : "ecp384/ca.cert.der",
                                      &root_cert, &config.root_cert_size)) {
        fprintf(stderr, "error: cannot read the sample root certificate. Run from libspdm/unit_test/sample_key.\n");
        return 2;
    }
    config.root_cert = root_cert;

    if (options->mutual_auth && options->profile_dir == NULL) {
        if (!libspdm_read_requester_public_certificate_chain(SPDM_ALGORITHMS_BASE_HASH_ALGO_TPM_ALG_SHA_384,
                                                             SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_RSAPSS_3072,
                                                             &requester_chain, &requester_chain_size,
                                                             NULL, NULL)) {
            fprintf(stderr, "error: cannot read the sample requester certificate chain\n");
            return 2;
        }
        config.requester_cert_chain = requester_chain;
        config.requester_cert_chain_size = requester_chain_size;
    }

    if (!sentry_connect(&sentry, &config)) {
        printf("connect failed: %s\n", sentry.error);
        goto failed;
    }
    if (config.profile != NULL) {
        unsigned i;

        printf("connected: SPDM %u.%u, certificate chain of %zu bytes checked against the %s profile\n",
               sentry.spdm_version >> 4, sentry.spdm_version & 0xf, sentry.cert_chain_size, profile.chip);
        printf("the GPU sent %u certificates (", sentry.chain_report.gpu_cert_count);
        for (i = 0; i < sentry.chain_report.gpu_cert_count; i++)
            printf("%s%zu", i ? ", " : "", sentry.chain_report.gpu_cert_size[i]);
        printf(" bytes); with the profile's three in front they lead to its root. The root-hash field is the hash of %s.\n",
               sentry.chain_report.root_hash);
    }
    else {
        printf("connected: SPDM %u.%u, certificate chain of %zu bytes checked against the root\n",
               sentry.spdm_version >> 4, sentry.spdm_version & 0xf, sentry.cert_chain_size);
    }

    if (!sentry_start_session(&sentry)) {
        printf("session failed: %s\n", sentry.error);
        goto failed;
    }
    printf("session 0x%08x open, mutual authentication %s\n",
           sentry.session_id, config.requester_cert_chain != NULL ? "offered" : "not offered");

    if (!options->skip_measurements) {
        if (!sentry_get_measurements(&sentry, record, &record_size, &block_count)) {
            printf("measurements failed: %s\n", sentry.error);
            goto failed;
        }
        printf("measurements: %u blocks, %u bytes, signed, received inside the session\n", block_count, record_size);
    }

    if (!options->skip_heartbeat) {
        if (!sentry_heartbeat(&sentry)) {
            printf("heartbeat failed: %s\n", sentry.error);
            goto failed;
        }
        printf("heartbeat answered\n");
    }

    if (options->nvidia_extras) {
        uint8_t command[12] = { 0, 0, 0, 0, 'S', 'e', 'n', 't', 'r', 'y', '!', 0 };    /* type 0, then 8 bytes */
        uint8_t answer[64];
        size_t answer_size = sizeof(answer);

        if (!sentry_application_message(&sentry, command, sizeof(command), answer, &answer_size)) {
            printf("application message failed: %s\n", sentry.error);
            goto failed;
        }
        if (read_le32(command) != NV_COMMAND_KEYMGR_NVLE || answer_size != 4 || read_le32(answer) != NV_ANSWER_SUCCESS) {
            printf("application message failed: an answer of %zu bytes, not NVIDIA's success\n", answer_size);
            goto failed;
        }
        printf("application message answered with NVIDIA's success\n");

        if (!sentry_key_update(&sentry)) {
            printf("key update failed: %s\n", sentry.error);
            goto failed;
        }
        if (!sentry_heartbeat(&sentry)) {
            printf("heartbeat after the key update failed: %s\n", sentry.error);
            goto failed;
        }
        printf("session keys updated, and a heartbeat answered under the new keys\n");
    }

    if (!sentry_take_export_master_key(&sentry, export_master_key)) {
        printf("export master key failed: %s\n", sentry.error);
        goto failed;
    }
    printf("export master key taken\n");
    if (options->show_secret)
        test_print_hex("TEST-ONLY export_master_key", export_master_key, NV_KEY_SIZE);

    if (sentry_take_export_master_key(&sentry, again)) {
        printf("the export master key could be taken twice\n");
        goto failed;
    }
    printf("a second take is refused\n");

    /* NVIDIA's key schedule, on the secret the Sentry now holds and the host does not. */
    printf("keys the Sentry can now derive:\n");
    if (!test_print_key_fingerprints(export_master_key))
        goto failed;

    /* TEST-ONLY: the key, for dblv_nonce. Written before the host gets anything. */
    if (options->key_out != NULL) {
        int fd = open(options->key_out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        bool written = fd >= 0 && fchmod(fd, 0600) == 0 &&
                       write(fd, export_master_key, NV_KEY_SIZE) == NV_KEY_SIZE;

        if (fd >= 0 && close(fd) != 0)
            written = false;
        if (!written) {
            printf("the export master key could not be written to %s\n", options->key_out);
            goto failed;
        }
        printf("TEST-ONLY: the export master key written to %s, for dblv_nonce\n", options->key_out);
    }

    /* The Sentry's last word to a relay: the key the host's driver is to have, or none. */
    if (options->give_host_key != NULL) {
        uint8_t digest[32];

        if (!options->give_host_key(export_master_key)) {
            printf("hand-over failed: the relay did not confirm that the host's driver took the key\n");
            goto failed;
        }
        nv_sha256(export_master_key, NV_KEY_SIZE, digest);
        printf("the host was given the export master key, check value %02x%02x%02x%02x%02x%02x%02x%02x\n",
               digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7]);
    }
    else if (options->give_key_package != NULL) {
        static uint8_t package[NV_KEY_PACKAGE_SIZE];
        uint8_t withheld[NV_KEY_SIZE], label_key[NV_KEY_SIZE], digest[32];
        bool given;

        if (!nv_key_package_make(export_master_key, options->withhold_channel, package, withheld) ||
            !nv_derive_key(export_master_key, "cpu_gsp_locked_rpc", label_key)) {
            printf("hand-over failed: the key package could not be made\n");
            goto failed;
        }
        given = options->give_key_package(package);
        nv_sha256(package, sizeof(package), digest);
        nv_wipe(package, sizeof(package));
        if (!given) {
            nv_wipe(withheld, sizeof(withheld));
            nv_wipe(label_key, sizeof(label_key));
            printf("hand-over failed: the relay did not confirm that the host's driver took the key package\n");
            goto failed;
        }
        printf("the host was given a key package, check value %02x%02x%02x%02x%02x%02x%02x%02x\n",
               digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7]);
        nv_sha256(label_key, NV_KEY_SIZE, digest);
        printf("  in it, the key cpu_gsp_locked_rpc, check value %02x%02x%02x%02x%02x%02x%02x%02x\n",
               digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7]);
        nv_sha256(withheld, NV_KEY_SIZE, digest);
        printf("  withheld: the host-to-GPU key of copy-engine channel %u, check value "
               "%02x%02x%02x%02x%02x%02x%02x%02x\n", options->withhold_channel,
               digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7]);
        nv_wipe(withheld, sizeof(withheld));
        nv_wipe(label_key, sizeof(label_key));
    }
    else if (options->give_no_key != NULL) {
        if (!options->give_no_key()) {
            printf("hand-over failed: the relay did not confirm that the host's driver was told\n");
            goto failed;
        }
        printf("the host was told it gets no key\n");
    }

    if (options->leave_session_open) {
        printf("session left open\n");
    }
    else {
        if (!sentry_end_session(&sentry)) {
            printf("end of session failed: %s\n", sentry.error);
            goto failed;
        }
        printf("session closed\n");
    }

    sentry_close(&sentry);
    nv_wipe(export_master_key, sizeof(export_master_key));
    printf("PASS\n");
    return 0;

failed:
    sentry_close(&sentry);
    nv_wipe(export_master_key, sizeof(export_master_key));
    printf("FAIL\n");
    return 1;
}
