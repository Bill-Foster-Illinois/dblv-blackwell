/*
 * The Sentry's SPDM requester.
 *
 * It opens an SPDM session with a GPU the way NVIDIA's driver does, so that
 * the Sentry, and not the host, ends up holding the session secret. The
 * settings are those of NVIDIA open-gpu-kernel-modules 620.85.02:
 * spdm.c (spdmContextInit_IMPL, spdmStart_IMPL) and
 * arch/hopper/spdm_gh100.c (spdmCheckConnection_GH100).
 *
 * It is built on DMTF libspdm 3.5.0, the release NVIDIA's driver carries.
 *
 * How the bytes reach the GPU is the transport's business. transport_emu.c
 * talks to DMTF's responder emulator. transport_nv.c frames the messages the
 * way NVIDIA's driver does, for a relay in the host's driver to pass on.
 */

#ifndef SENTRY_SPDM_H
#define SENTRY_SPDM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "library/spdm_requester_lib.h"

#include "nv_keys.h"
#include "nv_profile.h"

#define SENTRY_BUFFER_SIZE          0x1300  /* room for the largest transport's buffer */
#define SENTRY_MAX_CERT_CHAIN_SIZE  0x1000
#define SENTRY_MAX_MEASUREMENT_SIZE 0x1000

/* The responder capabilities NVIDIA's driver insists on (SPDM_CAPABILITIES_FLAGS_GH100). */
#define SENTRY_NVIDIA_RESPONDER_CAPABILITIES            \
    (SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_CERT_CAP |       \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MEAS_CAP_SIG |   \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MEAS_FRESH_CAP | \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_ENCRYPT_CAP |    \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MAC_CAP |        \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_KEY_EX_CAP |     \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_KEY_UPD_CAP |    \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_ENCAP_CAP |      \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MUT_AUTH_CAP |   \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_HBEAT_CAP)

typedef struct
{
    libspdm_device_send_message_func send;
    libspdm_device_receive_message_func receive;
    libspdm_transport_encode_message_func encode;
    libspdm_transport_decode_message_func decode;

    /*
     * Sizes in bytes: the one buffer a message is built and received in, the
     * largest SPDM message, and what the transport adds before and after it.
     * libspdm reports the first two to the GPU, so they are part of what the
     * GPU sees.
     */
    uint32_t buffer_size;
    uint32_t max_message_size;
    uint32_t header_size;
    uint32_t tail_size;
} sentry_transport_t;

typedef struct
{
    const sentry_transport_t *transport;

    /*
     * The root certificate the GPU's chain must lead to, in DER, when the GPU
     * sends its whole chain, as DMTF's samples do. Required without a profile.
     */
    const uint8_t *root_cert;
    size_t root_cert_size;

    /*
     * A real GPU's profile. The GPU sends only the end of its chain, and the
     * profile supplies the rest. In place of root_cert.
     */
    const nv_profile_t *profile;

    /*
     * The Sentry's own certificate chain, in libspdm's format, for when the
     * GPU asks the requester to prove who it is. NULL to offer none.
     */
    const void *requester_cert_chain;
    size_t requester_cert_chain_size;

    /* Refuse a responder whose CT exponent is not 31, as NVIDIA's driver does. */
    bool check_ct_exponent;
} sentry_config_t;

typedef struct
{
    void *spdm;
    void *scratch;
    size_t scratch_size;
    uint8_t buffer[SENTRY_BUFFER_SIZE];
    bool buffer_in_use;

    uint8_t spdm_version;           /* 0x11 or 0x12 once connected */
    uint32_t session_id;
    bool in_session;
    bool key_taken;
    uint8_t heartbeat_period;

    uint8_t cert_chain[SENTRY_MAX_CERT_CHAIN_SIZE];
    size_t cert_chain_size;

    const nv_profile_t *profile;
    nv_chain_report_t chain_report;     /* with a profile: what the check of the chain found */

    char error[160];                /* what went wrong, in words */
} sentry_t;

/*
 * Every function returns true on success. On failure, sentry->error says
 * which step failed, with libspdm's status code.
 */

/* Version, capabilities and algorithms, then the GPU's certificate chain, checked against the root or the profile. */
bool sentry_connect(sentry_t *sentry, const sentry_config_t *config);

/* Key exchange and finish. After this the Sentry and the GPU share a session. */
bool sentry_start_session(sentry_t *sentry);

/*
 * All measurements, signed by the GPU and sent inside the session. The record
 * is what an attestation policy would be checked against.
 */
bool sentry_get_measurements(sentry_t *sentry,
                             uint8_t *record, uint32_t *record_size, uint8_t *block_count);

/*
 * The 32-byte key that NVIDIA's key schedule starts from. It can be taken
 * once. libspdm's copy of the secret is erased.
 */
bool sentry_take_export_master_key(sentry_t *sentry, uint8_t export_master_key[NV_KEY_SIZE]);

bool sentry_heartbeat(sentry_t *sentry);

/* Replace the session's keys in both directions, as NVIDIA's driver does after many messages. */
bool sentry_key_update(sentry_t *sentry);

/*
 * Send bytes that are not SPDM through the session, and get the answer.
 * NVIDIA's driver sends its own commands this way (spdmSendApplicationMessage).
 * On entry *response_size is the room in response. On return it is the answer's length.
 */
bool sentry_application_message(sentry_t *sentry,
                                const void *request, size_t request_size,
                                void *response, size_t *response_size);

bool sentry_end_session(sentry_t *sentry);

void sentry_close(sentry_t *sentry);

#endif /* SENTRY_SPDM_H */
