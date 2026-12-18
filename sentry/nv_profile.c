/* A Sentry's profile of a real NVIDIA GPU. See nv_profile.h. */

#include "nv_profile.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hal/library/cryptlib.h"
#include "industry_standard/spdm.h"
#include "library/spdm_crypt_lib.h"

/* In libspdm 3.5.0's mbedtls back end (os_stub/cryptlib_mbedtls/pem/pem.c), but in none of its headers. */
bool libspdm_rsa_get_private_key_from_pem(const uint8_t *pem_data, size_t pem_size, const char *password,
                                          void **rsa_context);

static bool read_path(const char *path, uint8_t **data, size_t *size)
{
    FILE *file;
    long length;

    file = fopen(path, "rb");
    if (file == NULL)
        return false;
    fseek(file, 0, SEEK_END);
    length = ftell(file);
    fseek(file, 0, SEEK_SET);
    *data = malloc(length > 0 ? (size_t)length : 1);
    if (*data == NULL || length <= 0 || fread(*data, 1, (size_t)length, file) != (size_t)length) {
        free(*data);
        *data = NULL;
        fclose(file);
        return false;
    }
    fclose(file);
    *size = (size_t)length;
    return true;
}

static bool read_file(const char *folder, const char *name, uint8_t **data, size_t *size)
{
    char path[600];

    snprintf(path, sizeof(path), "%s/%s", folder, name);
    return read_path(path, data, size);
}

static bool say(char *error, size_t error_size, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    vsnprintf(error, error_size, format, args);
    va_end(args);
    return false;
}

/* The length of the DER element at the start of data, header included, or 0. */
static size_t der_length(const uint8_t *data, size_t size)
{
    size_t length, count, i;

    if (size < 2 || data[0] != 0x30)
        return 0;
    if (data[1] < 0x80)
        return 2 + (size_t)data[1];
    count = data[1] & 0x7f;
    if (count == 0 || count > 3 || size < 2 + count)
        return 0;
    for (length = 0, i = 0; i < count; i++)
        length = (length << 8) | data[2 + i];
    return 2 + count + length;
}

static bool is_one_certificate(const uint8_t *data, size_t size)
{
    const uint8_t *cert;
    size_t cert_size;

    return der_length(data, size) == size &&
           libspdm_x509_get_cert_from_cert_chain(data, size, 0, &cert, &cert_size) && cert_size == size;
}

bool nv_profile_load(nv_profile_t *profile, const char *folder, char *error, size_t error_size)
{
    uint8_t *text = NULL, *l2 = NULL, *l3 = NULL;
    size_t text_size = 0, l2_size = 0, l3_size = 0;
    char line[128];
    const char *p, *end;

    memset(profile, 0, sizeof(*profile));

    if (!read_file(folder, "profile.txt", &text, &text_size))
        return say(error, error_size, "%s/profile.txt cannot be read", folder);

    /* Lines of "name value". */
    for (p = (const char *)text, end = p + text_size; p < end; ) {
        const char *newline = memchr(p, '\n', (size_t)(end - p));
        size_t length = (size_t)((newline ? newline : end) - p);

        if (length < sizeof(line)) {
            memcpy(line, p, length);
            line[length] = '\0';
            if (strncmp(line, "chip ", 5) == 0)
                snprintf(profile->chip, sizeof(profile->chip), "%s", line + 5);
            else if (strcmp(line, "mutual_auth yes") == 0)
                profile->mutual_auth = true;
        }
        p += length + 1;
    }
    free(text);

    if (profile->chip[0] == '\0')
        return say(error, error_size, "%s/profile.txt names no chip", folder);

    if (!read_file(folder, "l1.der", &profile->root, &profile->root_size) ||
        !read_file(folder, "l2.der", &l2, &l2_size) || !read_file(folder, "l3.der", &l3, &l3_size)) {
        free(l2);
        free(l3);
        nv_profile_free(profile);
        return say(error, error_size, "%s must hold l1.der, l2.der and l3.der", folder);
    }

    if (!is_one_certificate(profile->root, profile->root_size) ||
        !is_one_certificate(l2, l2_size) || !is_one_certificate(l3, l3_size)) {
        free(l2);
        free(l3);
        nv_profile_free(profile);
        return say(error, error_size, "%s: l1.der, l2.der and l3.der must each be one DER certificate", folder);
    }

    profile->intermediates = malloc(l2_size + l3_size);
    if (profile->intermediates == NULL) {
        free(l2);
        free(l3);
        nv_profile_free(profile);
        return say(error, error_size, "out of memory");
    }
    memcpy(profile->intermediates, l2, l2_size);
    memcpy(profile->intermediates + l2_size, l3, l3_size);
    profile->intermediates_size = l2_size + l3_size;
    free(l2);
    free(l3);

    if (profile->mutual_auth) {
        FILE *key;

        if (!read_file(folder, "requester.der", &profile->requester_cert, &profile->requester_cert_size)) {
            nv_profile_free(profile);
            return say(error, error_size, "%s: mutual authentication needs requester.der", folder);
        }
        snprintf(profile->requester_key_path, sizeof(profile->requester_key_path), "%s/requester.key.pem", folder);
        key = fopen(profile->requester_key_path, "rb");
        if (key == NULL) {
            nv_profile_free(profile);
            return say(error, error_size, "%s: mutual authentication needs requester.key.pem", folder);
        }
        fclose(key);
    }

    return true;
}

void nv_profile_free(nv_profile_t *profile)
{
    free(profile->root);
    free(profile->intermediates);
    free(profile->requester_cert);
    memset(profile, 0, sizeof(*profile));
}

bool nv_profile_check_chain(const nv_profile_t *profile, uint32_t base_hash_algo,
                            const uint8_t *chain, size_t chain_size, nv_chain_report_t *report)
{
    size_t hash_size = libspdm_get_hash_size(base_hash_algo);
    size_t header_size = sizeof(spdm_cert_chain_t) + hash_size;
    const uint8_t *certs, *cert;
    size_t certs_size, cert_size, used = 0, full_size;
    uint8_t digest[LIBSPDM_MAX_HASH_SIZE];
    uint8_t *full;
    bool ok;

    memset(report, 0, sizeof(*report));
    report->root_hash = "not looked at";

    if (hash_size == 0 || chain_size <= header_size) {
        snprintf(report->reason, sizeof(report->reason), "the chain is too short: %zu bytes", chain_size);
        return false;
    }
    if ((size_t)(chain[0] | (chain[1] << 8)) != chain_size) {
        snprintf(report->reason, sizeof(report->reason), "the chain's length field says %u, but it has %zu bytes",
                 chain[0] | (chain[1] << 8), chain_size);
        return false;
    }

    certs = chain + header_size;
    certs_size = chain_size - header_size;

    /* The certificates must fill the rest exactly, one after another. */
    while (used < certs_size) {
        if (report->gpu_cert_count == NV_PROFILE_MAX_GPU_CERTS ||
            !libspdm_x509_get_cert_from_cert_chain(certs, certs_size, (int32_t)report->gpu_cert_count,
                                                   &cert, &cert_size) ||
            cert != certs + used) {
            snprintf(report->reason, sizeof(report->reason),
                     "after %u certificates, %zu bytes of the chain are not a certificate",
                     report->gpu_cert_count, certs_size - used);
            return false;
        }
        report->gpu_cert_size[report->gpu_cert_count++] = cert_size;
        used += cert_size;
    }

    /* What the root-hash field holds. The Sentry does not rely on it: the signatures decide. */
    report->root_hash = "neither NVIDIA's root nor the GPU's first certificate";
    if (libspdm_hash_all(base_hash_algo, profile->root, profile->root_size, digest) &&
        memcmp(digest, chain + sizeof(spdm_cert_chain_t), hash_size) == 0)
        report->root_hash = "NVIDIA's root";
    else if (libspdm_hash_all(base_hash_algo, certs, report->gpu_cert_size[0], digest) &&
             memcmp(digest, chain + sizeof(spdm_cert_chain_t), hash_size) == 0)
        report->root_hash = "the GPU's first certificate";

    /* As the driver does: l2, l3, then the GPU's certificates, checked from l1. */
    full_size = profile->intermediates_size + certs_size;
    full = malloc(full_size);
    if (full == NULL) {
        snprintf(report->reason, sizeof(report->reason), "out of memory");
        return false;
    }
    memcpy(full, profile->intermediates, profile->intermediates_size);
    memcpy(full + profile->intermediates_size, certs, certs_size);
    ok = libspdm_x509_verify_cert_chain(profile->root, profile->root_size, full, full_size);
    free(full);

    if (!ok)
        snprintf(report->reason, sizeof(report->reason),
                 "the GPU's %u %s not lead to the %s profile's root through its two intermediates",
                 report->gpu_cert_count, report->gpu_cert_count == 1 ? "certificate does" : "certificates do",
                 profile->chip);
    return ok;
}

bool nv_profile_check_self(const nv_profile_t *profile, char *error, size_t error_size)
{
    if (!libspdm_x509_verify_cert_chain(profile->root, profile->root_size,
                                        profile->root, profile->root_size))
        return say(error, error_size, "l1.der does not check as a root");
    if (!libspdm_x509_verify_cert_chain(profile->root, profile->root_size,
                                        profile->intermediates, profile->intermediates_size))
        return say(error, error_size, "l1.der, l2.der and l3.der do not form a chain");

    if (profile->mutual_auth) {
        uint8_t *pem = NULL;
        size_t pem_size = 0;
        void *rsa = NULL;
        bool ok;

        if (!read_path(profile->requester_key_path, &pem, &pem_size))
            return say(error, error_size, "%s cannot be read", profile->requester_key_path);
        ok = libspdm_rsa_get_private_key_from_pem(pem, pem_size, NULL, &rsa);
        free(pem);
        if (!ok)
            return say(error, error_size, "%s is not an RSA private key", profile->requester_key_path);
        libspdm_rsa_free(rsa);
    }
    return true;
}
