/*
 * dblv_nonce: the Sentry's half of the nonce, for the doorbell test of
 * experiments/semaphore-gate on a Blackwell GPU.
 *
 * The Sentry holds the SPDM session's export master key, and from it every
 * copy-engine channel's keys (nv_keys.h). With them it can seal a nonce that
 * only the GPU can open, and open the GPU's answer. The host passes both
 * along and never has the nonce in the clear.
 *
 *   dblv_nonce find    KEY RECORDS [--max-channels N]
 *       Which channel's keys the test's rounds used. RECORDS is the
 *       --crypto-out file of a doorbell run with the test's own nonces. Each
 *       record holds a nonce, sealed by the host's driver, and the GPU's
 *       answer. The first channel key that opens the nonce to the nonce in
 *       the record, and opens the answer to it too, is the one.
 *
 *   dblv_nonce prepare KEY RECORDS COUNT TABLE SECRETS [--max-channels N]
 *       Find the channel as above, then seal COUNT fresh nonces for the
 *       channel's next COUNT IVs, the first one after the last in RECORDS.
 *       TABLE is for dblv_gate --sentry-nonces. SECRETS stays with the
 *       Sentry: the nonces in the clear, and the channel.
 *
 *   dblv_nonce check   KEY SECRETS RECORDS
 *       Check the --crypto-out file of a run on the Sentry's nonces: each
 *       answer must open, with the channel's GPU-to-host key and the IV the
 *       record names, to the nonce the Sentry sealed for that round's IV,
 *       and each nonce must be used once only. Exit status 0 if every
 *       round checks and at least one used the Sentry's nonce, 1 if any
 *       round fails, 3 if every round checks but none used the Sentry's.
 *
 *   dblv_nonce prepare-fresh KEY CHANNEL COUNT TABLE SECRETS [--first-iv N]
 *       As prepare, for a channel whose host-to-GPU IVs have not been used,
 *       and whose place in the seed chain the Sentry chose: the one whose
 *       key it withheld from the host (sentry_nv_test --withhold-channel).
 *       The host cannot seal a nonce for that channel, so there is no run on
 *       the test's own nonces to find it from. The driver's first IV for a
 *       channel has counter 1.
 *
 *   dblv_nonce probe KEY CHANNEL RECORDS
 *       Check the --crypto-out file of probe rounds (dblv_gate --probe)
 *       before any nonce goes to the GPU. Each GPU marker must open with
 *       CHANNEL's GPU-to-host key: the rounds ran on that channel. And the
 *       test nonce the host sealed must not open with CHANNEL's host-to-GPU
 *       key: the host does not hold it. Exit status 0 if both hold, 1 if the
 *       rounds ran on another channel (named, if found), 4 if they ran on
 *       CHANNEL but the host holds its key.
 *
 *   dblv_nonce fingerprints KEY
 *       The first channel's two keys' fingerprints, as sentry_nv_test and the
 *       mock GPU print them, to check a key file against a session.
 *
 *   dblv_nonce self-test
 *       All of the above against a simulated driver and GPU, with a known
 *       AES-256-GCM test vector first.
 *
 * KEY is the file that sentry_nv_test --key-out writes: the export master
 * key, 32 bytes. TEST-ONLY. A real Sentry would keep the key in one process.
 *
 * Blackwell only. There a copy-engine channel's keys come from a seed chain,
 * and its IV mask is zero, so the driver's IV is the AES-GCM IV as it is.
 * Hopper names its keys by engine instead, and masks its IVs.
 *
 * Built by build.sh, with libspdm's AES-GCM (mbedtls underneath).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hal/library/cryptlib.h"

#include "nv_keys.h"
#include "../semaphore-gate/uvm_dblv_gate_ioctl.h"

_Static_assert(sizeof(UVM_TEST_DBLV_GATE_SEALED) == UVM_TEST_DBLV_GATE_SEALED_SIZE, "sealed entry size");
_Static_assert(sizeof(UVM_TEST_DBLV_GATE_CRYPTO) == UVM_TEST_DBLV_GATE_CRYPTO_SIZE, "crypto record size");

typedef UVM_TEST_DBLV_GATE_SEALED sealed_t;
typedef UVM_TEST_DBLV_GATE_CRYPTO record_t;

#define NONCE_BYTES 16
#define DEFAULT_MAX_CHANNELS 4096u

/* The Sentry's own file: which channel, and each nonce with its IV. */
#define SECRETS_MAGIC "DBLVSEC1"

typedef struct
{
    char magic[8];
    uint32_t channel;       /* the channel's place in the seed chain, from 0 */
    uint32_t count;
} secrets_header_t;

typedef struct
{
    uint8_t iv[12];
    uint8_t nonce[NONCE_BYTES];
    uint8_t reserved[4];
} secret_t;

_Static_assert(sizeof(secrets_header_t) == 16, "secrets header size");
_Static_assert(sizeof(secret_t) == 32, "secret size");

static bool verbose = true;

/* ---- AES-256-GCM, 16 bytes, no associated data ---- */

static bool gcm_seal(const uint8_t key[NV_KEY_SIZE], const uint8_t iv[12], const uint8_t plain[NONCE_BYTES],
                     uint8_t cipher[NONCE_BYTES], uint8_t tag[16])
{
    size_t size = NONCE_BYTES;

    return libspdm_aead_aes_gcm_encrypt(key, NV_KEY_SIZE, iv, 12, NULL, 0, plain, NONCE_BYTES,
                                        tag, 16, cipher, &size) && size == NONCE_BYTES;
}

static bool gcm_open(const uint8_t key[NV_KEY_SIZE], const uint8_t iv[12], const uint8_t cipher[NONCE_BYTES],
                     const uint8_t tag[16], uint8_t plain[NONCE_BYTES])
{
    size_t size = NONCE_BYTES;

    return libspdm_aead_aes_gcm_decrypt(key, NV_KEY_SIZE, iv, 12, NULL, 0, cipher, NONCE_BYTES,
                                        tag, 16, plain, &size) && size == NONCE_BYTES;
}

/* ---- the channels' keys ---- */

typedef struct
{
    uint32_t count;
    uint8_t (*h2d)[NV_KEY_SIZE];    /* host to GPU: the GPU decrypts the nonce with it */
    uint8_t (*d2h)[NV_KEY_SIZE];    /* GPU to host: the GPU encrypts the answer with it */
} chain_t;

static void chain_free(chain_t *chain)
{
    if (chain->h2d)
        nv_wipe(chain->h2d, (size_t)chain->count * NV_KEY_SIZE);
    if (chain->d2h)
        nv_wipe(chain->d2h, (size_t)chain->count * NV_KEY_SIZE);
    free(chain->h2d);
    free(chain->d2h);
    memset(chain, 0, sizeof(*chain));
}

/* The keys of the first `count` copy-engine channels, in the order the driver keys them. */
static bool chain_make(chain_t *chain, const uint8_t key[NV_KEY_SIZE], uint32_t count)
{
    nv_channel_seed_t seed;
    uint32_t i;

    memset(chain, 0, sizeof(*chain));
    chain->h2d = calloc(count, NV_KEY_SIZE);
    chain->d2h = calloc(count, NV_KEY_SIZE);
    chain->count = count;
    if (!chain->h2d || !chain->d2h || !nv_channel_seed_init(&seed, key)) {
        chain_free(chain);
        return false;
    }
    for (i = 0; i < count; i++) {
        if (!nv_channel_keys_next(&seed, chain->h2d[i], chain->d2h[i])) {
            nv_wipe(&seed, sizeof(seed));
            chain_free(chain);
            return false;
        }
    }
    nv_wipe(&seed, sizeof(seed));
    return true;
}

/* ---- IVs ---- */

static uint32_t iv_counter(const uint8_t iv[12])
{
    return (uint32_t)iv[0] | ((uint32_t)iv[1] << 8) | ((uint32_t)iv[2] << 16) | ((uint32_t)iv[3] << 24);
}

/* The driver's next IV for a channel: the counter in the first four bytes, plus one. */
static bool iv_add(uint8_t out[12], const uint8_t iv[12], uint32_t step)
{
    uint32_t counter = iv_counter(iv);

    if (counter > UINT32_MAX - step)
        return false;
    counter += step;
    memcpy(out, iv, 12);
    out[0] = (uint8_t)counter;
    out[1] = (uint8_t)(counter >> 8);
    out[2] = (uint8_t)(counter >> 16);
    out[3] = (uint8_t)(counter >> 24);
    return true;
}

static bool all_zero(const uint8_t *data, size_t size)
{
    size_t i;

    for (i = 0; i < size; i++) {
        if (data[i] != 0)
            return false;
    }
    return true;
}

/* A round on the test's own nonce: the nonce opens to the plain text, and so does the answer. */
static bool own_round_checks(const chain_t *chain, uint32_t channel, const record_t *record)
{
    uint8_t plain[NONCE_BYTES];
    bool good;

    if (record->from_sentry != 0 || all_zero(record->plain, NONCE_BYTES))
        return false;
    good = gcm_open(chain->h2d[channel], record->nonce.iv, record->nonce.cipher, record->nonce.tag, plain) &&
           memcmp(plain, record->plain, NONCE_BYTES) == 0 &&
           gcm_open(chain->d2h[channel], record->answer.iv, record->answer.cipher, record->answer.tag, plain) &&
           memcmp(plain, record->plain, NONCE_BYTES) == 0;
    nv_wipe(plain, sizeof(plain));
    return good;
}

/* ---- find ---- */

/*
 * The channel whose keys the records' rounds used. Every round on the test's
 * own nonce must check with it. Returns false, saying why, if not.
 */
static bool find_channel(const chain_t *chain, const record_t *records, size_t count, uint32_t *channel_out)
{
    size_t first = count, checked = 0, i;
    uint32_t channel = 0;
    uint8_t plain[NONCE_BYTES];

    for (i = 0; i < count; i++) {
        if (records[i].from_sentry == 0 && !all_zero(records[i].plain, NONCE_BYTES)) {
            first = i;
            break;
        }
    }
    if (first == count) {
        fprintf(stderr, "dblv_nonce: no round in the records has the test's own nonce to search with\n");
        return false;
    }

    /* Only the right host-to-GPU key opens the nonce at all. */
    for (channel = 0; channel < chain->count; channel++) {
        if (gcm_open(chain->h2d[channel], records[first].nonce.iv, records[first].nonce.cipher,
                     records[first].nonce.tag, plain))
            break;
    }
    nv_wipe(plain, sizeof(plain));
    if (channel == chain->count) {
        fprintf(stderr, "dblv_nonce: none of the first %u channels' keys opens round %zu's nonce. "
                        "Wrong key file, more channels (--max-channels), or not a Blackwell GPU.\n",
                chain->count, first + 1);
        return false;
    }

    for (i = first; i < count; i++) {
        if (records[i].from_sentry != 0)
            continue;
        if (!own_round_checks(chain, channel, &records[i])) {
            fprintf(stderr, "dblv_nonce: round %zu does not check with channel %u's keys\n", i + 1, channel);
            return false;
        }
        checked++;
    }

    if (verbose)
        printf("channel %u in the seed chain: %zu rounds check, the nonce with its host-to-GPU key "
               "and the answer with its GPU-to-host key\n", channel, checked);
    *channel_out = channel;
    return true;
}

/* ---- prepare ---- */

static bool fresh_nonce(uint8_t nonce[NONCE_BYTES])
{
    size_t got = 0;

    while (got < NONCE_BYTES) {
        ssize_t n = getrandom(nonce + got, NONCE_BYTES - got, 0);

        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

/* Seal `count` nonces for the IVs after `last_iv`. */
static bool prepare(const chain_t *chain, uint32_t channel, const uint8_t last_iv[12], uint32_t count,
                    sealed_t *table, secret_t *secrets)
{
    uint32_t k;

    for (k = 0; k < count; k++) {
        memset(&table[k], 0, sizeof(table[k]));
        memset(&secrets[k], 0, sizeof(secrets[k]));
        if (!iv_add(table[k].iv, last_iv, k + 1)) {
            fprintf(stderr, "dblv_nonce: the channel's IV counter would run out\n");
            return false;
        }
        memcpy(secrets[k].iv, table[k].iv, 12);
        if (!fresh_nonce(secrets[k].nonce) ||
            !gcm_seal(chain->h2d[channel], table[k].iv, secrets[k].nonce, table[k].cipher, table[k].tag)) {
            fprintf(stderr, "dblv_nonce: sealing nonce %u failed\n", k + 1);
            return false;
        }
    }
    return true;
}

/* ---- check ---- */

typedef struct
{
    size_t sentry_good;
    size_t sentry_bad;
    size_t own_good;
    size_t own_bad;
} tally_t;

static void report_bad(size_t round, const char *why, size_t *shown)
{
    if (verbose && (*shown)++ < 10)
        printf("  round %zu: %s\n", round, why);
}

static bool check(const chain_t *chain, const secrets_header_t *header, const secret_t *secrets,
                  const record_t *records, size_t count, tally_t *tally)
{
    const uint32_t channel = header->channel;
    const uint32_t first = iv_counter(secrets[0].iv);
    uint8_t *used = calloc(header->count, 1);
    size_t shown = 0, i;

    memset(tally, 0, sizeof(*tally));
    if (!used)
        return false;

    for (i = 0; i < count; i++) {
        const record_t *record = &records[i];
        uint8_t plain[NONCE_BYTES], cipher[NONCE_BYTES], tag[16];
        uint32_t index;

        if (record->from_sentry == 0) {
            if (own_round_checks(chain, channel, record)) {
                tally->own_good++;
            }
            else {
                tally->own_bad++;
                report_bad(i + 1, "the test's own nonce does not check", &shown);
            }
            continue;
        }

        index = iv_counter(record->nonce.iv) - first;
        if (index >= header->count || memcmp(secrets[index].iv, record->nonce.iv, 12) != 0) {
            tally->sentry_bad++;
            report_bad(i + 1, "the Sentry sealed no nonce for this IV", &shown);
            continue;
        }
        if (used[index]) {
            tally->sentry_bad++;
            report_bad(i + 1, "this nonce was used before", &shown);
            continue;
        }
        used[index] = 1;

        /* What reached the GPU is what the Sentry sealed. */
        if (!gcm_seal(chain->h2d[channel], secrets[index].iv, secrets[index].nonce, cipher, tag) ||
            memcmp(cipher, record->nonce.cipher, NONCE_BYTES) != 0 || memcmp(tag, record->nonce.tag, 16) != 0) {
            tally->sentry_bad++;
            report_bad(i + 1, "the nonce the GPU got is not the one the Sentry sealed", &shown);
            continue;
        }

        if (!gcm_open(chain->d2h[channel], record->answer.iv, record->answer.cipher, record->answer.tag, plain)) {
            tally->sentry_bad++;
            report_bad(i + 1, "the answer does not open with the channel's GPU-to-host key", &shown);
            continue;
        }
        if (memcmp(plain, secrets[index].nonce, NONCE_BYTES) != 0) {
            tally->sentry_bad++;
            report_bad(i + 1, "the answer opens, but is not the nonce", &shown);
            nv_wipe(plain, sizeof(plain));
            continue;
        }
        nv_wipe(plain, sizeof(plain));
        tally->sentry_good++;
    }

    free(used);
    return true;
}

/* ---- files ---- */

static void *read_file(const char *path, size_t *size_out)
{
    FILE *file = fopen(path, "rb");
    uint8_t *data = NULL;
    long size;

    if (!file || fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fprintf(stderr, "dblv_nonce: cannot read %s\n", path);
        if (file)
            fclose(file);
        return NULL;
    }
    data = malloc(size > 0 ? (size_t)size : 1);
    if (!data || fread(data, 1, (size_t)size, file) != (size_t)size) {
        fprintf(stderr, "dblv_nonce: cannot read %s\n", path);
        free(data);
        fclose(file);
        return NULL;
    }
    fclose(file);
    *size_out = (size_t)size;
    return data;
}

static bool write_file(const char *path, const void *a, size_t a_size, const void *b, size_t b_size, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    bool good = fd >= 0 && fchmod(fd, mode) == 0 &&
                (a_size == 0 || write(fd, a, a_size) == (ssize_t)a_size) &&
                (b_size == 0 || write(fd, b, b_size) == (ssize_t)b_size);

    if (fd >= 0 && close(fd) != 0)
        good = false;
    if (!good)
        fprintf(stderr, "dblv_nonce: cannot write %s\n", path);
    return good;
}

static bool read_key(const char *path, uint8_t key[NV_KEY_SIZE])
{
    size_t size = 0;
    uint8_t *data = read_file(path, &size);

    if (!data)
        return false;
    if (size != NV_KEY_SIZE) {
        fprintf(stderr, "dblv_nonce: %s is not a 32-byte key\n", path);
        free(data);
        return false;
    }
    memcpy(key, data, NV_KEY_SIZE);
    nv_wipe(data, size);
    free(data);
    return true;
}

static record_t *read_records(const char *path, size_t *count)
{
    size_t size = 0;
    record_t *records = read_file(path, &size);

    if (!records)
        return NULL;
    if (size == 0 || size % sizeof(record_t) != 0) {
        fprintf(stderr, "dblv_nonce: %s is not a file of %zu-byte records (dblv_gate --crypto-out)\n",
                path, sizeof(record_t));
        free(records);
        return NULL;
    }
    *count = size / sizeof(record_t);
    return records;
}

/* ---- commands ---- */

static int command_find(const char *key_path, const char *records_path, uint32_t max_channels)
{
    uint8_t key[NV_KEY_SIZE];
    chain_t chain;
    record_t *records;
    size_t count = 0;
    uint32_t channel;
    int result = 1;

    if (!read_key(key_path, key))
        return 1;
    records = read_records(records_path, &count);
    if (records && chain_make(&chain, key, max_channels)) {
        if (find_channel(&chain, records, count, &channel))
            result = 0;
        chain_free(&chain);
    }
    nv_wipe(key, sizeof(key));
    free(records);
    return result;
}

static bool write_prepared(uint32_t channel, uint32_t count, const sealed_t *table, const secret_t *secrets,
                           const char *table_path, const char *secrets_path)
{
    secrets_header_t header;

    memcpy(header.magic, SECRETS_MAGIC, sizeof(header.magic));
    header.channel = channel;
    header.count = count;
    if (!write_file(secrets_path, &header, sizeof(header), secrets, (size_t)count * sizeof(secret_t), 0600) ||
        !write_file(table_path, table, (size_t)count * sizeof(sealed_t), NULL, 0, 0644))
        return false;
    printf("%u nonces sealed for channel %u, IV counters %u to %u: table %s, secrets %s\n",
           count, channel, iv_counter(table[0].iv), iv_counter(table[count - 1].iv), table_path, secrets_path);
    return true;
}

static int command_prepare(const char *key_path, const char *records_path, uint32_t count,
                           const char *table_path, const char *secrets_path, uint32_t max_channels)
{
    uint8_t key[NV_KEY_SIZE];
    chain_t chain;
    record_t *records;
    size_t record_count = 0;
    uint32_t channel;
    sealed_t *table = calloc(count, sizeof(sealed_t));
    secret_t *secrets = calloc(count, sizeof(secret_t));
    int result = 1;

    if (!table || !secrets || !read_key(key_path, key)) {
        free(table);
        free(secrets);
        return 1;
    }
    records = read_records(records_path, &record_count);
    if (records && chain_make(&chain, key, max_channels)) {
        if (find_channel(&chain, records, record_count, &channel) &&
            prepare(&chain, channel, records[record_count - 1].nonce.iv, count, table, secrets) &&
            write_prepared(channel, count, table, secrets, table_path, secrets_path))
            result = 0;
        chain_free(&chain);
    }
    nv_wipe(key, sizeof(key));
    nv_wipe(secrets, (size_t)count * sizeof(secret_t));
    free(secrets);
    free(table);
    free(records);
    return result;
}

static int command_prepare_fresh(const char *key_path, uint32_t channel, uint32_t count, uint32_t first_counter,
                                 const char *table_path, const char *secrets_path)
{
    uint8_t key[NV_KEY_SIZE], before_first[12];
    chain_t chain;
    sealed_t *table = calloc(count, sizeof(sealed_t));
    secret_t *secrets = calloc(count, sizeof(secret_t));
    int result = 1;

    if (!table || !secrets || first_counter == 0 || !read_key(key_path, key)) {
        free(table);
        free(secrets);
        return 1;
    }
    /* The IV just before the first: counter first - 1, no rotation yet. */
    memset(before_first, 0, sizeof(before_first));
    before_first[0] = (uint8_t)(first_counter - 1);
    before_first[1] = (uint8_t)((first_counter - 1) >> 8);
    before_first[2] = (uint8_t)((first_counter - 1) >> 16);
    before_first[3] = (uint8_t)((first_counter - 1) >> 24);
    if (chain_make(&chain, key, channel + 1)) {
        if (prepare(&chain, channel, before_first, count, table, secrets) &&
            write_prepared(channel, count, table, secrets, table_path, secrets_path))
            result = 0;
        chain_free(&chain);
    }
    nv_wipe(key, sizeof(key));
    nv_wipe(secrets, (size_t)count * sizeof(secret_t));
    free(secrets);
    free(table);
    return result;
}

/* What probe rounds show. */
typedef struct
{
    size_t rounds;
    size_t marker_opens;        /* markers that open with the channel's GPU-to-host key */
    int ran_on;                 /* the channel whose key opens the first marker; -1 if none found */
    size_t host_holds_key;      /* host's test seals that open with the channel's real host-to-GPU key */
    size_t host_holds_filler;   /* ... that open with the filler */
} probe_t;

static void probe_records(const chain_t *chain, uint32_t channel, const record_t *records, size_t count, probe_t *probe)
{
    const uint8_t *filler = (const uint8_t *)NV_KEY_PACKAGE_WITHHELD_FILLER;
    uint8_t plain[NONCE_BYTES];
    uint32_t c;
    size_t i;

    memset(probe, 0, sizeof(*probe));
    probe->ran_on = -1;
    for (i = 0; i < count; i++) {
        const record_t *r = &records[i];

        probe->rounds++;
        if (gcm_open(chain->d2h[channel], r->answer.iv, r->answer.cipher, r->answer.tag, plain))
            probe->marker_opens++;
        if (gcm_open(chain->h2d[channel], r->nonce.iv, r->nonce.cipher, r->nonce.tag, plain) &&
            memcmp(plain, r->plain, NONCE_BYTES) == 0)
            probe->host_holds_key++;
        if (gcm_open(filler, r->nonce.iv, r->nonce.cipher, r->nonce.tag, plain) &&
            memcmp(plain, r->plain, NONCE_BYTES) == 0)
            probe->host_holds_filler++;
    }
    for (c = 0; count > 0 && c < chain->count; c++) {
        if (gcm_open(chain->d2h[c], records[0].answer.iv, records[0].answer.cipher, records[0].answer.tag, plain)) {
            probe->ran_on = (int)c;
            break;
        }
    }
    nv_wipe(plain, sizeof(plain));
}

static int probe_verdict(uint32_t channel, const probe_t *probe)
{
    printf("probe rounds: %zu\n", probe->rounds);
    printf("  the GPU's marker opens with channel %u's GPU-to-host key: %zu of %zu\n",
           channel, probe->marker_opens, probe->rounds);
    printf("  the host's test seal opens with channel %u's host-to-GPU key: %zu; with the filler: %zu\n",
           channel, probe->host_holds_key, probe->host_holds_filler);
    if (probe->rounds == 0 || probe->marker_opens != probe->rounds) {
        if (probe->ran_on >= 0)
            printf("WRONG CHANNEL: the rounds ran on channel %d of the seed chain, not %u\n", probe->ran_on, channel);
        else
            printf("WRONG CHANNEL: no channel's key opens the markers\n");
        return 1;
    }
    if (probe->host_holds_key != 0) {
        printf("NOT WITHHELD: the rounds ran on channel %u, and the host holds its host-to-GPU key\n", channel);
        return 4;
    }
    printf("PASS: the rounds ran on channel %u, and the host does not hold its host-to-GPU key%s\n", channel,
           probe->host_holds_filler == probe->rounds ? " (it holds the filler)" : "");
    return 0;
}

static int command_probe(const char *key_path, uint32_t channel, const char *records_path)
{
    uint8_t key[NV_KEY_SIZE];
    chain_t chain;
    record_t *records;
    size_t count = 0;
    probe_t probe;
    int result = 1;

    if (!read_key(key_path, key))
        return 1;
    records = read_records(records_path, &count);
    if (records && chain_make(&chain, key, channel + 1 > DEFAULT_MAX_CHANNELS ? channel + 1 : DEFAULT_MAX_CHANNELS)) {
        probe_records(&chain, channel, records, count, &probe);
        result = probe_verdict(channel, &probe);
        chain_free(&chain);
    }
    nv_wipe(key, sizeof(key));
    free(records);
    return result;
}

static int command_check(const char *key_path, const char *secrets_path, const char *records_path)
{
    uint8_t key[NV_KEY_SIZE];
    chain_t chain;
    record_t *records;
    size_t record_count = 0, size = 0;
    uint8_t *file;
    secrets_header_t header;
    tally_t tally;
    int result = 1;

    if (!read_key(key_path, key))
        return 1;
    file = read_file(secrets_path, &size);
    if (!file) {
        nv_wipe(key, sizeof(key));
        return 1;
    }
    memcpy(&header, file, size >= sizeof(header) ? sizeof(header) : 0);
    if (size < sizeof(header) || memcmp(header.magic, SECRETS_MAGIC, sizeof(header.magic)) != 0 ||
        header.count == 0 || size != sizeof(header) + (size_t)header.count * sizeof(secret_t) ||
        header.channel >= DEFAULT_MAX_CHANNELS * 16) {
        fprintf(stderr, "dblv_nonce: %s is not a secrets file from dblv_nonce prepare\n", secrets_path);
        nv_wipe(file, size);
        free(file);
        nv_wipe(key, sizeof(key));
        return 1;
    }
    records = read_records(records_path, &record_count);
    if (records && chain_make(&chain, key, header.channel + 1)) {
        if (check(&chain, &header, (const secret_t *)(file + sizeof(header)), records, record_count, &tally)) {
            printf("rounds on the Sentry's nonces: %zu check, %zu do not\n", tally.sentry_good, tally.sentry_bad);
            printf("rounds on the test's own nonces: %zu check, %zu do not\n", tally.own_good, tally.own_bad);
            if (tally.sentry_bad != 0 || tally.own_bad != 0) {
                result = 1;
                printf("FAIL\n");
            }
            else if (tally.sentry_good == 0) {
                /* Nothing failed, but the run did not use the Sentry's nonces. */
                result = 3;
                printf("NO ROUND ON THE SENTRY'S NONCES: every round checks, but none tests the Sentry's\n");
            }
            else {
                result = 0;
                printf("PASS\n");
            }
        }
        chain_free(&chain);
    }
    nv_wipe(file, size);
    free(file);
    nv_wipe(key, sizeof(key));
    free(records);
    return result;
}

static int command_fingerprints(const char *key_path)
{
    static const char *names[2] = { "first channel, host to GPU", "first channel, GPU to host" };
    uint8_t key[NV_KEY_SIZE], digest[32];
    chain_t chain;
    int i, j;

    if (!read_key(key_path, key))
        return 1;
    if (!chain_make(&chain, key, 1)) {
        nv_wipe(key, sizeof(key));
        return 1;
    }
    for (i = 0; i < 2; i++) {
        nv_sha256(i == 0 ? chain.h2d[0] : chain.d2h[0], NV_KEY_SIZE, digest);
        printf("  %-28s fingerprint ", names[i]);
        for (j = 0; j < 8; j++)
            printf("%02x", digest[j]);
        printf("\n");
    }
    chain_free(&chain);
    nv_wipe(key, sizeof(key));
    return 0;
}

/* ---- self-test: a simulated driver and GPU ---- */

static int self_failures = 0;

static void expect(bool condition, const char *what)
{
    printf("    %s  %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition)
        self_failures++;
}

static bool hex_is(const uint8_t *data, const char *hex)
{
    size_t i;

    for (i = 0; hex[2 * i]; i++) {
        unsigned value;

        if (sscanf(hex + 2 * i, "%2x", &value) != 1 || data[i] != (uint8_t)value)
            return false;
    }
    return true;
}

typedef struct
{
    uint32_t h2d_counter;   /* the driver's last IV in each direction */
    uint32_t d2h_counter;
} sim_channel_t;

static void sim_iv(uint8_t iv[12], uint32_t counter)
{
    memset(iv, 0, 12);
    iv[0] = (uint8_t)counter;
    iv[1] = (uint8_t)(counter >> 8);
    iv[2] = (uint8_t)(counter >> 16);
    iv[3] = (uint8_t)(counter >> 24);
}

/*
 * One doorbell round, as the test and the GPU do it: the driver takes the
 * next IV; if the table has a nonce for it, that goes to the GPU, otherwise
 * the test's own; the GPU opens it and seals the answer with the next
 * GPU-to-host IV.
 */
static bool sim_round(const chain_t *chain, uint32_t channel, sim_channel_t *state,
                      const sealed_t *table, uint32_t table_count, record_t *record)
{
    uint8_t plain[NONCE_BYTES];
    uint32_t index;

    memset(record, 0, sizeof(*record));
    sim_iv(record->nonce.iv, ++state->h2d_counter);
    index = table_count ? state->h2d_counter - iv_counter(table[0].iv) : 0;
    if (table_count && index < table_count && memcmp(table[index].iv, record->nonce.iv, 12) == 0) {
        memcpy(record->nonce.cipher, table[index].cipher, NONCE_BYTES);
        memcpy(record->nonce.tag, table[index].tag, 16);
        record->from_sentry = 1;
    }
    else {
        if (!fresh_nonce(record->plain) ||
            !gcm_seal(chain->h2d[channel], record->nonce.iv, record->plain, record->nonce.cipher, record->nonce.tag))
            return false;
    }
    record->key_version = 0;

    /* The GPU. */
    if (!gcm_open(chain->h2d[channel], record->nonce.iv, record->nonce.cipher, record->nonce.tag, plain))
        return false;
    sim_iv(record->answer.iv, ++state->d2h_counter);
    return gcm_seal(chain->d2h[channel], record->answer.iv, plain, record->answer.cipher, record->answer.tag);
}

static int command_self_test(void)
{
    static const uint8_t zero[32];
    uint8_t cipher[NONCE_BYTES], tag[16], plain[NONCE_BYTES], key[NV_KEY_SIZE], other[NV_KEY_SIZE];
    chain_t chain, wrong, short_chain;
    sim_channel_t state = { 100, 40 };
    record_t calibration[4], rounds[8], copy[8];
    sealed_t table[8];
    secret_t secrets[8];
    secrets_header_t header;
    tally_t tally;
    uint32_t channel = 99, k;
    const uint32_t truth = 5;
    char dir[] = "/tmp/dblv_nonce_XXXXXX";
    char key_path[64], records_path[64], table_path[64], secrets_path[64], run_path[64];
    bool good;

    verbose = false;

    printf("1. AES-256-GCM: the test vector of the GCM specification, test case 14\n");
    expect(gcm_seal(zero, zero, zero, cipher, tag) &&
           hex_is(cipher, "cea7403d4d606b6e074ec5d3baf39d18") && hex_is(tag, "d0d1c8a799996bf0265b98b5d48ab919"),
           "key, IV and plain text all zero: the published cipher text and tag");
    expect(gcm_open(zero, zero, cipher, tag, plain) && all_zero(plain, NONCE_BYTES), "and it opens again");
    tag[0] ^= 1;
    expect(!gcm_open(zero, zero, cipher, tag, plain), "a changed tag does not open");

    printf("2. The driver's IVs\n");
    {
        uint8_t iv[12], next[12];

        sim_iv(iv, 0x01ff);
        iv[5] = 7;
        expect(iv_add(next, iv, 1) && next[0] == 0x00 && next[1] == 0x02 && next[5] == 7 && iv_counter(next) == 0x0200,
               "the counter is the first four bytes, least significant first; the rest is kept");
        sim_iv(iv, UINT32_MAX);
        expect(!iv_add(next, iv, 1), "a counter that would run out is refused");
    }

    for (k = 0; k < NV_KEY_SIZE; k++) {
        key[k] = (uint8_t)(0xa0 + k);
        other[k] = (uint8_t)(0x50 + k);
    }
    if (!chain_make(&chain, key, 64) || !chain_make(&wrong, other, 64) || !chain_make(&short_chain, key, truth)) {
        printf("cannot derive the keys\n");
        return 1;
    }

    printf("3. find: the channel, from rounds on the test's own nonces\n");
    good = true;
    for (k = 0; k < 4; k++)
        good = good && sim_round(&chain, truth, &state, NULL, 0, &calibration[k]);
    expect(good, "four rounds on channel 5, sealed and opened as the driver and the GPU would");
    expect(find_channel(&chain, calibration, 4, &channel) && channel == truth, "found: channel 5");
    expect(!find_channel(&short_chain, calibration, 4, &channel), "not among the first five channels: not found");
    expect(!find_channel(&wrong, calibration, 4, &channel), "another session's key: not found");
    memcpy(copy, calibration, sizeof(calibration));
    copy[2].answer.tag[3] ^= 1;
    expect(!find_channel(&chain, copy, 4, &channel), "a damaged answer: refused");

    printf("4. prepare: nonces for the IVs after the last round\n");
    expect(prepare(&chain, truth, calibration[3].nonce.iv, 8, table, secrets), "8 nonces sealed");
    expect(iv_counter(table[0].iv) == state.h2d_counter + 1 && iv_counter(table[7].iv) == state.h2d_counter + 8,
           "for the channel's next 8 IVs");
    good = true;
    for (k = 0; k < 8; k++) {
        if (!gcm_open(chain.h2d[truth], table[k].iv, table[k].cipher, table[k].tag, plain) ||
            memcmp(plain, secrets[k].nonce, NONCE_BYTES) != 0 || all_zero(plain, NONCE_BYTES))
            good = false;
    }
    expect(good, "each opens, with the channel's host-to-GPU key, to its secret nonce");
    expect(memcmp(secrets[0].nonce, secrets[1].nonce, NONCE_BYTES) != 0, "and the nonces differ");

    printf("5. check: the GPU's answers to the Sentry's nonces\n");
    memcpy(header.magic, SECRETS_MAGIC, sizeof(header.magic));
    header.channel = truth;
    header.count = 8;
    good = sim_round(&chain, truth, &state, table, 8, &rounds[0]) &&
           sim_round(&chain, truth, &state, table, 8, &rounds[1]);
    state.h2d_counter++;    /* someone else took an IV */
    for (k = 2; k < 6; k++)
        good = good && sim_round(&chain, truth, &state, table, 8, &rounds[k]);
    expect(good && rounds[0].from_sentry && rounds[5].from_sentry, "six rounds, one IV skipped between the second and third");
    expect(check(&chain, &header, secrets, rounds, 6, &tally) && tally.sentry_good == 6 && tally.sentry_bad == 0,
           "all six answers check");
    good = true;
    state.h2d_counter++;    /* and another: the table's last nonce goes unused */
    for (k = 0; k < 2; k++)
        good = good && sim_round(&chain, truth, &state, table, 8, &rounds[6 + k]);
    expect(good && !rounds[6].from_sentry && !rounds[7].from_sentry, "past the table: the test's own nonces");
    expect(check(&chain, &header, secrets, rounds, 8, &tally) && tally.sentry_good == 6 && tally.own_good == 2 &&
           tally.sentry_bad == 0 && tally.own_bad == 0, "they check too, and are counted apart");

    memcpy(copy, rounds, sizeof(rounds));
    copy[3].answer.cipher[0] ^= 1;
    expect(check(&chain, &header, secrets, copy, 6, &tally) && tally.sentry_bad == 1, "a damaged answer: one round fails");
    memcpy(copy, rounds, sizeof(rounds));
    copy[1] = copy[0];
    expect(check(&chain, &header, secrets, copy, 6, &tally) && tally.sentry_bad == 1, "a nonce used twice: one round fails");
    memcpy(copy, rounds, sizeof(rounds));
    {
        uint8_t fake[NONCE_BYTES] = { 1 };

        gcm_seal(chain.d2h[truth], copy[2].answer.iv, fake, copy[2].answer.cipher, copy[2].answer.tag);
    }
    expect(check(&chain, &header, secrets, copy, 6, &tally) && tally.sentry_bad == 1,
           "a well-sealed answer that is not the nonce: one round fails");
    memcpy(copy, rounds, sizeof(rounds));
    copy[4].nonce.cipher[2] ^= 1;
    expect(check(&chain, &header, secrets, copy, 6, &tally) && tally.sentry_bad == 1,
           "a nonce changed on its way to the GPU: one round fails");
    expect(check(&wrong, &header, secrets, rounds, 6, &tally) && tally.sentry_bad == 6,
           "another session's key: every round fails");

    printf("6. A withheld key: probe rounds, and nonces for a fresh channel\n");
    {
        const uint8_t *filler_key = (const uint8_t *)NV_KEY_PACKAGE_WITHHELD_FILLER;
        record_t probes[3];
        probe_t probe;
        uint8_t marker[NONCE_BYTES] = { 7 };

        for (k = 0; k < 3; k++) {
            memset(&probes[k], 0, sizeof(probes[k]));
            sim_iv(probes[k].answer.iv, 200 + k);
            gcm_seal(chain.d2h[truth], probes[k].answer.iv, marker, probes[k].answer.cipher, probes[k].answer.tag);
            memset(probes[k].nonce.iv + 4, 0xff, 8);
            fresh_nonce(probes[k].plain);
            gcm_seal(filler_key, probes[k].nonce.iv, probes[k].plain, probes[k].nonce.cipher, probes[k].nonce.tag);
        }
        probe_records(&chain, truth, probes, 3, &probe);
        expect(probe_verdict(truth, &probe) == 0 && probe.host_holds_filler == 3,
               "a withheld key: the markers open with channel 5's key, and the host's seal only with the filler");
        probe_records(&chain, truth + 1, probes, 3, &probe);
        expect(probe_verdict(truth + 1, &probe) == 1 && probe.ran_on == (int)truth,
               "asked about channel 6: the wrong channel, and the right one named");
        for (k = 0; k < 3; k++)
            gcm_seal(chain.h2d[truth], probes[k].nonce.iv, probes[k].plain, probes[k].nonce.cipher, probes[k].nonce.tag);
        probe_records(&chain, truth, probes, 3, &probe);
        expect(probe_verdict(truth, &probe) == 4, "a key not withheld: the host's seal opens with the real key, and that is said");

        expect(prepare(&chain, truth, (const uint8_t[12]){ 0 }, 8, table, secrets) &&
               iv_counter(table[0].iv) == 1 && iv_counter(table[7].iv) == 8,
               "nonces for a fresh channel: IV counters 1 to 8");
        state.h2d_counter = 0;
        good = true;
        for (k = 0; k < 8; k++)
            good = good && sim_round(&chain, truth, &state, table, 8, &rounds[k]) && rounds[k].from_sentry;
        header.count = 8;
        expect(good && check(&chain, &header, secrets, rounds, 8, &tally) && tally.sentry_good == 8,
               "the GPU's answers to them check");
    }

    printf("7. The commands, through files\n");
    if (!mkdtemp(dir)) {
        printf("cannot make a folder in /tmp\n");
        return 1;
    }
    snprintf(key_path, sizeof(key_path), "%s/key", dir);
    snprintf(records_path, sizeof(records_path), "%s/calibration", dir);
    snprintf(table_path, sizeof(table_path), "%s/table", dir);
    snprintf(secrets_path, sizeof(secrets_path), "%s/secrets", dir);
    snprintf(run_path, sizeof(run_path), "%s/run", dir);
    good = write_file(key_path, key, sizeof(key), NULL, 0, 0600) &&
           write_file(records_path, calibration, sizeof(calibration), NULL, 0, 0644);
    expect(good && command_find(key_path, records_path, 64) == 0, "find");
    expect(command_find(key_path, records_path, truth) != 0, "find, among too few channels, fails");
    expect(command_prepare(key_path, records_path, 8, table_path, secrets_path, 64) == 0, "prepare");
    {
        size_t size = 0;
        sealed_t *made = read_file(table_path, &size);
        struct stat info;

        good = made && size == 8 * sizeof(sealed_t) && stat(secrets_path, &info) == 0 && (info.st_mode & 077) == 0;
        expect(good, "the table has 8 entries, and the secrets file is its owner's alone");
        if (good) {
            state.h2d_counter = iv_counter(calibration[3].nonce.iv);
            for (k = 0; k < 4; k++)
                good = good && sim_round(&chain, truth, &state, made, 8, &rounds[k]);
            good = good && write_file(run_path, rounds, 4 * sizeof(record_t), NULL, 0, 0644);
        }
        free(made);
    }
    expect(good && command_check(key_path, secrets_path, run_path) == 0, "check passes on four rounds of the made table");
    rounds[1].answer.tag[0] ^= 1;
    good = write_file(run_path, rounds, 4 * sizeof(record_t), NULL, 0, 0644);
    expect(good && command_check(key_path, secrets_path, run_path) != 0, "and fails when one answer is damaged");
    expect(command_check(key_path, records_path, run_path) != 0, "a file that is not a secrets file is refused");
    good = write_file(run_path, calibration, sizeof(calibration), NULL, 0, 0644);
    expect(good && command_check(key_path, secrets_path, run_path) == 3,
           "a run on the test's own nonces only: every round checks, and the exit status says none was the Sentry's");
    unlink(key_path);
    unlink(records_path);
    unlink(table_path);
    unlink(secrets_path);
    unlink(run_path);
    rmdir(dir);

    chain_free(&chain);
    chain_free(&wrong);
    chain_free(&short_chain);
    printf("\n%s\n", self_failures == 0 ? "all checks passed" : "SOME CHECKS FAILED");
    return self_failures == 0 ? 0 : 1;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: dblv_nonce find    KEY RECORDS [--max-channels N]\n"
            "       dblv_nonce prepare KEY RECORDS COUNT TABLE SECRETS [--max-channels N]\n"
            "       dblv_nonce check   KEY SECRETS RECORDS\n"
            "       dblv_nonce prepare-fresh KEY CHANNEL COUNT TABLE SECRETS [--first-iv N]\n"
            "       dblv_nonce probe   KEY CHANNEL RECORDS\n"
            "       dblv_nonce fingerprints KEY\n"
            "       dblv_nonce self-test\n"
            "KEY: sentry_nv_test --key-out. RECORDS: dblv_gate --crypto-out. TABLE: for dblv_gate --sentry-nonces.\n");
}

/* --max-channels N, if it is the last two arguments. */
static bool take_max_channels(int *argc, char **argv, uint32_t *max_channels)
{
    char *end;
    unsigned long value;

    *max_channels = DEFAULT_MAX_CHANNELS;
    if (*argc >= 2 && strcmp(argv[*argc - 2], "--max-channels") == 0) {
        value = strtoul(argv[*argc - 1], &end, 10);
        if (*end != '\0' || value == 0 || value > DEFAULT_MAX_CHANNELS * 16)
            return false;
        *max_channels = (uint32_t)value;
        *argc -= 2;
    }
    return true;
}

int main(int argc, char **argv)
{
    uint32_t max_channels;
    char *end;
    unsigned long count;

    if (argc == 2 && strcmp(argv[1], "self-test") == 0)
        return command_self_test();
    if (argc == 3 && strcmp(argv[1], "fingerprints") == 0)
        return command_fingerprints(argv[2]);
    if (!take_max_channels(&argc, argv, &max_channels)) {
        usage();
        return 2;
    }
    if (argc == 4 && strcmp(argv[1], "find") == 0)
        return command_find(argv[2], argv[3], max_channels);
    if (argc == 7 && strcmp(argv[1], "prepare") == 0) {
        count = strtoul(argv[4], &end, 10);
        if (*end != '\0' || count == 0 || count > UVM_TEST_DBLV_GATE_MAX_ROUNDS) {
            fprintf(stderr, "dblv_nonce: COUNT must be between 1 and %u\n", UVM_TEST_DBLV_GATE_MAX_ROUNDS);
            return 2;
        }
        return command_prepare(argv[2], argv[3], (uint32_t)count, argv[5], argv[6], max_channels);
    }
    if (argc == 5 && strcmp(argv[1], "check") == 0 && max_channels == DEFAULT_MAX_CHANNELS)
        return command_check(argv[2], argv[3], argv[4]);
    if ((argc == 7 || (argc == 9 && strcmp(argv[7], "--first-iv") == 0)) && strcmp(argv[1], "prepare-fresh") == 0 &&
        max_channels == DEFAULT_MAX_CHANNELS) {
        unsigned long channel = strtoul(argv[3], &end, 10), first = 1;

        if (*end != '\0' || channel >= DEFAULT_MAX_CHANNELS * 16) {
            usage();
            return 2;
        }
        count = strtoul(argv[4], &end, 10);
        if (*end != '\0' || count == 0 || count > UVM_TEST_DBLV_GATE_MAX_ROUNDS) {
            fprintf(stderr, "dblv_nonce: COUNT must be between 1 and %u\n", UVM_TEST_DBLV_GATE_MAX_ROUNDS);
            return 2;
        }
        if (argc == 9) {
            first = strtoul(argv[8], &end, 10);
            if (*end != '\0' || first == 0 || first > 0xffffffffUL - count) {
                usage();
                return 2;
            }
        }
        return command_prepare_fresh(argv[2], (uint32_t)channel, (uint32_t)count, (uint32_t)first, argv[5], argv[6]);
    }
    if (argc == 5 && strcmp(argv[1], "probe") == 0 && max_channels == DEFAULT_MAX_CHANNELS) {
        unsigned long channel = strtoul(argv[3], &end, 10);

        if (*end != '\0' || channel >= DEFAULT_MAX_CHANNELS * 16) {
            usage();
            return 2;
        }
        return command_probe(argv[2], (uint32_t)channel, argv[4]);
    }
    usage();
    return 2;
}
