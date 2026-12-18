/*
 * Reads a captured SPDM session and checks the GPU's certificate chain
 * against a profile, with no GPU and no Sentry.
 *
 * Usage:
 *     check_capture --profile DIR [CAPTURE]
 *
 * A capture is one line per frame: ">" from the requester or "<" from the
 * GPU, the frame's size, and the frame in hex. The relay program writes one
 * with --capture. So does the driver patch with RmSpdmCapture=1, by way of
 * ../spdm-relay/capture_from_log.py.
 *
 * Until the session is set up, SPDM travels in the clear. So the capture
 * shows what the GPU offered, its certificate chain, and whether it asked
 * the requester to prove who it is. Later frames are encrypted and only
 * counted.
 *
 * Without a capture, only the profile itself is checked: its three
 * certificates form a chain, and its requester key loads.
 *
 * Exit status: 0 if every check passed, 1 if one failed, 2 for bad input.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv_profile.h"

#include "industry_standard/spdm.h"

#define MAX_FRAME   0x2000
#define MAX_CHAIN   0x4000
#define HEADER      12              /* NVIDIA's frame header */

/* What NVIDIA's driver requires of a GPU (spdmCheckConnection_GH100). */
#define DRIVER_CAPABILITIES 0x000073f2u

static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return le16(p) | (le16(p + 2) << 16); }

static int hex_value(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* One line: "> 34 0000...". Returns the direction, or 0 for a line that is not a frame. */
static char parse_line(const char *line, uint8_t *frame, size_t *size)
{
    char direction;
    unsigned long announced;
    char *end;
    size_t i;

    if ((line[0] != '>' && line[0] != '<') || line[1] != ' ')
        return 0;
    direction = line[0];
    announced = strtoul(line + 2, &end, 10);
    if (*end != ' ' || announced == 0 || announced > MAX_FRAME)
        return 0;
    end++;
    for (i = 0; i < announced; i++) {
        int high = hex_value(end[2 * i]), low = high < 0 ? -1 : hex_value(end[2 * i + 1]);

        if (high < 0 || low < 0)
            return 0;
        frame[i] = (uint8_t)(high * 16 + low);
    }
    *size = announced;
    return direction;
}

static const char *mutual_auth_name(uint8_t value)
{
    switch (value) {
    case 0: return "not requested";
    case SPDM_KEY_EXCHANGE_RESPONSE_MUT_AUTH_REQUESTED: return "requested, with no encapsulated request";
    case SPDM_KEY_EXCHANGE_RESPONSE_MUT_AUTH_REQUESTED_WITH_ENCAP_REQUEST: return "requested, with an encapsulated request";
    case SPDM_KEY_EXCHANGE_RESPONSE_MUT_AUTH_REQUESTED_WITH_GET_DIGESTS: return "requested, with an implicit GET_DIGESTS";
    default: return "an unknown value";
    }
}

int main(int argc, char **argv)
{
    static uint8_t frame[MAX_FRAME], chain[MAX_CHAIN];
    static char line[2 * MAX_FRAME + 64];
    const char *profile_dir = NULL, *capture_path = NULL;
    nv_profile_t profile;
    nv_chain_report_t report;
    char error[200];
    unsigned counts[2][3] = { { 0 } };      /* [requester, GPU][plain, secured, application] */
    size_t chain_size = 0;
    unsigned portions = 0;
    uint32_t hash_algo = 0;
    bool chain_seen = false, failed = false, key_exchange_seen = false;
    FILE *capture;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc)
            profile_dir = argv[++i];
        else if (argv[i][0] != '-' && capture_path == NULL)
            capture_path = argv[i];
        else
            profile_dir = NULL, i = argc;
    }
    if (profile_dir == NULL) {
        fprintf(stderr, "usage: check_capture --profile DIR [CAPTURE]\n");
        return 2;
    }

    if (!nv_profile_load(&profile, profile_dir, error, sizeof(error))) {
        fprintf(stderr, "error: %s\n", error);
        return 2;
    }
    if (!nv_profile_check_self(&profile, error, sizeof(error))) {
        printf("profile %s: FAILED: %s\n", profile.chip, error);
        return 1;
    }
    printf("profile %s: the root signs the family certificate, which signs the chip certificate%s\n",
           profile.chip, profile.mutual_auth ? "; the requester key loads" : "");

    if (capture_path == NULL)
        return 0;

    capture = fopen(capture_path, "r");
    if (capture == NULL) {
        fprintf(stderr, "error: cannot read %s\n", capture_path);
        return 2;
    }

    while (fgets(line, sizeof(line), capture) != NULL) {
        size_t size = 0;
        char direction = parse_line(line, frame, &size);
        const uint8_t *m = frame + HEADER;
        size_t m_size;
        uint32_t type;

        if (direction == 0 || size < HEADER)
            continue;
        type = le32(frame);
        if (type > 2 || le32(frame + 4) != size - HEADER) {
            printf("a frame with a bad header: type %u, size field %u, %zu bytes\n", type, le32(frame + 4), size);
            failed = true;
            continue;
        }
        counts[direction == '<'][type]++;

        /* Only plain frames can be read. Only the GPU's answers are of interest. */
        if (type != 0 || direction != '<' || size < HEADER + 4)
            continue;
        m_size = size - HEADER;

        switch (m[1]) {
        case SPDM_VERSION:
            if (m_size >= 6) {
                unsigned n, count = m[5];

                printf("versions offered by the GPU:");
                for (n = 0; n < count && 6 + 2 * n + 1 < m_size; n++)
                    printf(" %u.%u", m[7 + 2 * n] >> 4, m[7 + 2 * n] & 0xf);
                printf("\n");
            }
            break;

        case SPDM_CAPABILITIES:
            if (m_size >= 12) {
                uint32_t flags = le32(m + 8);

                printf("capabilities: CT exponent %u, flags 0x%08x. NVIDIA's driver requires CT exponent 31 and 0x%08x: %s\n",
                       m[5], flags, DRIVER_CAPABILITIES,
                       (m[5] == 31 && flags == DRIVER_CAPABILITIES) ? "met" : "NOT met");
            }
            break;

        case SPDM_ALGORITHMS:
            if (m_size >= 20) {
                hash_algo = le32(m + 16);
                printf("algorithms: measurement hash 0x%x, signature 0x%x%s, hash 0x%x%s\n",
                       le32(m + 8), le32(m + 12),
                       le32(m + 12) == SPDM_ALGORITHMS_BASE_ASYM_ALGO_TPM_ALG_ECDSA_ECC_NIST_P384 ? " (ECDSA P-384)" : "",
                       hash_algo, hash_algo == SPDM_ALGORITHMS_BASE_HASH_ALGO_TPM_ALG_SHA_384 ? " (SHA-384)" : "");
            }
            break;

        case SPDM_CERTIFICATE:
            if (m_size >= 8) {
                size_t portion = le16(m + 4);

                if (8 + portion > m_size || chain_size + portion > sizeof(chain)) {
                    printf("a certificate portion that does not fit\n");
                    failed = true;
                    break;
                }
                memcpy(chain + chain_size, m + 8, portion);
                chain_size += portion;
                portions++;
                if (le16(m + 6) == 0)
                    chain_seen = true;
            }
            break;

        case SPDM_KEY_EXCHANGE_RSP:
            if (m_size >= 8) {
                key_exchange_seen = true;
                printf("key exchange: heartbeat period %u, mutual authentication %s (0x%02x), requester slot 0x%02x\n",
                       m[2], mutual_auth_name(m[6]), m[6], m[7]);
            }
            break;

        default:
            break;
        }
    }
    fclose(capture);

    printf("frames from the requester: %u plain, %u secured, %u application\n",
           counts[0][0], counts[0][1], counts[0][2]);
    printf("frames from the GPU:       %u plain, %u secured, %u application\n",
           counts[1][0], counts[1][1], counts[1][2]);

    if (!chain_seen) {
        printf("certificate chain: none complete in the capture\n");
        failed = true;
    }
    else if (hash_algo == 0) {
        printf("certificate chain: %zu bytes, but no ALGORITHMS answer says which hash it uses\n", chain_size);
        failed = true;
    }
    else if (nv_profile_check_chain(&profile, hash_algo, chain, chain_size, &report)) {
        unsigned n;

        printf("certificate chain: %zu bytes in %u portions. The GPU sent %u certificates (", chain_size, portions,
               report.gpu_cert_count);
        for (n = 0; n < report.gpu_cert_count; n++)
            printf("%s%zu", n ? ", " : "", report.gpu_cert_size[n]);
        printf(" bytes).\n  With the %s profile's three in front, they lead to its root: OK\n", profile.chip);
        printf("  The chain's root-hash field is the hash of %s.\n", report.root_hash);
    }
    else {
        printf("certificate chain: %zu bytes, REFUSED: %s\n", chain_size, report.reason);
        failed = true;
    }

    if (!key_exchange_seen)
        printf("key exchange: none in the capture\n");

    nv_profile_free(&profile);
    printf(failed ? "FAIL\n" : "PASS\n");
    return failed ? 1 : 0;
}
