/*
 * Checks nv_keys.c against NVIDIA's own key-derivation code.
 *
 * The driver functions are cut out of the driver source by
 * extract_driver_code.py and compiled here unchanged. Where the driver calls
 * its HKDF and SHA-256, this file supplies OpenSSL's. nv_keys.c carries its
 * own SHA-256, so the two sides share no cryptographic code.
 *
 * Build and run with run_check.sh.
 *
 * Built a second time with WITH_RELAY_HOOKS, the keystore functions carry the
 * three hooks ../../spdm-relay/apply_to_driver.py adds for a Sentry's key
 * package, and the driver's code that answers them. Every check above must
 * still pass, since the hooks do nothing without a package. A fifth part
 * then hands the hooked functions a package, and checks the keys they give.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/sha.h>

#include "nvtypes.h"
#include "cc_drv.h"         /* the driver's, unchanged */
#include "cc_keystore.h"    /* the driver's, unchanged */

#include "nv_keys.h"

/* ---- stand-ins for what the driver functions use ---- */

#define NV_OK                    0x00u
#define NV_ERR_FATAL_ERROR       0x15u
#define NV_ERR_INVALID_ARGUMENT  0x1Fu
#define NV_ERR_INVALID_PARAMETER 0x23u
#define NV_ERR_INVALID_POINTER   0x3Du
#define NV_ERR_NOT_SUPPORTED     0x56u
#define NV_ERR_OBJECT_NOT_FOUND  0x57u

#define LEVEL_INFO  0
#define LEVEL_ERROR 1
#define NV_PRINTF(level, ...) ((void)0)

#define NV_ASSERT_OK_OR_RETURN(call)            \
    do {                                        \
        NV_STATUS status_ = (call);             \
        if (status_ != NV_OK)                   \
            return status_;                     \
    } while (0)

#define NV_ASSERT_OR_RETURN(condition, value)   \
    do {                                        \
        if (!(condition))                       \
            return value;                       \
    } while (0)

#define portMemSet(destination, value, size)                    memset(destination, value, size)
#define portMemCopy(destination, capacity, source, size)        memcpy(destination, source, size)
#define portStringLength(string)                                port_string_length(string)

/* The driver's label macro can yield NULL for a reserved slot. The checks never ask for one. */
static size_t port_string_length(const char *string)
{
    return string ? strlen(string) : 0;
}

/* Only the fields that the extracted functions touch. */
typedef struct ConfidentialCompute
{
    void *m_keySlot;
    NvU8 m_exportMasterKey[CC_EXPORT_MASTER_KEY_SIZE_BYTES];
    NvU8 channelKeySeed[CC_EXPORT_MASTER_KEY_SIZE_BYTES];
} ConfidentialCompute;

typedef enum
{
    RM_ENGINE_TYPE_SEC2,
    RM_ENGINE_TYPE_COPY0,
    RM_ENGINE_TYPE_OTHER,
} RM_ENGINE_TYPE;

#define RM_ENGINE_TYPE_IS_COPY(type) ((type) == RM_ENGINE_TYPE_COPY0)

typedef struct KernelChannel
{
    CC_KMB clientKmb;
    RM_ENGINE_TYPE engine;
    NvU32 ChID;
    NvU32 runlistId;
} KernelChannel;

#define kchannelGetEngineType(channel) ((channel)->engine)

#define confComputeGetKeySlotFromGlobalKeyId        confComputeGetKeySlotFromGlobalKeyId_IMPL
#define confComputeGetMaxCeKeySpaceIdx(conf)        CC_KEYSPACE_LCE17
#define confComputeGetCurrentKeySeed                confComputeGetCurrentKeySeed_GB100
#define confComputeGetCurrentKeySeed_HAL            confComputeGetCurrentKeySeed_GB100
#define confComputeGetAndUpdateCurrentKeySeed_HAL   confComputeGetAndUpdateCurrentKeySeed_GB100

NV_STATUS confComputeGetKeySlotFromGlobalKeyId_IMPL(ConfidentialCompute *pConfCompute, NvU32 globalKeyId, NvU32 *pSlot);
void *confComputeGetCurrentKeySeed_GB100(ConfidentialCompute *pConfCompute);
NV_STATUS confComputeGetAndUpdateCurrentKeySeed_GB100(ConfidentialCompute *pConfCompute, NvU8 pKey[]);

/* The driver's HKDF and SHA-256, supplied by OpenSSL. */
bool libspdm_hkdf_sha256_expand(const uint8_t *prk, size_t prk_size,
                                const uint8_t *info, size_t info_size,
                                uint8_t *out, size_t out_size)
{
    static const uint8_t nothing = 0;
    EVP_KDF *kdf = EVP_KDF_fetch(NULL, "HKDF", NULL);
    EVP_KDF_CTX *ctx = EVP_KDF_CTX_new(kdf);
    int mode = EVP_KDF_HKDF_MODE_EXPAND_ONLY;
    OSSL_PARAM params[5];
    bool ok;

    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, "SHA256", 0);
    params[1] = OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode);
    params[2] = OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, (void *)prk, prk_size);
    params[3] = OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO,
                                                  (void *)(info ? info : &nothing),
                                                  info_size);
    params[4] = OSSL_PARAM_construct_end();

    ok = ctx != NULL && EVP_KDF_derive(ctx, out, out_size, params) > 0;

    EVP_KDF_CTX_free(ctx);
    EVP_KDF_free(kdf);
    return ok;
}

bool libspdm_sha256_hash_all(const void *data, size_t data_size, uint8_t *hash_value)
{
    return SHA256(data, data_size, hash_value) != NULL;
}

#ifdef WITH_RELAY_HOOKS
/* What spdm_relay.c answers the hooks with, around the same package code. */
#include "gpu/spdm/spdm_relay_package.h"

static SPDM_RELAY_KEY_PACKAGE g_package;

static NvBool spdmRelayHasKeyPackage(void)
{
    return g_package.bValid;
}

static NvBool spdmRelayLabelKey(const char *pLabel, NvU8 *pKey, NvU32 keySize, NV_STATUS *pStatus)
{
    if (!g_package.bValid)
        return NV_FALSE;
    *pStatus = spdmRelayPackageLabelKey(&g_package, pLabel, pKey, keySize) ? NV_OK : NV_ERR_OBJECT_NOT_FOUND;
    return NV_TRUE;
}

static NvBool spdmRelayChannelKeys(NvU8 *pSeed, NvU32 seedSize, NvU8 *pHostToDevice, NvU8 *pDeviceToHost,
                                   NvU32 keySize, NvU32 channelId, NvU32 runlistId)
{
    (void)channelId;
    (void)runlistId;
    return spdmRelayPackageChannelKeys(&g_package, pSeed, seedSize, pHostToDevice, pDeviceToHost, keySize);
}
#endif

/* ---- the driver's code, unchanged, or with the relay's hooks ---- */

#include "driver_slot.inc"
#include "driver_gh100.inc"
#include "driver_gb100.inc"

/* Release 580's version also takes the channel's key bundle, which it does not use for this. */
#ifdef VIA_CHANNEL_HAS_KMB
#define derive_via_channel(conf, channel) \
    confComputeKeyStoreDeriveViaChannel_GB100((conf), (channel), ROTATE_IV_ALL_VALID, &(channel)->clientKmb)
#else
#define derive_via_channel(conf, channel) \
    confComputeKeyStoreDeriveViaChannel_GB100((conf), (channel), ROTATE_IV_ALL_VALID)
#endif

/* ---- the checks ---- */

static int failures = 0;
static int checks = 0;

static void expect(bool condition, const char *what)
{
    checks++;
    if (!condition) {
        failures++;
        printf("    FAIL  %s\n", what);
    }
}

static void report(const char *what, int before)
{
    printf("    %s  %s\n", failures == before ? "ok  " : "FAIL", what);
}

static void fill_random(uint8_t *out, size_t size)
{
    size_t i;

    for (i = 0; i < size; i++)
        out[i] = (uint8_t)(rand() >> 7);
}

static void from_hex(const char *hex, uint8_t *out, size_t size)
{
    size_t i;
    unsigned value;

    for (i = 0; i < size; i++) {
        sscanf(hex + 2 * i, "%2x", &value);
        out[i] = (uint8_t)value;
    }
}

static void check_primitives(void)
{
    uint8_t data[400], key[200], mine[255], theirs[255], expected[64];
    unsigned int mac_size;
    size_t size;
    int before = failures;

    /* FIPS 180-4 examples. */
    nv_sha256((const uint8_t *)"abc", 3, mine);
    from_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", expected, 32);
    expect(memcmp(mine, expected, 32) == 0, "SHA-256 of \"abc\"");
    nv_sha256(NULL, 0, mine);
    from_hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", expected, 32);
    expect(memcmp(mine, expected, 32) == 0, "SHA-256 of nothing");

    for (size = 0; size <= sizeof(data); size++) {
        fill_random(data, size);
        nv_sha256(data, size, mine);
        SHA256(data, size, theirs);
        expect(memcmp(mine, theirs, 32) == 0, "SHA-256 against OpenSSL");
    }
    report("SHA-256: two published values, and every length from 0 to 400 bytes against OpenSSL", before);

    before = failures;
    for (size = 0; size <= sizeof(key); size++) {
        fill_random(key, size);
        fill_random(data, size * 2);
        nv_hmac_sha256(key, size, data, size * 2, mine);
        HMAC(EVP_sha256(), size ? key : (const uint8_t *)"", (int)size, data, size * 2, theirs, &mac_size);
        expect(memcmp(mine, theirs, 32) == 0, "HMAC-SHA-256 against OpenSSL");
    }
    report("HMAC-SHA-256: every key length from 0 to 200 bytes against OpenSSL", before);

    before = failures;
    /* RFC 5869, test cases 1 and 3, the expand step. */
    from_hex("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5", key, 32);
    from_hex("f0f1f2f3f4f5f6f7f8f9", data, 10);
    from_hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865", expected, 42);
    expect(nv_hkdf_sha256_expand(key, 32, data, 10, mine, 42) && memcmp(mine, expected, 42) == 0,
           "HKDF-Expand, RFC 5869 test case 1");
    from_hex("19ef24a32c717b167f33a91d6f648bdf96596776afdb6377ac434c1c293ccb04", key, 32);
    from_hex("8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8", expected, 42);
    expect(nv_hkdf_sha256_expand(key, 32, NULL, 0, mine, 42) && memcmp(mine, expected, 42) == 0,
           "HKDF-Expand, RFC 5869 test case 3");

    for (size = 1; size <= 255; size++) {
        fill_random(key, 32);
        fill_random(data, size % 80);
        expect(nv_hkdf_sha256_expand(key, 32, data, size % 80, mine, size) &&
               libspdm_hkdf_sha256_expand(key, 32, data, size % 80, theirs, size) &&
               memcmp(mine, theirs, size) == 0,
               "HKDF-Expand against OpenSSL");
    }
    report("HKDF-Expand: two RFC 5869 cases, and every output length from 1 to 255 bytes against OpenSSL", before);
}

static void check_labelled_keys(void)
{
    static const NvU16 keyspace_size[CC_KEYSPACE_SIZE] = {
        [CC_KEYSPACE_GSP] = CC_KEYSPACE_GSP_SIZE,
        [CC_KEYSPACE_SEC2] = CC_KEYSPACE_SEC2_SIZE,
    };
    static const unsigned engine_number[CC_KEYSPACE_SIZE] = {
        [CC_KEYSPACE_LCE0] = 0,   [CC_KEYSPACE_LCE1] = 1,   [CC_KEYSPACE_LCE2] = 2,   [CC_KEYSPACE_LCE3] = 3,
        [CC_KEYSPACE_LCE4] = 4,   [CC_KEYSPACE_LCE5] = 5,   [CC_KEYSPACE_LCE6] = 6,   [CC_KEYSPACE_LCE7] = 7,
        [CC_KEYSPACE_LCE10] = 10, [CC_KEYSPACE_LCE11] = 11, [CC_KEYSPACE_LCE12] = 12, [CC_KEYSPACE_LCE13] = 13,
        [CC_KEYSPACE_LCE14] = 14, [CC_KEYSPACE_LCE15] = 15, [CC_KEYSPACE_LCE16] = 16, [CC_KEYSPACE_LCE17] = 17,
    };
    static const nv_direction_t lce_direction[CC_KEYSPACE_LCE_SIZE] = {
        [CC_LKEYID_LCE_H2D_USER] = NV_HOST_TO_DEVICE, [CC_LKEYID_LCE_D2H_USER] = NV_DEVICE_TO_HOST,
        [CC_LKEYID_LCE_H2D_KERN] = NV_HOST_TO_DEVICE, [CC_LKEYID_LCE_D2H_KERN] = NV_DEVICE_TO_HOST,
        [CC_LKEYID_LCE_H2D_P2P] = NV_HOST_TO_DEVICE,  [CC_LKEYID_LCE_D2H_P2P] = NV_DEVICE_TO_HOST,
    };
    static const nv_key_class_t lce_class[CC_KEYSPACE_LCE_SIZE] = {
        [CC_LKEYID_LCE_H2D_USER] = NV_KEY_USER,   [CC_LKEYID_LCE_D2H_USER] = NV_KEY_USER,
        [CC_LKEYID_LCE_H2D_KERN] = NV_KEY_KERNEL, [CC_LKEYID_LCE_D2H_KERN] = NV_KEY_KERNEL,
        [CC_LKEYID_LCE_H2D_P2P] = NV_KEY_P2P,     [CC_LKEYID_LCE_D2H_P2P] = NV_KEY_P2P,
    };
    keySlot_t slots;
    ConfidentialCompute conf;
    uint8_t mine[NV_KEY_SIZE];
    char label[32];
    int labelled = 0, lce_labels = 0, before_derive = failures;
    int derive_failures, label_failures = 0, update_failures = 0;
    NvU16 keyspace, local;

    memset(&conf, 0, sizeof(conf));
    memset(slots, 0, sizeof(slots));
    conf.m_keySlot = slots;
    fill_random(conf.m_exportMasterKey, sizeof(conf.m_exportMasterKey));

    for (keyspace = 0; keyspace < CC_KEYSPACE_SIZE; keyspace++) {
        NvU16 count = keyspace_size[keyspace] ? keyspace_size[keyspace] : CC_KEYSPACE_LCE_SIZE;

        for (local = 0; local < count; local++) {
            NvU32 global = CC_GKEYID_GEN(keyspace, local);
            const char *driver_label = CC_GKEYID_GET_STR(global);
            const uint8_t *driver_key;
            NvU32 slot = 0;
            int round;

            if (driver_label == NULL)
                continue;       /* a reserved slot */
            labelled++;

            expect(confComputeKeyStoreDeriveKey_GH100(&conf, global) == NV_OK, "the driver derives the key");
            expect(confComputeGetKeySlotFromGlobalKeyId_IMPL(&conf, global, &slot) == NV_OK, "the driver finds the slot");

            /* The AES key and the HMAC key sit at different offsets in the slot. */
            if (keyspace == CC_KEYSPACE_SEC2 &&
                (local == CC_LKEYID_CPU_SEC2_HMAC_USER || local == CC_LKEYID_CPU_SEC2_HMAC_KERN ||
                 local == CC_LKEYID_CPU_SEC2_HMAC_SCRUBBER))
                driver_key = (const uint8_t *)slots[slot].hmacBundle.key;
            else
                driver_key = (const uint8_t *)slots[slot].cryptBundle.key;

            expect(nv_derive_key(conf.m_exportMasterKey, driver_label, mine) &&
                   memcmp(mine, driver_key, NV_KEY_SIZE) == 0,
                   driver_label);

            if (keyspace >= CC_KEYSPACE_LCE0) {
                int before = failures;

                lce_labels++;
                expect(nv_lce_label(label, sizeof(label), engine_number[keyspace],
                                    lce_direction[local], lce_class[local]) &&
                       strcmp(label, driver_label) == 0,
                       driver_label);
                label_failures += failures - before;
            }

            /* Three key rotations in a row. */
            for (round = 0; round < 3; round++) {
                int before = failures;

                expect(confComputeKeyStoreUpdateKey_GH100(&conf, global) == NV_OK &&
                       nv_update_key(mine, driver_label) &&
                       memcmp(mine, driver_key, NV_KEY_SIZE) == 0,
                       driver_label);
                update_failures += failures - before;
            }
        }
    }

    derive_failures = failures - before_derive - label_failures - update_failures;
    printf("    %s  %d labelled keys derived as the driver derives them\n", derive_failures ? "FAIL" : "ok  ", labelled);
    printf("    %s  %d copy-engine labels built as the driver spells them\n", label_failures ? "FAIL" : "ok  ", lce_labels);
    printf("    %s  3 key rotations of each of the %d keys\n", update_failures ? "FAIL" : "ok  ", labelled);
    /* 110 in release 620; 109 before it, without cpu_sec2_data_heartbeat. */
    expect(labelled == 110 || labelled == 109, "the driver has 109 or 110 labelled keys");
    if (labelled != 110 && labelled != 109)
        printf("          found %d labelled keys\n", labelled);
}

static void check_channel_keys(void)
{
    ConfidentialCompute conf;
    KernelChannel channel;
    nv_channel_seed_t mine;
    uint8_t h2d[NV_KEY_SIZE], d2h[NV_KEY_SIZE], seed_before[NV_KEY_SIZE];
    int before = failures;
    int index;

    memset(&conf, 0, sizeof(conf));
    fill_random(conf.m_exportMasterKey, sizeof(conf.m_exportMasterKey));

    expect(confComputeDeriveInitialKeySeed_GB100(&conf) == NV_OK, "the driver derives the first seed");
    expect(nv_channel_seed_init(&mine, conf.m_exportMasterKey) &&
           memcmp(mine.seed, conf.channelKeySeed, NV_KEY_SIZE) == 0,
           "the first seed");
    report("the first seed", before);

    before = failures;
    for (index = 0; index < 64; index++) {
        memset(&channel, 0, sizeof(channel));
        channel.engine = RM_ENGINE_TYPE_COPY0;

        expect(derive_via_channel(&conf, &channel) == NV_OK,
               "the driver derives the channel keys");
        expect(nv_channel_keys_next(&mine, h2d, d2h), "channel keys");
        expect(memcmp(h2d, channel.clientKmb.encryptBundle.key, NV_KEY_SIZE) == 0, "host-to-device channel key");
        expect(memcmp(d2h, channel.clientKmb.decryptBundle.key, NV_KEY_SIZE) == 0, "device-to-host channel key");
        expect(memcmp(mine.seed, conf.channelKeySeed, NV_KEY_SIZE) == 0, "the seed after the channel");
        expect(memcmp(h2d, d2h, NV_KEY_SIZE) != 0, "the two keys of a channel differ");
    }
    expect(mine.channels_keyed == 64, "64 channels counted");
    report("64 copy-engine channels in a row: both keys and the seed, each time", before);

    /* A SEC2 channel takes no keys from the seed, so the Sentry must not count it. */
    before = failures;
    memcpy(seed_before, conf.channelKeySeed, NV_KEY_SIZE);
    memset(&channel, 0, sizeof(channel));
    channel.engine = RM_ENGINE_TYPE_SEC2;
    expect(derive_via_channel(&conf, &channel) == NV_OK &&
           memcmp(seed_before, conf.channelKeySeed, NV_KEY_SIZE) == 0,
           "a SEC2 channel leaves the seed alone");
    report("a SEC2 channel leaves the seed where it was", before);
}

#ifdef WITH_RELAY_HOOKS
static bool contains(const uint8_t *data, size_t size, const uint8_t *what, size_t what_size)
{
    size_t i;

    for (i = 0; i + what_size <= size; i++) {
        if (memcmp(data + i, what, what_size) == 0)
            return true;
    }
    return false;
}

static void check_package(void)
{
    static const uint32_t places[] = { 0, 1, 8, 31 };
    static uint8_t package[NV_KEY_PACKAGE_SIZE], broken[NV_KEY_PACKAGE_SIZE];
    const uint8_t *filler = (const uint8_t *)NV_KEY_PACKAGE_WITHHELD_FILLER;
    uint8_t export_master_key[NV_KEY_SIZE], withheld_h2d[NV_KEY_SIZE];
    uint8_t h2d[NV_KEY_SIZE], d2h[NV_KEY_SIZE], mine[NV_KEY_SIZE];
    keySlot_t slots;
    ConfidentialCompute conf;
    KernelChannel channel;
    nv_channel_seed_t chain;
    size_t p;
    int before;

    for (p = 0; p < sizeof(places) / sizeof(places[0]); p++) {
        const uint32_t w = places[p];
        int labels = 0, missing = 0, leaks = 0;
        NvU16 keyspace, local;
        uint32_t n;
        char what[96];

        before = failures;
        fill_random(export_master_key, sizeof(export_master_key));
        expect(nv_key_package_make(export_master_key, w, package, withheld_h2d), "the Sentry makes the package");
        expect(spdmRelayPackageLoad(&g_package, package, sizeof(package)), "the driver takes the package");

        /* What the package must not hold: the withheld key, and every seed it follows from. */
        expect(!contains(package, sizeof(package), withheld_h2d, NV_KEY_SIZE), "the withheld key is not in it");
        expect(!contains(package, sizeof(package), export_master_key, NV_KEY_SIZE), "the export master key is not in it");
        expect(nv_channel_seed_init(&chain, export_master_key), "the seed chain");
        for (n = 0; n <= w; n++) {
            leaks += contains(package, sizeof(package), chain.seed, NV_KEY_SIZE);
            expect(nv_channel_keys_next(&chain, h2d, d2h), "the seed chain");
        }
        expect(leaks == 0, "no seed up to the withheld channel's is in it");

        /* As the relay leaves it: the driver's export master key is all zeros. */
        memset(&conf, 0, sizeof(conf));
        memset(slots, 0, sizeof(slots));
        conf.m_keySlot = slots;

        /* Every GSP and SEC2 key this release labels: from the package, and right. */
        for (keyspace = CC_KEYSPACE_GSP; keyspace <= CC_KEYSPACE_SEC2; keyspace++) {
            NvU16 count = keyspace == CC_KEYSPACE_GSP ? CC_KEYSPACE_GSP_SIZE : CC_KEYSPACE_SEC2_SIZE;

            for (local = 0; local < count; local++) {
                NvU32 global = CC_GKEYID_GEN(keyspace, local);
                const char *label = CC_GKEYID_GET_STR(global);
                const uint8_t *driver_key;
                NvU32 slot = 0;

                if (label == NULL)
                    continue;
                labels++;
                if (confComputeKeyStoreDeriveKey_GH100(&conf, global) != NV_OK) {
                    missing++;
                    continue;
                }
                confComputeGetKeySlotFromGlobalKeyId_IMPL(&conf, global, &slot);
                if (keyspace == CC_KEYSPACE_SEC2 &&
                    (local == CC_LKEYID_CPU_SEC2_HMAC_USER || local == CC_LKEYID_CPU_SEC2_HMAC_KERN ||
                     local == CC_LKEYID_CPU_SEC2_HMAC_SCRUBBER))
                    driver_key = (const uint8_t *)slots[slot].hmacBundle.key;
                else
                    driver_key = (const uint8_t *)slots[slot].cryptBundle.key;
                expect(nv_derive_key(export_master_key, label, mine) && memcmp(mine, driver_key, NV_KEY_SIZE) == 0,
                       label);
            }
        }
        expect(labels >= 13 && missing == 0, "every GSP and SEC2 key of this release is in the package");
        expect(confComputeKeyStoreDeriveKey_GH100(&conf, CC_GKEYID_GEN(CC_KEYSPACE_LCE2, CC_LKEYID_LCE_H2D_KERN))
                   == NV_ERR_OBJECT_NOT_FOUND,
               "a copy-engine key by label is not: Blackwell does not use them, and the driver says so");

        /* The channels, in order, with a SEC2 channel among them. */
        expect(confComputeDeriveInitialKeySeed_GB100(&conf) == NV_OK, "the first seed, without the key");
        expect(nv_channel_seed_init(&chain, export_master_key), "the seed chain");
        for (n = 0; n < w + 6; n++) {
            if (n == 2) {
                memset(&channel, 0, sizeof(channel));
                channel.engine = RM_ENGINE_TYPE_SEC2;
                expect(derive_via_channel(&conf, &channel) == NV_OK,
                       "a SEC2 channel");
            }
            memset(&channel, 0, sizeof(channel));
            channel.engine = RM_ENGINE_TYPE_COPY0;
            expect(derive_via_channel(&conf, &channel) == NV_OK &&
                   nv_channel_keys_next(&chain, h2d, d2h),
                   "the driver keys the channel");
            snprintf(what, sizeof(what), "channel %u of %u: its GPU-to-host key", n, w);
            expect(memcmp(channel.clientKmb.decryptBundle.key, d2h, NV_KEY_SIZE) == 0, what);
            if (n == w) {
                expect(memcmp(channel.clientKmb.encryptBundle.key, filler, NV_KEY_SIZE) == 0 &&
                       memcmp(h2d, withheld_h2d, NV_KEY_SIZE) == 0,
                       "the withheld channel: the filler in place of its host-to-GPU key");
            }
            else {
                snprintf(what, sizeof(what), "channel %u of %u: its host-to-GPU key", n, w);
                expect(memcmp(channel.clientKmb.encryptBundle.key, h2d, NV_KEY_SIZE) == 0, what);
            }
            if (n >= w) {
                snprintf(what, sizeof(what), "channel %u of %u: the seed after it", n, w);
                expect(memcmp(conf.channelKeySeed, chain.seed, NV_KEY_SIZE) == 0, what);
            }
        }
        snprintf(what, sizeof(what), "withheld channel %u: %d labelled keys, every channel's keys but one", w, labels);
        report(what, before);
    }

    /* Packages the driver must refuse. */
    before = failures;
    expect(nv_key_package_make(export_master_key, 3, package, withheld_h2d), "a package");
    memcpy(broken, package, sizeof(broken));
    broken[0] ^= 1;
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)) && !g_package.bValid, "a wrong magic");
    memcpy(broken, package, sizeof(broken));
    broken[NV_KEY_PACKAGE_OFFSET_WITHHELD] = NV_KEY_PACKAGE_MAX_CHANNELS;
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "a withheld place past the end");
    memcpy(broken, package, sizeof(broken));
    broken[NV_KEY_PACKAGE_OFFSET_CHANNELS + 3 * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE] = 1;
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "a key where the withheld channel's would be");
    memcpy(broken, package, sizeof(broken));
    memset(broken + NV_KEY_PACKAGE_OFFSET_CHANNELS, 0, NV_KEY_SIZE);
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "an all-zero channel key");
    memcpy(broken, package, sizeof(broken));
    memset(broken + NV_KEY_PACKAGE_OFFSET_LABELS + NV_KEY_PACKAGE_LABEL_SIZE - 1, 'x', 1);
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "a label with no end");
    expect(!spdmRelayPackageLoad(&g_package, package, sizeof(package) - 1), "a short package");
    memcpy(broken, package, sizeof(broken));
    broken[NV_KEY_PACKAGE_OFFSET_LABELS + (NV_KEY_PACKAGE_MAX_LABELS - 1) * NV_KEY_PACKAGE_LABEL_ENTRY_SIZE + 40] = 1;
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "something in an unused label slot");
    /* A withheld place of 32, with every channel slot filled, so that only the range check can catch it. */
    expect(nv_key_package_make(export_master_key, NV_KEY_PACKAGE_MAX_CHANNELS - 1, broken, withheld_h2d), "a package");
    memset(broken + NV_KEY_PACKAGE_OFFSET_CHANNELS + (NV_KEY_PACKAGE_MAX_CHANNELS - 1) * NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE,
           0x33, NV_KEY_PACKAGE_CHANNEL_ENTRY_SIZE);
    broken[NV_KEY_PACKAGE_OFFSET_WITHHELD] = NV_KEY_PACKAGE_MAX_CHANNELS;
    expect(!spdmRelayPackageLoad(&g_package, broken, sizeof(broken)), "a withheld place past the end, all slots filled");
    report("packages the driver refuses: 8 kinds", before);

    /* Without a package the hooks do nothing: parts 2 and 3 above ran on these same hooked functions. */
    spdmRelayPackageClear(&g_package);
}
#endif

static void check_small_things(void)
{
    uint8_t secret[48], key[NV_KEY_SIZE];
    char label[32];
    int before = failures;

    fill_random(secret, sizeof(secret));
    expect(nv_export_master_key(secret, sizeof(secret), key) && memcmp(key, secret, 32) == 0,
           "the export master key is the first 32 bytes");
    expect(!nv_export_master_key(secret, 31, key), "a short secret is refused");
    expect(!nv_lce_label(label, sizeof(label), 8, NV_HOST_TO_DEVICE, NV_KEY_KERNEL), "engine 8 is refused");
    expect(!nv_lce_label(label, sizeof(label), 18, NV_HOST_TO_DEVICE, NV_KEY_KERNEL), "engine 18 is refused");
    expect(!nv_lce_label(label, 8, 2, NV_HOST_TO_DEVICE, NV_KEY_KERNEL), "a short buffer is refused");
    expect(!nv_derive_key(key, "", key), "an empty label is refused");
    expect(CC_EXPORT_MASTER_KEY_SIZE_BYTES == NV_KEY_SIZE && CC_AES_256_GCM_KEY_SIZE_BYTES == NV_KEY_SIZE &&
           CC_HMAC_KEY_SIZE_BYTES == NV_KEY_SIZE,
           "the driver's key sizes are 32 bytes");
    report("key sizes, the cut to 32 bytes, and bad arguments", before);
}

int main(void)
{
    srand(20261210);

    printf("1. The building blocks\n");
    check_primitives();
    printf("2. Keys named by a label (Hopper; GSP and SEC2 keys on Blackwell)\n");
    check_labelled_keys();
    printf("3. One key pair per channel (Blackwell)\n");
    check_channel_keys();
    printf("4. Small things\n");
    check_small_things();
#ifdef WITH_RELAY_HOOKS
    printf("5. The relay's key package, through the hooked driver functions\n");
    check_package();
#endif

    printf("\n%d comparisons, %d failed\n", checks, failures);
    printf("%s\n", failures == 0 ? "all checks passed" : "SOME CHECKS FAILED");
    return failures == 0 ? 0 : 1;
}
