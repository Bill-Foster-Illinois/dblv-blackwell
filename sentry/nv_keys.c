/*
 * The key schedule of NVIDIA's driver. See nv_keys.h.
 */

#include "nv_keys.h"

#include <stdio.h>
#include <string.h>

/* ---- SHA-256 (FIPS 180-4) ---- */

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

typedef struct
{
    uint32_t h[8];
    uint8_t block[64];
    size_t block_used;
    uint64_t total;
} sha256_t;

static uint32_t rotr(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_block(sha256_t *s, const uint8_t *p)
{
    uint32_t w[64];
    uint32_t a, b, c, d, e, f, g, h;
    unsigned i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    }
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];

    for (i = 0; i < 64; i++) {
        uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + K[i] + w[i];
        uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha256_init(sha256_t *s)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };

    memcpy(s->h, initial, sizeof(initial));
    s->block_used = 0;
    s->total = 0;
}

static void sha256_update(sha256_t *s, const uint8_t *data, size_t size)
{
    s->total += size;

    while (size > 0) {
        size_t take = 64 - s->block_used;

        if (take > size)
            take = size;
        memcpy(s->block + s->block_used, data, take);
        s->block_used += take;
        data += take;
        size -= take;

        if (s->block_used == 64) {
            sha256_block(s, s->block);
            s->block_used = 0;
        }
    }
}

static void sha256_final(sha256_t *s, uint8_t digest[32])
{
    uint64_t bits = s->total * 8;
    uint8_t pad[72];
    size_t pad_size = (s->block_used < 56 ? 56 : 120) - s->block_used;
    unsigned i;

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++)
        pad[pad_size + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(s, pad, pad_size + 8);

    for (i = 0; i < 8; i++) {
        digest[4 * i] = (uint8_t)(s->h[i] >> 24);
        digest[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        digest[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        digest[4 * i + 3] = (uint8_t)s->h[i];
    }
    nv_wipe(s, sizeof(*s));
}

void nv_sha256(const uint8_t *data, size_t size, uint8_t digest[32])
{
    sha256_t s;

    sha256_init(&s);
    sha256_update(&s, data, size);
    sha256_final(&s, digest);
}

/* ---- HMAC (RFC 2104) and HKDF-Expand (RFC 5869) ---- */

typedef struct
{
    sha256_t inner;
    uint8_t outer_pad[64];
} hmac_t;

static void hmac_init(hmac_t *m, const uint8_t *key, size_t key_size)
{
    uint8_t block_key[64];
    uint8_t inner_pad[64];
    unsigned i;

    memset(block_key, 0, sizeof(block_key));
    if (key_size > 64)
        nv_sha256(key, key_size, block_key);
    else if (key_size > 0)
        memcpy(block_key, key, key_size);

    for (i = 0; i < 64; i++) {
        inner_pad[i] = block_key[i] ^ 0x36;
        m->outer_pad[i] = block_key[i] ^ 0x5c;
    }

    sha256_init(&m->inner);
    sha256_update(&m->inner, inner_pad, 64);

    nv_wipe(block_key, sizeof(block_key));
    nv_wipe(inner_pad, sizeof(inner_pad));
}

static void hmac_final(hmac_t *m, uint8_t mac[32])
{
    sha256_t outer;
    uint8_t inner_digest[32];

    sha256_final(&m->inner, inner_digest);
    sha256_init(&outer);
    sha256_update(&outer, m->outer_pad, 64);
    sha256_update(&outer, inner_digest, 32);
    sha256_final(&outer, mac);

    nv_wipe(inner_digest, sizeof(inner_digest));
    nv_wipe(m, sizeof(*m));
}

void nv_hmac_sha256(const uint8_t *key, size_t key_size,
                    const uint8_t *data, size_t data_size,
                    uint8_t mac[32])
{
    hmac_t m;

    hmac_init(&m, key, key_size);
    sha256_update(&m.inner, data, data_size);
    hmac_final(&m, mac);
}

bool nv_hkdf_sha256_expand(const uint8_t *prk, size_t prk_size,
                           const uint8_t *info, size_t info_size,
                           uint8_t *out, size_t out_size)
{
    uint8_t t[32];
    size_t done = 0;
    uint8_t counter = 1;

    if (out_size > 255 * 32)
        return false;

    while (done < out_size) {
        hmac_t m;
        size_t take = out_size - done;

        hmac_init(&m, prk, prk_size);
        if (counter > 1)
            sha256_update(&m.inner, t, 32);
        if (info_size > 0)
            sha256_update(&m.inner, info, info_size);
        sha256_update(&m.inner, &counter, 1);
        hmac_final(&m, t);

        if (take > 32)
            take = 32;
        memcpy(out + done, t, take);
        done += take;
        counter++;
    }

    nv_wipe(t, sizeof(t));
    return true;
}

/* ---- the driver's schedule ---- */

/* cc_keystore.h, CC_KEYID_PERCHANNEL_*. The third "e" in "keyseeed" is the driver's. */
#define LABEL_INITIAL_SEED  "ce_channel"
#define LABEL_UPDATE_SEED   "update_keyseeed"
#define LABEL_CHANNEL_H2D   "update_key1"
#define LABEL_CHANNEL_D2H   "update_key2"

static bool expand_label(const uint8_t prk[NV_KEY_SIZE], const char *label, uint8_t out[NV_KEY_SIZE])
{
    /* The driver passes the label without its terminating zero. */
    return nv_hkdf_sha256_expand(prk, NV_KEY_SIZE, (const uint8_t *)label, strlen(label), out, NV_KEY_SIZE);
}

bool nv_export_master_key(const uint8_t *spdm_export_master_secret, size_t size,
                          uint8_t export_master_key[NV_KEY_SIZE])
{
    if (size < NV_KEY_SIZE)
        return false;

    memcpy(export_master_key, spdm_export_master_secret, NV_KEY_SIZE);
    return true;
}

bool nv_derive_key(const uint8_t export_master_key[NV_KEY_SIZE],
                   const char *label,
                   uint8_t key[NV_KEY_SIZE])
{
    if (label == NULL || label[0] == '\0')
        return false;

    return expand_label(export_master_key, label, key);
}

bool nv_update_key(uint8_t key[NV_KEY_SIZE], const char *label)
{
    uint8_t hashed[32];
    bool ok;

    if (label == NULL || label[0] == '\0')
        return false;

    nv_sha256(key, NV_KEY_SIZE, hashed);
    ok = expand_label(hashed, label, key);
    nv_wipe(hashed, sizeof(hashed));
    return ok;
}

bool nv_lce_label(char *label, size_t label_size,
                  unsigned engine, nv_direction_t direction, nv_key_class_t key_class)
{
    static const char *const class_names[] = { "user", "kernel", "p2p" };
    int written;

    if (!(engine <= 7 || (engine >= 10 && engine <= 17)))
        return false;
    if (direction != NV_HOST_TO_DEVICE && direction != NV_DEVICE_TO_HOST)
        return false;
    if ((unsigned)key_class > NV_KEY_P2P)
        return false;

    written = snprintf(label, label_size, "Lce%02u_%s_%s",
                       engine,
                       direction == NV_HOST_TO_DEVICE ? "h2d" : "d2h",
                       class_names[key_class]);
    return written > 0 && (size_t)written < label_size;
}

bool nv_channel_seed_init(nv_channel_seed_t *state,
                          const uint8_t export_master_key[NV_KEY_SIZE])
{
    state->channels_keyed = 0;
    return expand_label(export_master_key, LABEL_INITIAL_SEED, state->seed);
}

bool nv_channel_keys_next(nv_channel_seed_t *state,
                          uint8_t host_to_device_key[NV_KEY_SIZE],
                          uint8_t device_to_host_key[NV_KEY_SIZE])
{
    uint8_t current[NV_KEY_SIZE];
    bool ok;

    memcpy(current, state->seed, NV_KEY_SIZE);

    ok = expand_label(current, LABEL_UPDATE_SEED, state->seed) &&
         expand_label(current, LABEL_CHANNEL_H2D, host_to_device_key) &&
         expand_label(current, LABEL_CHANNEL_D2H, device_to_host_key);

    nv_wipe(current, sizeof(current));
    if (ok)
        state->channels_keyed++;
    return ok;
}

void nv_wipe(void *data, size_t size)
{
    volatile uint8_t *p = data;

    while (size-- > 0)
        *p++ = 0;
}

/* ---- the key package ---- */

const char *const nv_package_labels[] = {
    "gsp_cpu_locked_rpc",
    "cpu_gsp_locked_rpc",
    "gsp_cpu_dma",
    "cpu_gsp_dma",
    "gsp_cpu_replayable_fault",
    "gsp_cpu_non_replayable_fault",
    "cpu_gsp_nvle_p2p_wrapping",
    "cpu_sec2_data_user",
    "cpu_sec2_hmac_user",
    "cpu_sec2_data_kernel",
    "cpu_sec2_hmac_kernel",
    "cpu_sec2_data_scrubber",
    "cpu_sec2_hmac_scrubber",
    "cpu_sec2_data_heartbeat",     /* release 620 */
};
const size_t nv_package_label_count = sizeof(nv_package_labels) / sizeof(nv_package_labels[0]);

static void put_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

bool nv_key_package_make(const uint8_t export_master_key[NV_KEY_SIZE], uint32_t withheld,
                         uint8_t package[NV_KEY_PACKAGE_SIZE], uint8_t withheld_h2d[NV_KEY_SIZE])
{
    nv_channel_seed_t seed;
    uint8_t h2d[NV_KEY_SIZE], d2h[NV_KEY_SIZE];
    uint32_t n;
    size_t i;
    bool ok = true;

    if (withheld >= NV_KEY_PACKAGE_MAX_CHANNELS || nv_package_label_count > NV_KEY_PACKAGE_MAX_LABELS)
        return false;

    memset(package, 0, NV_KEY_PACKAGE_SIZE);
    memcpy(package, NV_KEY_PACKAGE_MAGIC, NV_KEY_PACKAGE_MAGIC_SIZE);
    put_le32(package + NV_KEY_PACKAGE_OFFSET_WITHHELD, withheld);
    put_le32(package + NV_KEY_PACKAGE_OFFSET_LABEL_COUNT, (uint32_t)nv_package_label_count);

    for (i = 0; ok && i < nv_package_label_count; i++) {
        uint8_t *entry = package + NV_KEY_PACKAGE_OFFSET_LABELS + i * NV_KEY_PACKAGE_LABEL_ENTRY_SIZE;
        size_t length = strlen(nv_package_labels[i]);

        ok = length < NV_KEY_PACKAGE_LABEL_SIZE &&
             nv_derive_key(export_master_key, nv_package_labels[i], entry + NV_KEY_PACKAGE_LABEL_SIZE);
        if (ok)
            memcpy(entry, nv_package_labels[i], length);
    }

    ok = ok && nv_channel_seed_init(&seed, export_master_key);
    for (n = 0; ok && n <= withheld; n++) {
        ok = nv_channel_keys_next(&seed, h2d, d2h);
        if (!ok)
            break;
        if (n < withheld) {
            uint8_t *entry = package + NV_KEY_PACKAGE_OFFSET_CHANNELS + n * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE;

            memcpy(entry, h2d, NV_KEY_SIZE);
            memcpy(entry + NV_KEY_SIZE, d2h, NV_KEY_SIZE);
        }
        else {
            /* The withheld channel. The seed has moved on to the next channel's. */
            memcpy(withheld_h2d, h2d, NV_KEY_SIZE);
            memcpy(package + NV_KEY_PACKAGE_OFFSET_WITHHELD_D2H, d2h, NV_KEY_SIZE);
            memcpy(package + NV_KEY_PACKAGE_OFFSET_SEED_AFTER, seed.seed, NV_KEY_SIZE);
        }
    }

    nv_wipe(&seed, sizeof(seed));
    nv_wipe(h2d, sizeof(h2d));
    nv_wipe(d2h, sizeof(d2h));
    if (!ok) {
        nv_wipe(package, NV_KEY_PACKAGE_SIZE);
        nv_wipe(withheld_h2d, NV_KEY_SIZE);
    }
    return ok;
}
