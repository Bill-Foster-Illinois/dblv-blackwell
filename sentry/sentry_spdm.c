/*
 * The Sentry's SPDM requester. See sentry_spdm.h.
 */

#include "sentry_spdm.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "library/spdm_secured_message_lib.h"

#define SENTRY_CT_EXPONENT 31   /* LIBSPDM_MAX_CT_EXPONENT: the requester does not time the responder */

/*
 * libspdm grades its status codes. Some failures are graded as warnings, and
 * LIBSPDM_STATUS_IS_ERROR lets them through. One of them is a certificate
 * chain that does not lead to the trusted root. The Sentry therefore goes on
 * only when the status is exactly success.
 */
static bool is_success(libspdm_return_t status)
{
    return status == LIBSPDM_STATUS_SUCCESS;
}

static bool not_success(libspdm_return_t status)
{
    return status != LIBSPDM_STATUS_SUCCESS;
}

static bool fail(sentry_t *sentry, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(sentry->error, sizeof(sentry->error), format, args);
    va_end(args);
    return false;
}

/* ---- libspdm's one send and receive buffer ---- */

static sentry_t *sentry_of(void *spdm_context)
{
    sentry_t *sentry = NULL;
    size_t size = sizeof(sentry);

    libspdm_get_data(spdm_context, LIBSPDM_DATA_APP_CONTEXT_DATA, NULL, &sentry, &size);
    return sentry;
}

static libspdm_return_t acquire_buffer(void *spdm_context, void **buffer)
{
    sentry_t *sentry = sentry_of(spdm_context);

    if (sentry == NULL || sentry->buffer_in_use)
        return LIBSPDM_STATUS_ACQUIRE_FAIL;

    memset(sentry->buffer, 0, sizeof(sentry->buffer));
    sentry->buffer_in_use = true;
    *buffer = sentry->buffer;
    return LIBSPDM_STATUS_SUCCESS;
}

static void release_buffer(void *spdm_context, const void *buffer)
{
    sentry_t *sentry = sentry_of(spdm_context);

    (void)buffer;
    if (sentry != NULL)
        sentry->buffer_in_use = false;
}

/* ---- settings ---- */

static bool set_local(sentry_t *sentry, libspdm_data_type_t type, const void *value, size_t size)
{
    libspdm_data_parameter_t parameter;

    memset(&parameter, 0, sizeof(parameter));
    parameter.location = LIBSPDM_DATA_LOCATION_LOCAL;
    return is_success(libspdm_set_data(sentry->spdm, type, &parameter, (void *)value, size));
}

static bool get_negotiated(sentry_t *sentry, libspdm_data_type_t type, void *value, size_t size)
{
    libspdm_data_parameter_t parameter;

    memset(&parameter, 0, sizeof(parameter));
    parameter.location = LIBSPDM_DATA_LOCATION_CONNECTION;
    memset(value, 0, size);
    return is_success(libspdm_get_data(sentry->spdm, type, &parameter, value, &size));
}

/*
 * With a profile, libspdm hands the GPU's chain to this function instead of
 * checking it itself. The GPU sends only the end of its chain.
 */
static bool check_gpu_chain(void *spdm_context, uint8_t slot_id, size_t cert_chain_size, const void *cert_chain,
                            const void **trust_anchor, size_t *trust_anchor_size)
{
    sentry_t *sentry = sentry_of(spdm_context);
    uint32_t hash = 0;

    (void)slot_id;
    if (sentry == NULL || sentry->profile == NULL ||
        !get_negotiated(sentry, LIBSPDM_DATA_BASE_HASH_ALGO, &hash, sizeof(hash)))
        return false;

    if (!nv_profile_check_chain(sentry->profile, hash, cert_chain, cert_chain_size, &sentry->chain_report))
        return false;

    if (trust_anchor != NULL && trust_anchor_size != NULL) {
        *trust_anchor = sentry->profile->root;
        *trust_anchor_size = sentry->profile->root_size;
    }
    return true;
}

/* What the Sentry offers: exactly what NVIDIA's driver offers in spdmContextInit_IMPL. */
static bool apply_settings(sentry_t *sentry, const sentry_config_t *config)
{
    uint8_t ct_exponent = SENTRY_CT_EXPONENT;
    uint32_t capabilities = SPDM_GET_CAPABILITIES_REQUEST_FLAGS_CERT_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_ENCRYPT_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_MAC_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_KEY_EX_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_KEY_UPD_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_ENCAP_CAP |
                            SPDM_GET_CAPABILITIES_REQUEST_FLAGS_HBEAT_CAP;
    uint8_t measurement_spec = SPDM_MEASUREMENT_SPECIFICATION_DMTF;
    uint32_t asym = SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_ECDSA_ECC_NIST_P384;
    uint32_t hash = SPDM_ALGORITHMS_BASE_HASH_ALGO_TPM_ALG_SHA_384;
    uint16_t dhe = SPDM_ALGORITHMS_DHE_NAMED_GROUP_SECP_384_R1;
    uint16_t aead = SPDM_ALGORITHMS_AEAD_CIPHER_SUITE_AES_256_GCM;
    uint16_t key_schedule = SPDM_ALGORITHMS_KEY_SCHEDULE_HMAC_HASH;
    uint8_t other_params = SPDM_ALGORITHMS_OPAQUE_DATA_FORMAT_1;
    uint32_t dhe_sessions = 1;
    uint32_t psk_sessions = 0;
    uint8_t retries = 0;
    bool ok;

    if (config->requester_cert_chain != NULL)
        capabilities |= SPDM_GET_CAPABILITIES_REQUEST_FLAGS_MUT_AUTH_CAP;

    ok = set_local(sentry, LIBSPDM_DATA_CAPABILITY_CT_EXPONENT, &ct_exponent, sizeof(ct_exponent)) &&
         set_local(sentry, LIBSPDM_DATA_CAPABILITY_FLAGS, &capabilities, sizeof(capabilities)) &&
         set_local(sentry, LIBSPDM_DATA_MEASUREMENT_SPEC, &measurement_spec, sizeof(measurement_spec)) &&
         set_local(sentry, LIBSPDM_DATA_BASE_ASYM_ALGO, &asym, sizeof(asym)) &&
         set_local(sentry, LIBSPDM_DATA_BASE_HASH_ALGO, &hash, sizeof(hash)) &&
         set_local(sentry, LIBSPDM_DATA_DHE_NAME_GROUP, &dhe, sizeof(dhe)) &&
         set_local(sentry, LIBSPDM_DATA_AEAD_CIPHER_SUITE, &aead, sizeof(aead)) &&
         set_local(sentry, LIBSPDM_DATA_KEY_SCHEDULE, &key_schedule, sizeof(key_schedule)) &&
         set_local(sentry, LIBSPDM_DATA_OTHER_PARAMS_SUPPORT, &other_params, sizeof(other_params)) &&
         set_local(sentry, LIBSPDM_DATA_MAX_DHE_SESSION_COUNT, &dhe_sessions, sizeof(dhe_sessions)) &&
         set_local(sentry, LIBSPDM_DATA_MAX_PSK_SESSION_COUNT, &psk_sessions, sizeof(psk_sessions)) &&
         set_local(sentry, LIBSPDM_DATA_REQUEST_RETRY_TIMES, &retries, sizeof(retries));

    if (ok && config->requester_cert_chain != NULL) {
        uint16_t requester_asym = SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_RSAPSS_3072;
        libspdm_data_parameter_t parameter;

        ok = set_local(sentry, LIBSPDM_DATA_REQ_BASE_ASYM_ALG, &requester_asym, sizeof(requester_asym));

        memset(&parameter, 0, sizeof(parameter));
        parameter.location = LIBSPDM_DATA_LOCATION_LOCAL;
        parameter.additional_data[0] = 0;       /* slot 0 */
        ok = ok && is_success(libspdm_set_data(sentry->spdm,
                                                             LIBSPDM_DATA_LOCAL_PUBLIC_CERT_CHAIN,
                                                             &parameter,
                                                             (void *)config->requester_cert_chain,
                                                             config->requester_cert_chain_size));
    }

    /*
     * NVIDIA's driver does not check the GPU's certificate chain. It leaves
     * that to a remote verifier. The Sentry is the verifier, so it does.
     */
    if (config->profile != NULL)
        libspdm_register_verify_spdm_cert_chain_func(sentry->spdm, check_gpu_chain);
    else
        ok = ok && set_local(sentry, LIBSPDM_DATA_PEER_PUBLIC_ROOT_CERT, config->root_cert, config->root_cert_size);

    return ok;
}

/* What came back must be what NVIDIA's driver accepts in spdmCheckConnection_GH100. */
static bool check_connection(sentry_t *sentry, const sentry_config_t *config)
{
    spdm_version_number_t version;
    uint32_t state, capabilities, measurement_hash, asym, hash;
    uint16_t dhe, aead, key_schedule, requester_asym;
    uint8_t other_params, ct_exponent;

    if (!get_negotiated(sentry, LIBSPDM_DATA_CONNECTION_STATE, &state, sizeof(state)) ||
        state < LIBSPDM_CONNECTION_STATE_NEGOTIATED)
        return fail(sentry, "the connection did not reach the negotiated state");

    if (!get_negotiated(sentry, LIBSPDM_DATA_SPDM_VERSION, &version, sizeof(version)))
        return fail(sentry, "cannot read the negotiated version");
    sentry->spdm_version = (uint8_t)(version >> SPDM_VERSION_NUMBER_SHIFT_BIT);

    if (sentry->spdm_version == SPDM_MESSAGE_VERSION_12) {
        if (!get_negotiated(sentry, LIBSPDM_DATA_OTHER_PARAMS_SUPPORT, &other_params, sizeof(other_params)) ||
            other_params != SPDM_ALGORITHMS_OPAQUE_DATA_FORMAT_1)
            return fail(sentry, "SPDM 1.2 without opaque data format 1");
    }
    else if (sentry->spdm_version != SPDM_MESSAGE_VERSION_11) {
        return fail(sentry, "SPDM version 0x%02x, where NVIDIA's driver accepts only 1.1 and 1.2", sentry->spdm_version);
    }

    if (config->check_ct_exponent) {
        if (!get_negotiated(sentry, LIBSPDM_DATA_CAPABILITY_CT_EXPONENT, &ct_exponent, sizeof(ct_exponent)) ||
            ct_exponent != SENTRY_CT_EXPONENT)
            return fail(sentry, "the responder's CT exponent is %u, not %u", ct_exponent, SENTRY_CT_EXPONENT);
    }

    if (!get_negotiated(sentry, LIBSPDM_DATA_CAPABILITY_FLAGS, &capabilities, sizeof(capabilities)) ||
        capabilities != SENTRY_NVIDIA_RESPONDER_CAPABILITIES)
        return fail(sentry, "responder capabilities 0x%08x, expected 0x%08x",
                    capabilities, (uint32_t)SENTRY_NVIDIA_RESPONDER_CAPABILITIES);

    if (!get_negotiated(sentry, LIBSPDM_DATA_MEASUREMENT_HASH_ALGO, &measurement_hash, sizeof(measurement_hash)) ||
        measurement_hash != SPDM_ALGORITHMS_MEASUREMENT_HASH_ALGO_TPM_ALG_SHA_384)
        return fail(sentry, "measurement hash 0x%x, expected SHA-384", measurement_hash);

    if (!get_negotiated(sentry, LIBSPDM_DATA_BASE_ASYM_ALGO, &asym, sizeof(asym)) ||
        asym != SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_ECDSA_ECC_NIST_P384)
        return fail(sentry, "signature algorithm 0x%x, expected ECDSA P-384", asym);

    if (!get_negotiated(sentry, LIBSPDM_DATA_BASE_HASH_ALGO, &hash, sizeof(hash)) ||
        hash != SPDM_ALGORITHMS_BASE_HASH_ALGO_TPM_ALG_SHA_384)
        return fail(sentry, "hash 0x%x, expected SHA-384", hash);

    if (!get_negotiated(sentry, LIBSPDM_DATA_DHE_NAME_GROUP, &dhe, sizeof(dhe)) ||
        dhe != SPDM_ALGORITHMS_DHE_NAMED_GROUP_SECP_384_R1)
        return fail(sentry, "key exchange group 0x%x, expected secp384r1", dhe);

    if (!get_negotiated(sentry, LIBSPDM_DATA_AEAD_CIPHER_SUITE, &aead, sizeof(aead)) ||
        aead != SPDM_ALGORITHMS_AEAD_CIPHER_SUITE_AES_256_GCM)
        return fail(sentry, "cipher 0x%x, expected AES-256-GCM", aead);

    if (!get_negotiated(sentry, LIBSPDM_DATA_KEY_SCHEDULE, &key_schedule, sizeof(key_schedule)) ||
        key_schedule != SPDM_ALGORITHMS_KEY_SCHEDULE_HMAC_HASH)
        return fail(sentry, "key schedule 0x%x, expected HMAC", key_schedule);

    if (config->requester_cert_chain != NULL) {
        if (!get_negotiated(sentry, LIBSPDM_DATA_REQ_BASE_ASYM_ALG, &requester_asym, sizeof(requester_asym)) ||
            requester_asym != SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_RSAPSS_3072)
            return fail(sentry, "requester signature algorithm 0x%x, expected RSA-PSS 3072", requester_asym);
    }

    return true;
}

/* ---- the public functions ---- */

bool sentry_connect(sentry_t *sentry, const sentry_config_t *config)
{
    libspdm_return_t status;
    void *self = sentry;

    memset(sentry, 0, sizeof(*sentry));

    if (config->transport == NULL ||
        (config->profile == NULL && (config->root_cert == NULL || config->root_cert_size == 0)))
        return fail(sentry, "a transport, and a root certificate or a profile, are required");
    sentry->profile = config->profile;
    if (config->transport->buffer_size > SENTRY_BUFFER_SIZE)
        return fail(sentry, "the transport's buffer is larger than the Sentry's");

    sentry->spdm = calloc(1, libspdm_get_context_size());
    if (sentry->spdm == NULL)
        return fail(sentry, "out of memory");

    status = libspdm_init_context(sentry->spdm);
    if (not_success(status))
        return fail(sentry, "libspdm_init_context: 0x%08x", (unsigned)status);

    /* Before anything that may call back into the buffer functions. */
    libspdm_set_data(sentry->spdm, LIBSPDM_DATA_APP_CONTEXT_DATA, NULL, &self, sizeof(self));

    libspdm_register_device_io_func(sentry->spdm, config->transport->send, config->transport->receive);
    libspdm_register_transport_layer_func(sentry->spdm,
                                          config->transport->max_message_size,
                                          config->transport->header_size,
                                          config->transport->tail_size,
                                          config->transport->encode,
                                          config->transport->decode);
    libspdm_register_device_buffer_func(sentry->spdm,
                                        config->transport->buffer_size, config->transport->buffer_size,
                                        acquire_buffer, release_buffer,
                                        acquire_buffer, release_buffer);

    sentry->scratch_size = libspdm_get_sizeof_required_scratch_buffer(sentry->spdm);
    sentry->scratch = calloc(1, sentry->scratch_size);
    if (sentry->scratch == NULL)
        return fail(sentry, "out of memory");
    libspdm_set_scratch_buffer(sentry->spdm, sentry->scratch, sentry->scratch_size);

    if (!libspdm_check_context(sentry->spdm))
        return fail(sentry, "libspdm does not accept the buffer sizes");

    if (!apply_settings(sentry, config))
        return fail(sentry, "libspdm refused a setting");

    /* GET_VERSION, GET_CAPABILITIES, NEGOTIATE_ALGORITHMS. */
    status = libspdm_init_connection(sentry->spdm, false);
    if (not_success(status))
        return fail(sentry, "version, capabilities and algorithms: 0x%08x", (unsigned)status);

    if (!check_connection(sentry, config))
        return false;

    /* GET_CERTIFICATE, slot 0. The chain is checked against the root or the profile given above. */
    sentry->cert_chain_size = sizeof(sentry->cert_chain);
    status = libspdm_get_certificate(sentry->spdm, NULL, 0, &sentry->cert_chain_size, sentry->cert_chain);
    if (not_success(status) && sentry->profile != NULL && sentry->chain_report.reason[0] != '\0')
        return fail(sentry, "the GPU's certificate chain: %s", sentry->chain_report.reason);
    if (not_success(status))
        return fail(sentry, "the GPU's certificate chain: 0x%08x", (unsigned)status);

    return true;
}

bool sentry_start_session(sentry_t *sentry)
{
    libspdm_return_t status;

    /* As spdmStart_IMPL: no measurement summary hash, slot 0, no session policy. */
    status = libspdm_start_session(sentry->spdm, false, NULL, 0,
                                   SPDM_KEY_EXCHANGE_REQUEST_NO_MEASUREMENT_SUMMARY_HASH,
                                   0, 0,
                                   &sentry->session_id, &sentry->heartbeat_period, NULL);
    if (not_success(status))
        return fail(sentry, "key exchange: 0x%08x", (unsigned)status);

    sentry->in_session = true;
    sentry->key_taken = false;
    return true;
}

bool sentry_get_measurements(sentry_t *sentry,
                             uint8_t *record, uint32_t *record_size, uint8_t *block_count)
{
    libspdm_return_t status;
    uint8_t content_changed = 0;

    if (!sentry->in_session)
        return fail(sentry, "no session");

    status = libspdm_get_measurement(sentry->spdm, &sentry->session_id,
                                     SPDM_GET_MEASUREMENTS_REQUEST_ATTRIBUTES_GENERATE_SIGNATURE,
                                     SPDM_GET_MEASUREMENTS_REQUEST_MEASUREMENT_OPERATION_ALL_MEASUREMENTS,
                                     0, &content_changed, block_count, record_size, record);
    if (not_success(status))
        return fail(sentry, "measurements: 0x%08x", (unsigned)status);

    return true;
}

bool sentry_take_export_master_key(sentry_t *sentry, uint8_t export_master_key[NV_KEY_SIZE])
{
    uint8_t secret[64];     /* room for the largest SPDM hash */
    size_t secret_size = sizeof(secret);
    void *secured;
    bool ok;

    if (!sentry->in_session)
        return fail(sentry, "no session");
    if (sentry->key_taken)
        return fail(sentry, "the export master key was already taken");

    secured = libspdm_get_secured_message_context_via_session_id(sentry->spdm, sentry->session_id);
    if (secured == NULL)
        return fail(sentry, "libspdm has no such session");

    if (!libspdm_secured_message_export_master_secret(secured, secret, &secret_size))
        return fail(sentry, "libspdm did not give the export master secret");
    libspdm_secured_message_clear_export_master_secret(secured);
    sentry->key_taken = true;

    ok = nv_export_master_key(secret, secret_size, export_master_key);
    nv_wipe(secret, sizeof(secret));
    if (!ok)
        return fail(sentry, "the export master secret is only %zu bytes", secret_size);

    return true;
}

bool sentry_heartbeat(sentry_t *sentry)
{
    libspdm_return_t status;

    if (!sentry->in_session)
        return fail(sentry, "no session");

    status = libspdm_heartbeat(sentry->spdm, sentry->session_id);
    if (not_success(status))
        return fail(sentry, "heartbeat: 0x%08x", (unsigned)status);

    return true;
}

bool sentry_key_update(sentry_t *sentry)
{
    libspdm_return_t status;

    if (!sentry->in_session)
        return fail(sentry, "no session");

    /* Both directions, as spdmCheckAndExecuteKeyUpdate_GH100. */
    status = libspdm_key_update(sentry->spdm, sentry->session_id, false);
    if (not_success(status))
        return fail(sentry, "key update: 0x%08x", (unsigned)status);

    return true;
}

bool sentry_application_message(sentry_t *sentry,
                                const void *request, size_t request_size,
                                void *response, size_t *response_size)
{
    libspdm_return_t status;

    if (!sentry->in_session)
        return fail(sentry, "no session");

    status = libspdm_send_receive_data(sentry->spdm, &sentry->session_id, true,
                                       request, request_size, response, response_size);
    if (not_success(status))
        return fail(sentry, "application message: 0x%08x", (unsigned)status);

    return true;
}

bool sentry_end_session(sentry_t *sentry)
{
    libspdm_return_t status;

    if (!sentry->in_session)
        return true;

    status = libspdm_stop_session(sentry->spdm, sentry->session_id, 0);
    sentry->in_session = false;
    if (not_success(status))
        return fail(sentry, "end of session: 0x%08x", (unsigned)status);

    return true;
}

void sentry_close(sentry_t *sentry)
{
    if (sentry->spdm != NULL) {
        libspdm_deinit_context(sentry->spdm);
        nv_wipe(sentry->spdm, libspdm_get_context_size());
        free(sentry->spdm);
        sentry->spdm = NULL;
    }
    if (sentry->scratch != NULL) {
        nv_wipe(sentry->scratch, sentry->scratch_size);
        free(sentry->scratch);
        sentry->scratch = NULL;
    }
    nv_wipe(sentry->buffer, sizeof(sentry->buffer));
    sentry->in_session = false;
}
