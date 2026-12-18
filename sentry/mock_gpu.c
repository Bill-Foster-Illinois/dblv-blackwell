/*
 * A mock GPU: an SPDM responder that answers the way NVIDIA's driver requires
 * a GPU to answer, with every message in NVIDIA's framing.
 *
 * Usage:
 *     mock_gpu [--port N] [--spdm 1.1|1.2] [--no-mutual-auth]
 *              [--ct-exponent N] [--fault NAME] [--gpu DIR]
 *
 * Run it from libspdm's unit_test/sample_key directory. It identifies itself
 * with DMTF's sample certificates and measurements, not NVIDIA's.
 *
 * --gpu DIR gives it the shape of a real GPU, with test keys made by
 * nvidia_profile/make_test_profiles.sh. DIR holds:
 *     chain.der          the two certificates it sends, as a real GPU sends
 *                        only the end of its chain
 *     ak.key.pem         the key of the last one, which it signs with
 *     requester.der      if present, it asks the requester to prove who it
 *     requester.key.pem  is, as Hopper does. The requester must offer exactly
 *                        these bytes, as plain DER, and sign with this key.
 * The real GPU must accept a certificate that does not hold the key the
 * driver signs with (see nvidia_profile/). DMTF's responder cannot read a
 * plain certificate where it expects an SPDM chain, so here the mock steps in
 * and supplies the key itself (mock_get_requester_public_key). How the real
 * firmware does it is not known.
 *
 * It is DMTF libspdm 3.5.0's responder with these settings, taken from
 * spdmCheckConnection_GH100 in NVIDIA's driver:
 *     capabilities   exactly the ten the driver insists on
 *     algorithms     SHA-384, ECDSA P-384, ECDHE secp384r1, AES-256-GCM
 *     CT exponent    31
 * As on Hopper, it asks the requester to prove who it is, unless told not to.
 *
 * It is not NVIDIA's firmware and shares no code with it. It shows that the
 * Sentry and a standard responder agree when they use NVIDIA's framing. What
 * the real firmware does beyond what the driver's source shows is unknown.
 *
 * --fault makes it misbehave once, so that the tests can see the Sentry refuse:
 *     bad-version   a header with version 0x11
 *     bad-size      a header that claims 4 more bytes than were sent
 *     bad-type      a header with message type 7
 *     too-long      more bytes than the shared buffer holds
 *     flip-bit      one bit changed in the first secured message
 *     replay        the third secured message replaced by a copy of the second
 *
 * It serves one connection on 127.0.0.1 and exits.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "library/spdm_responder_lib.h"
#include "hal/library/cryptlib.h"
#include "library/spdm_secured_message_lib.h"

#include "library/spdm_crypt_lib.h"

#include "nv_framing.h"
#include "nv_keys.h"
#include "nv_link.h"
#include "test_support.h"
#include "transport_nv.h"

/* In libspdm 3.5.0's mbedtls back end (os_stub/cryptlib_mbedtls/pem/pem.c), but in none of its headers. */
bool libspdm_rsa_get_private_key_from_pem(const uint8_t *pem_data, size_t pem_size, const char *password,
                                          void **rsa_context);

/* SPDM_CAPABILITIES_FLAGS_GH100, written out again here and not shared with the Sentry. */
#define GPU_CAPABILITIES                                    \
    (SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_CERT_CAP |        \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MEAS_CAP_SIG |    \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MEAS_FRESH_CAP |  \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_ENCRYPT_CAP |     \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MAC_CAP |         \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_KEY_EX_CAP |      \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_KEY_UPD_CAP |     \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_ENCAP_CAP |       \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_MUT_AUTH_CAP |    \
     SPDM_GET_CAPABILITIES_RESPONSE_FLAGS_HBEAT_CAP)

#define HEARTBEAT_PERIOD_SECONDS    4           /* SPDM_DEFAULT_HEARTBEAT_PERIOD_IN_SEC */

/* NVIDIA's application messages (rmspdmvendordef.h). */
#define NV_COMMAND_KEYMGR_NVLE      0x00000000u
#define NV_ANSWER_SUCCESS           0x80000000u
#define NV_ANSWER_ERROR             0xFFFFFFFFu
#define NV_ERR_NOT_SUPPORTED        0x00000056u

static int link_socket = -1;
static bool link_closed;

static uint8_t buffer[NV_FRAME_MAX_SIZE];
static bool buffer_in_use;
static uint8_t requester_chain_buffer[0x10000];

static const char *fault = "none";
static bool fault_done;
static uint8_t previous_secured[NV_FRAME_MAX_SIZE];
static size_t previous_secured_size;
static unsigned secured_sent;

static unsigned received[3], sent[3];   /* frames by type: plain, secured, application */

/* ---- the link ---- */

static void count(unsigned *counts, const uint8_t *frame, size_t size)
{
    uint32_t type, payload_size, version;

    if (size < NV_FRAME_HEADER_SIZE)
        return;
    nv_frame_read_header(frame, &type, &payload_size, &version);
    if (type <= NV_FRAME_APPLICATION)
        counts[type]++;
}

static bool is_fault(const char *name)
{
    return !fault_done && strcmp(fault, name) == 0;
}

static libspdm_return_t gpu_send(void *spdm_context, size_t size, const void *message, uint64_t timeout)
{
    static uint8_t frame[NV_FRAME_MAX_SIZE];
    uint32_t type, payload_size, version;
    bool ok;

    (void)spdm_context;
    (void)timeout;
    if (size < NV_FRAME_HEADER_SIZE || size > sizeof(frame))
        return LIBSPDM_STATUS_SEND_FAIL;

    memcpy(frame, message, size);
    nv_frame_read_header(frame, &type, &payload_size, &version);
    count(sent, frame, size);

    if (is_fault("bad-version")) {
        nv_frame_write_header(frame, type, payload_size, 0x11);
        fault_done = true;
    }
    else if (is_fault("bad-size")) {
        nv_frame_write_header(frame, type, payload_size + 4, version);
        fault_done = true;
    }
    else if (is_fault("bad-type")) {
        nv_frame_write_header(frame, 7, payload_size, version);
        fault_done = true;
    }
    else if (is_fault("too-long")) {
        static uint8_t junk[4 + 2 * NV_FRAME_MAX_SIZE];

        memset(junk, 0xA5, sizeof(junk));
        junk[0] = 0x00;
        junk[1] = 0x24;     /* length 0x2400, little-endian */
        junk[2] = 0x00;
        junk[3] = 0x00;
        fault_done = true;
        ok = send(link_socket, junk, sizeof(junk), MSG_NOSIGNAL) == (ssize_t)sizeof(junk);
        return ok ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_SEND_FAIL;
    }

    if (type == NV_FRAME_SECURED) {
        secured_sent++;
        if (is_fault("flip-bit")) {
            frame[size - 1] ^= 0x01;
            fault_done = true;
        }
        else if (is_fault("replay") && secured_sent == 3) {
            fault_done = true;
            ok = nv_link_send(link_socket, previous_secured, previous_secured_size);
            return ok ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_SEND_FAIL;
        }
        memcpy(previous_secured, frame, size);
        previous_secured_size = size;
    }

    ok = nv_link_send(link_socket, frame, size);
    return ok ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_SEND_FAIL;
}

static libspdm_return_t gpu_receive(void *spdm_context, size_t *size, void **message, uint64_t timeout)
{
    (void)spdm_context;
    (void)timeout;
    if (!nv_link_receive(link_socket, *message, size)) {
        link_closed = true;
        return LIBSPDM_STATUS_RECEIVE_FAIL;
    }
    count(received, *message, *size);
    return LIBSPDM_STATUS_SUCCESS;
}

static libspdm_return_t acquire_buffer(void *spdm_context, void **out)
{
    (void)spdm_context;
    if (buffer_in_use)
        return LIBSPDM_STATUS_ACQUIRE_FAIL;
    buffer_in_use = true;
    *out = buffer;
    return LIBSPDM_STATUS_SUCCESS;
}

static void release_buffer(void *spdm_context, const void *in)
{
    (void)spdm_context;
    (void)in;
    buffer_in_use = false;
}

/* ---- what the GPU side does inside a session ---- */

static void write_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

/* libspdm hands over what it does not handle itself: here, NVIDIA's application messages. */
static libspdm_return_t answer_other(void *spdm_context, const uint32_t *session_id, bool is_app_message,
                                     size_t request_size, const void *request,
                                     size_t *response_size, void *response)
{
    const uint8_t *command = request;
    uint32_t type;

    if (!is_app_message || session_id == NULL || request_size < 4 || *response_size < 8)
        return libspdm_generate_error_response(spdm_context, SPDM_ERROR_CODE_UNSUPPORTED_REQUEST, 0,
                                               response_size, response);

    type = (uint32_t)command[0] | ((uint32_t)command[1] << 8) | ((uint32_t)command[2] << 16) | ((uint32_t)command[3] << 24);
    printf("application message: command 0x%08x, %zu bytes\n", type, request_size);

    if (type == NV_COMMAND_KEYMGR_NVLE) {
        write_le32(response, NV_ANSWER_SUCCESS);
        *response_size = 4;
    }
    else {
        write_le32(response, NV_ANSWER_ERROR);
        write_le32((uint8_t *)response + 4, NV_ERR_NOT_SUPPORTED);
        *response_size = 8;
    }
    return LIBSPDM_STATUS_SUCCESS;
}

/* When the session is established, derive the keys the GPU would, and show their fingerprints. */
static void session_changed(void *spdm_context, uint32_t session_id, libspdm_session_state_t state)
{
    uint8_t secret[64];
    uint8_t export_master_key[NV_KEY_SIZE];
    size_t secret_size = sizeof(secret);
    void *secured;

    if (state == LIBSPDM_SESSION_STATE_NOT_STARTED) {
        printf("session 0x%08x ended\n", session_id);
        return;
    }
    if (state != LIBSPDM_SESSION_STATE_ESTABLISHED)
        return;

    printf("session 0x%08x established\n", session_id);
    secured = libspdm_get_secured_message_context_via_session_id(spdm_context, session_id);
    if (secured == NULL ||
        !libspdm_secured_message_export_master_secret(secured, secret, &secret_size) ||
        !nv_export_master_key(secret, secret_size, export_master_key)) {
        printf("the mock GPU could not read its own session secret\n");
        return;
    }
    printf("keys the GPU side derives:\n");
    test_print_key_fingerprints(export_master_key);
    nv_wipe(secret, sizeof(secret));
    nv_wipe(export_master_key, sizeof(export_master_key));
}

/* ---- setup ---- */

static bool set_local(void *spdm, libspdm_data_type_t type, uint8_t slot, const void *value, size_t size)
{
    libspdm_data_parameter_t parameter;

    memset(&parameter, 0, sizeof(parameter));
    parameter.location = LIBSPDM_DATA_LOCATION_LOCAL;
    parameter.additional_data[0] = slot;
    return libspdm_set_data(spdm, type, &parameter, (void *)value, size) == LIBSPDM_STATUS_SUCCESS;
}

/* ---- the shape of a real GPU (--gpu DIR) ---- */

static const char *gpu_dir;             /* NULL: DMTF's sample chain */
static uint8_t *driver_certificate;     /* what the requester must offer, when it must */
static size_t driver_certificate_size;
static void *driver_key_pem;            /* the key it must sign with */
static size_t driver_key_pem_size;

static bool read_in(const char *name, void **data, size_t *size)
{
    char path[600];

    snprintf(path, sizeof(path), "%s/%s", gpu_dir, name);
    return libspdm_read_input_file(path, data, size);
}

/* Set up the shape. Returns false if DIR is not a GPU folder. */
static bool shape_like_gpu(void)
{
    char chain[600], key[600];
    FILE *file;

    snprintf(chain, sizeof(chain), "%s/chain.der", gpu_dir);
    snprintf(key, sizeof(key), "%s/ak.key.pem", gpu_dir);
    if ((file = fopen(chain, "rb")) == NULL || fclose(file) != 0 || (file = fopen(key, "rb")) == NULL || fclose(file) != 0)
        return false;

    /* The sample library reads its key under this name. Give it the GPU's instead. */
    if (!test_redirect_file("ecp384/end_responder.key", key))
        return false;

    /* Mutual authentication, as on Hopper, when the folder has the driver's identity. */
    if (read_in("requester.der", (void **)&driver_certificate, &driver_certificate_size) &&
        !read_in("requester.key.pem", &driver_key_pem, &driver_key_pem_size))
        return false;
    return true;
}

/*
 * The chain in SPDM's form: a 4-byte header, a root hash, the certificates.
 * DMTF's sample library would refuse it, since it does not start at a root.
 * For the root hash it uses the hash of the first certificate. What a real
 * GPU puts there is not known, and the Sentry does not rely on it.
 */
static bool gpu_chain(uint32_t hash, void **chain, size_t *chain_size)
{
    void *certs = NULL;
    size_t certs_size = 0, hash_size = libspdm_get_hash_size(hash);
    const uint8_t *first;
    size_t first_size;
    uint8_t *whole;

    if (!read_in("chain.der", &certs, &certs_size) ||
        !libspdm_x509_get_cert_from_cert_chain(certs, certs_size, 0, &first, &first_size))
        return false;
    *chain_size = sizeof(spdm_cert_chain_t) + hash_size + certs_size;
    whole = malloc(*chain_size);
    if (whole == NULL || *chain_size > 0xffff)
        return false;
    ((spdm_cert_chain_t *)whole)->length = (uint16_t)*chain_size;
    ((spdm_cert_chain_t *)whole)->reserved = 0;
    if (!libspdm_hash_all(hash, first, first_size, whole + sizeof(spdm_cert_chain_t)))
        return false;
    memcpy(whole + sizeof(spdm_cert_chain_t) + hash_size, certs, certs_size);
    free(certs);
    *chain = whole;
    return true;
}

/* libspdm hands the requester's "chain" here. It must be exactly the driver's certificate. */
static bool accept_driver_certificate(void *spdm_context, uint8_t slot_id, size_t size, const void *chain,
                                      const void **trust_anchor, size_t *trust_anchor_size)
{
    (void)spdm_context;
    (void)slot_id;
    (void)trust_anchor;
    (void)trust_anchor_size;

    if (size == driver_certificate_size && memcmp(chain, driver_certificate, size) == 0) {
        printf("the requester offered the expected %zu-byte certificate, as plain DER\n", size);
        return true;
    }
    printf("the requester offered %zu bytes that are not the expected certificate\n", size);
    return false;
}

/*
 * libspdm's responder, when it has received the requester's certificate
 * chain, takes the requester's public key from the last certificate in it
 * (libspdm_rsp_encap_get_certificate.c). The build compiles that one DMTF
 * file for the mock with the call renamed to this function. Given the
 * driver's certificate, which does not hold the key the driver signs with,
 * it supplies that key. Anything else goes to libspdm as usual.
 */
bool mock_get_requester_public_key(uint32_t base_hash_algo, uint32_t base_asym_alg,
                                   uint8_t *cert_chain_data, size_t cert_chain_data_size, void **public_key);

bool mock_get_requester_public_key(uint32_t base_hash_algo, uint32_t base_asym_alg,
                                   uint8_t *cert_chain_data, size_t cert_chain_data_size, void **public_key)
{
    if (driver_certificate != NULL && cert_chain_data_size == driver_certificate_size &&
        memcmp(cert_chain_data, driver_certificate, cert_chain_data_size) == 0) {
        bool ok = libspdm_rsa_get_private_key_from_pem(driver_key_pem, driver_key_pem_size, NULL, public_key);

        printf("the mock supplies the driver's RSA key for that certificate: %s\n", ok ? "done" : "FAILED");
        return ok;
    }

    return libspdm_get_leaf_cert_public_key_from_cert_chain(base_hash_algo, base_asym_alg, cert_chain_data,
                                                            cert_chain_data_size, public_key);
}

static void *gpu_init(uint8_t spdm_version, bool mutual_auth, uint8_t ct_exponent)
{
    void *spdm = calloc(1, libspdm_get_context_size());
    void *scratch;
    size_t scratch_size;
    spdm_version_number_t version = (spdm_version_number_t)spdm_version << SPDM_VERSION_NUMBER_SHIFT_BIT;
    uint32_t capabilities = GPU_CAPABILITIES;
    uint8_t measurement_spec = SPDM_MEASUREMENT_SPECIFICATION_DMTF;
    uint32_t measurement_hash = SPDM_ALGORITHMS_MEASUREMENT_HASH_ALGO_TPM_ALG_SHA_384;
    uint32_t asym = SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_ECDSA_ECC_NIST_P384;
    uint32_t hash = SPDM_ALGORITHMS_BASE_HASH_ALGO_TPM_ALG_SHA_384;
    uint16_t dhe = SPDM_ALGORITHMS_DHE_NAMED_GROUP_SECP_384_R1;
    uint16_t aead = SPDM_ALGORITHMS_AEAD_CIPHER_SUITE_AES_256_GCM;
    uint16_t requester_asym = SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_RSAPSS_3072;
    uint16_t key_schedule = SPDM_ALGORITHMS_KEY_SCHEDULE_HMAC_HASH;
    uint8_t other_params = SPDM_ALGORITHMS_OPAQUE_DATA_FORMAT_1;
    uint8_t heartbeat_period = HEARTBEAT_PERIOD_SECONDS;
    uint8_t slot_mask = 0x01;
    void *chain = NULL;
    size_t chain_size = 0;

    if (spdm == NULL || libspdm_init_context(spdm) != LIBSPDM_STATUS_SUCCESS)
        return NULL;

    /* The same sizes as the driver's end: a 0x1200-byte buffer, 12 bytes of it header. */
    libspdm_register_device_io_func(spdm, gpu_send, gpu_receive);
    libspdm_register_transport_layer_func(spdm, NV_FRAME_MAX_PAYLOAD, NV_FRAME_HEADER_SIZE, 0,
                                          nv_framing_encode, nv_framing_decode);
    libspdm_register_device_buffer_func(spdm, NV_FRAME_MAX_SIZE, NV_FRAME_MAX_SIZE,
                                        acquire_buffer, release_buffer, acquire_buffer, release_buffer);

    scratch_size = libspdm_get_sizeof_required_scratch_buffer(spdm);
    scratch = calloc(1, scratch_size);
    if (scratch == NULL)
        return NULL;
    libspdm_set_scratch_buffer(spdm, scratch, scratch_size);
    libspdm_register_cert_chain_buffer(spdm, requester_chain_buffer, sizeof(requester_chain_buffer));

    if (!libspdm_check_context(spdm)) {
        fprintf(stderr, "error: libspdm does not accept the buffer sizes\n");
        return NULL;
    }

    if (!set_local(spdm, LIBSPDM_DATA_SPDM_VERSION, 0, &version, sizeof(version)) ||
        !set_local(spdm, LIBSPDM_DATA_CAPABILITY_CT_EXPONENT, 0, &ct_exponent, sizeof(ct_exponent)) ||
        !set_local(spdm, LIBSPDM_DATA_CAPABILITY_FLAGS, 0, &capabilities, sizeof(capabilities)) ||
        !set_local(spdm, LIBSPDM_DATA_MEASUREMENT_SPEC, 0, &measurement_spec, sizeof(measurement_spec)) ||
        !set_local(spdm, LIBSPDM_DATA_MEASUREMENT_HASH_ALGO, 0, &measurement_hash, sizeof(measurement_hash)) ||
        !set_local(spdm, LIBSPDM_DATA_BASE_ASYM_ALGO, 0, &asym, sizeof(asym)) ||
        !set_local(spdm, LIBSPDM_DATA_BASE_HASH_ALGO, 0, &hash, sizeof(hash)) ||
        !set_local(spdm, LIBSPDM_DATA_DHE_NAME_GROUP, 0, &dhe, sizeof(dhe)) ||
        !set_local(spdm, LIBSPDM_DATA_AEAD_CIPHER_SUITE, 0, &aead, sizeof(aead)) ||
        !set_local(spdm, LIBSPDM_DATA_REQ_BASE_ASYM_ALG, 0, &requester_asym, sizeof(requester_asym)) ||
        !set_local(spdm, LIBSPDM_DATA_KEY_SCHEDULE, 0, &key_schedule, sizeof(key_schedule)) ||
        !set_local(spdm, LIBSPDM_DATA_OTHER_PARAMS_SUPPORT, 0, &other_params, sizeof(other_params)) ||
        !set_local(spdm, LIBSPDM_DATA_HEARTBEAT_PERIOD, 0, &heartbeat_period, sizeof(heartbeat_period))) {
        fprintf(stderr, "error: libspdm refused a setting\n");
        return NULL;
    }

    /*
     * Who the mock GPU says it is: DMTF's sample P-384 chain, or with --gpu
     * the end of a chain, as a real GPU sends it. The sample library signs.
     */
    if (gpu_dir != NULL && !gpu_chain(hash, &chain, &chain_size)) {
        fprintf(stderr, "error: cannot read %s/chain.der\n", gpu_dir);
        return NULL;
    }
    if ((chain == NULL && !libspdm_read_responder_public_certificate_chain(hash, asym, &chain, &chain_size, NULL, NULL)) ||
        !set_local(spdm, LIBSPDM_DATA_LOCAL_PUBLIC_CERT_CHAIN, 0, chain, chain_size) ||
        !set_local(spdm, LIBSPDM_DATA_LOCAL_SUPPORTED_SLOT_MASK, 0, &slot_mask, sizeof(slot_mask))) {
        fprintf(stderr, "error: cannot read the sample certificates. Run from libspdm/unit_test/sample_key.\n");
        return NULL;
    }

    if (mutual_auth && gpu_dir != NULL) {
        uint8_t request = SPDM_KEY_EXCHANGE_RESPONSE_MUT_AUTH_REQUESTED_WITH_ENCAP_REQUEST;

        libspdm_register_verify_spdm_cert_chain_func(spdm, accept_driver_certificate);
        if (!set_local(spdm, LIBSPDM_DATA_MUT_AUTH_REQUESTED, 0, &request, sizeof(request))) {
            fprintf(stderr, "error: cannot set up mutual authentication\n");
            return NULL;
        }
    }
    else if (mutual_auth) {
        uint8_t request = SPDM_KEY_EXCHANGE_RESPONSE_MUT_AUTH_REQUESTED_WITH_ENCAP_REQUEST;
        void *requester_root_chain = NULL, *digest = NULL;
        size_t requester_root_chain_size = 0, digest_size = 0, root_size = 0;
        const uint8_t *root = NULL;

        /* The sample file is a root wrapped as an SPDM certificate chain: a header, a digest, the certificate. */
        if (!libspdm_read_requester_root_public_certificate(hash, requester_asym,
                                                            &requester_root_chain, &requester_root_chain_size,
                                                            &digest, &digest_size) ||
            !libspdm_x509_get_cert_from_cert_chain(
                (const uint8_t *)requester_root_chain + sizeof(spdm_cert_chain_t) + digest_size,
                requester_root_chain_size - sizeof(spdm_cert_chain_t) - digest_size,
                0, &root, &root_size) ||
            !set_local(spdm, LIBSPDM_DATA_PEER_PUBLIC_ROOT_CERT, 0, root, root_size) ||
            !set_local(spdm, LIBSPDM_DATA_MUT_AUTH_REQUESTED, 0, &request, sizeof(request))) {
            fprintf(stderr, "error: cannot set up mutual authentication\n");
            return NULL;
        }
    }

    libspdm_register_get_response_func(spdm, answer_other);
    libspdm_register_session_state_callback_func(spdm, session_changed);
    return spdm;
}

static bool wait_for_sentry(uint16_t port)
{
    struct sockaddr_in where;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;

    if (listener < 0)
        return false;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    where.sin_addr.s_addr = htonl(INADDR_LOOPBACK);     /* this machine only */
    if (bind(listener, (struct sockaddr *)&where, sizeof(where)) != 0 || listen(listener, 1) != 0) {
        close(listener);
        return false;
    }
    printf("listening on 127.0.0.1:%u\n", port);
    fflush(stdout);

    link_socket = accept(listener, NULL, NULL);
    close(listener);
    if (link_socket < 0)
        return false;
    setsockopt(link_socket, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return true;
}

int main(int argc, char **argv)
{
    uint16_t port = TRANSPORT_NV_DEFAULT_PORT;
    uint8_t spdm_version = SPDM_MESSAGE_VERSION_11;
    uint8_t ct_exponent = 31;
    bool mutual_auth = true;
    void *spdm;
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--spdm") == 0 && i + 1 < argc && strcmp(argv[i + 1], "1.1") == 0)
            spdm_version = SPDM_MESSAGE_VERSION_11, i++;
        else if (strcmp(argv[i], "--spdm") == 0 && i + 1 < argc && strcmp(argv[i + 1], "1.2") == 0)
            spdm_version = SPDM_MESSAGE_VERSION_12, i++;
        else if (strcmp(argv[i], "--no-mutual-auth") == 0)
            mutual_auth = false;
        else if (strcmp(argv[i], "--ct-exponent") == 0 && i + 1 < argc)
            ct_exponent = (uint8_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--fault") == 0 && i + 1 < argc)
            fault = argv[++i];
        else if (strcmp(argv[i], "--gpu") == 0 && i + 1 < argc)
            gpu_dir = argv[++i];
        else {
            fprintf(stderr, "usage: mock_gpu [--port N] [--spdm 1.1|1.2] [--no-mutual-auth] "
                            "[--ct-exponent N] [--fault NAME] [--gpu DIR]\n");
            return 2;
        }
    }

    if (gpu_dir != NULL) {
        if (!shape_like_gpu()) {
            fprintf(stderr, "error: %s must hold chain.der and ak.key.pem, and requester.key.pem with requester.der\n",
                    gpu_dir);
            return 2;
        }
        /* As in the driver: mutual authentication goes with the chip. */
        mutual_auth = mutual_auth && driver_certificate != NULL;
        printf("mock GPU shaped like a real one: %s\n", gpu_dir);
    }

    spdm = gpu_init(spdm_version, mutual_auth, ct_exponent);
    if (spdm == NULL)
        return 2;

    printf("mock GPU: SPDM %u.%u, mutual authentication %s, CT exponent %u, fault %s\n",
           spdm_version >> 4, spdm_version & 0xf, mutual_auth ? "asked for" : "not asked for", ct_exponent, fault);

    if (!wait_for_sentry(port)) {
        fprintf(stderr, "error: cannot listen on port %u\n", port);
        return 2;
    }

    /* Answer one request at a time until the Sentry hangs up. */
    while (!link_closed)
        libspdm_responder_dispatch_message(spdm);

    close(link_socket);
    printf("frames received: %u plain, %u secured, %u application\n", received[0], received[1], received[2]);
    printf("frames sent:     %u plain, %u secured, %u application\n", sent[0], sent[1], sent[2]);
    return 0;
}
