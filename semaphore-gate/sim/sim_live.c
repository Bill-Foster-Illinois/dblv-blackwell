/*
 * sim_live: live rounds with the Sentry in a process of its own, over UDP on
 * this machine, and the GPU simulated. Stage 1 of "Live rounds" in
 * ../README.md.
 *
 * In one process: the test (uvm_dblv_gate_test.c, unchanged), the simulated
 * GPU of sim_gpu.c, and the runner's link thread (../live_link.c). The
 * simulated GPU uses real AES-256-GCM (OpenSSL) with the keys of one
 * copy-engine channel, so that the Sentry (sentry/dblv_live, which uses
 * libspdm's AES-GCM) can seal and check as it would for a real GPU.
 *
 * Usage:
 *     sim_live KEY CHANNEL | --plain  [--port N] [--wait-s N] [--timeout-ms N]
 *              [--busy-poll] [--link-cpu N] [--gpu-delay-us N] [--not-strict]
 *              [--gpu-in-place]     the doorbell runs the GPU's work in the test's
 *                                   own thread: no hand-off to a GPU thread
 *              [--rdma ADDRESS]     over RDMA on ADDRESS (a build with -DWITH_RDMA)
 *              [--shared]           with --rdma: the mailbox in shared pages from
 *                                   shmem/dblv_shmem.ko, registered by its dma-buf
 *              [--address ADDRESS]  over UDP, listen there, not on 127.0.0.1
 *              [--hw-stamps IFACE]  over UDP: the card's port stamps, reported to the Sentry
 *
 * Then run dblv_live KEY CHANNEL against it. Built and run by run_live.sh.
 *
 * --plain, in place of KEY and CHANNEL: step 4, no Confidential Computing.
 * The plain doorbell: no keys, the GPU's work two plain copies. Run
 * dblv_live --plain against it.
 */

#define _GNU_SOURCE

#include <openssl/evp.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "uvm_stubs.h"
#include "uvm_dblv_gate_ioctl.h"
#include "live_link.h"
#ifdef WITH_RDMA
#include "live_rdma.h"
#endif
#include "nv_keys.h"

NV_STATUS uvm_test_dblv_gate(UVM_TEST_DBLV_GATE_PARAMS *params, struct file *filp);
void sim_live_start(unsigned wake_delay_us, bool in_place);
void sim_live_stop(void);

static uint8_t sim_h2d[NV_KEY_SIZE], sim_d2h[NV_KEY_SIZE];

/* The simulator's IVs carry the direction in byte 8: 1 host to GPU, 2 GPU to host. */
static const uint8_t *key_for(const UvmCslIv *iv)
{
    return iv->iv[8] == 1 ? sim_h2d : sim_d2h;
}

bool sim_live_seal(const UvmCslIv *iv, NvU8 *cipher, const NvU8 *plain, size_t size, NvU8 tag[16])
{
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int length = 0, final = 0;
    bool ok = ctx != NULL &&
              EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1 &&
              EVP_EncryptInit_ex(ctx, NULL, NULL, key_for(iv), iv->iv) == 1 &&
              EVP_EncryptUpdate(ctx, cipher, &length, plain, (int)size) == 1 &&
              EVP_EncryptFinal_ex(ctx, cipher + length, &final) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1;

    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

bool sim_live_open(const UvmCslIv *iv, NvU8 *plain, const NvU8 *cipher, size_t size, const NvU8 tag[16])
{
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int length = 0, final = 0;
    bool ok = ctx != NULL &&
              EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, 12, NULL) == 1 &&
              EVP_DecryptInit_ex(ctx, NULL, NULL, key_for(iv), iv->iv) == 1 &&
              EVP_DecryptUpdate(ctx, plain, &length, cipher, (int)size) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, (void *)tag) == 1 &&
              EVP_DecryptFinal_ex(ctx, plain + length, &final) == 1;

    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

int main(int argc, char **argv)
{
    static UVM_TEST_DBLV_GATE_MAILBOX own_box __attribute__((aligned(64)));
    UVM_TEST_DBLV_GATE_MAILBOX *box = &own_box;
    bool use_shared = false, in_place = false;
#ifdef WITH_RDMA
    live_shared_t shared = { NULL, 0, -1, false };
#endif
    UVM_TEST_DBLV_GATE_PARAMS params;
    UVM_TEST_DBLV_GATE_ROUND *results;
    unsigned long port = LIVE_DEFAULT_PORT, wait_s = 30, timeout_ms = 2000, delay_us = 0, channel, i;
    nv_channel_seed_t chain;
    uint8_t master[NV_KEY_SIZE];
    live_link_t link;
    pthread_t thread;
    FILE *key_file;
    bool strict = true;
    bool plain = false;
    int first_option = 3;
    const char *rdma_address = NULL;
    const char *udp_address = "127.0.0.1";
    unsigned flagged = 0;
    NV_STATUS run_status;
    int a;

    setvbuf(stdout, NULL, _IOLBF, 0);
    memset(&link, 0, sizeof(link));
    link.cpu = -1;
    if (argc >= 2 && strcmp(argv[1], "--plain") == 0) {
        plain = true;
        strict = false;
        first_option = 2;
    }
    if (!plain && argc < 3) {
        fprintf(stderr, "usage: sim_live KEY CHANNEL | --plain  [--port N] [--wait-s N] [--timeout-ms N] [--busy-poll]\n"
                        "                [--link-cpu N] [--gpu-delay-us N] [--not-strict] [--gpu-in-place]\n"
                        "                [--rdma ADDRESS [--shared]] [--address ADDRESS] [--hw-stamps IFACE]\n");
        return 2;
    }
    channel = plain ? 0 : strtoul(argv[2], NULL, 10);
    for (a = first_option; a < argc; a++) {
        if (strcmp(argv[a], "--port") == 0 && a + 1 < argc)
            port = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--wait-s") == 0 && a + 1 < argc)
            wait_s = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--timeout-ms") == 0 && a + 1 < argc)
            timeout_ms = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--gpu-in-place") == 0)
            in_place = true;
        else if (strcmp(argv[a], "--gpu-delay-us") == 0 && a + 1 < argc)
            delay_us = strtoul(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--link-cpu") == 0 && a + 1 < argc)
            link.cpu = (int)strtol(argv[++a], NULL, 10);
        else if (strcmp(argv[a], "--busy-poll") == 0)
            link.busy_poll = true;
        else if (strcmp(argv[a], "--address") == 0 && a + 1 < argc)
            udp_address = argv[++a];
        else if (strcmp(argv[a], "--hw-stamps") == 0 && a + 1 < argc)
            link.hw_stamps = argv[++a];
        else if (strcmp(argv[a], "--rdma") == 0 && a + 1 < argc)
            rdma_address = argv[++a];
        else if (strcmp(argv[a], "--shared") == 0)
            use_shared = true;
        else if (strcmp(argv[a], "--not-strict") == 0)
            strict = false;
        else if (strcmp(argv[a], "--plain") == 0 && plain)
            ;
        else {
            fprintf(stderr, "sim_live: unknown option %s\n", argv[a]);
            return 2;
        }
    }

    /* The channel's keys, as the GPU derives them. None for the plain doorbell. */
    if (!plain) {
        key_file = fopen(argv[1], "rb");
        if (!key_file || fread(master, 1, sizeof(master), key_file) != sizeof(master) ||
            !nv_channel_seed_init(&chain, master)) {
            fprintf(stderr, "sim_live: cannot read a 32-byte key from %s\n", argv[1]);
            return 1;
        }
        fclose(key_file);
        for (i = 0; i <= channel; i++)
            nv_channel_keys_next(&chain, sim_h2d, sim_d2h);
        nv_wipe(master, sizeof(master));
    }

    g_uvm_global.conf_computing_enabled = !plain;
    sim_live_start((unsigned)delay_us, in_place);

    link.timeout_ms = (unsigned)timeout_ms;
    if (use_shared) {
#ifdef WITH_RDMA
        char why[200];

        if (!rdma_address || !live_shared_alloc(&shared, sizeof(*box), why, sizeof(why))) {
            printf("sim_live: %s\n", rdma_address ? why : "--shared goes with --rdma");
            sim_live_stop();
            return 2;
        }
        box = shared.memory;
        printf("sim_live: the mailbox is in %s\n", shared.shared ? "shared pages" : "the module's pages, not shared");
#else
        printf("sim_live: built without RDMA\n");
        sim_live_stop();
        return 2;
#endif
    }
    link.box = box;
    memset(box, 0, sizeof(*box));
    if (rdma_address) {
#ifdef WITH_RDMA
        if (!live_link_open_rdma(&link, rdma_address, (uint16_t)port, (unsigned)wait_s, shared.fd)) {
            printf("sim_live: %s\n", link.error);
            sim_live_stop();
            return 1;
        }
#else
        printf("sim_live: built without RDMA\n");
        sim_live_stop();
        return 2;
#endif
    }
    else if (!live_link_open(&link, udp_address, (uint16_t)port, (unsigned)wait_s)) {
        printf("sim_live: %s\n", link.error);
        sim_live_stop();
        return 1;
    }
    results = calloc(link.rounds, sizeof(*results));
    if (!results || (!use_shared && mlock(box, sizeof(*box)) != 0)) {
        printf("sim_live: out of memory\n");
        return 1;
    }
    pthread_create(&thread, NULL, live_link_serve, &link);

    memset(&params, 0, sizeof(params));
    params.mode = (plain ? UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL : UVM_TEST_DBLV_GATE_MODE_DOORBELL) |
                  UVM_TEST_DBLV_GATE_MODE_LIVE | (strict ? UVM_TEST_DBLV_GATE_MODE_STRICT : 0);
    params.rounds = link.rounds;
    params.timeout_ms = timeout_ms;
    params.results = (NvU64)(uintptr_t)results;
    params.mailbox = (NvU64)(uintptr_t)box;
    params.channel = UVM_TEST_DBLV_GATE_CHANNEL_PICK(UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU, 0);
    params.rmStatus = uvm_test_dblv_gate(&params, NULL);

    link.stop = true;
    pthread_join(thread, NULL);
#ifdef WITH_RDMA
    live_link_close_rdma(&link);
    live_shared_free(&shared);
#endif

    run_status = params.rmStatus;
    for (i = 0; i < params.rounds_done; i++)
        flagged += results[i].flags != 0;
    printf("sim_live: the test ran %u of %u rounds, %u flagged, status 0x%x; the link served %u%s%s\n",
           params.rounds_done, link.rounds, flagged, run_status, link.served,
           link.error[0] ? ": " : "", link.error);

    memset(&params, 0, sizeof(params));
    params.mode = UVM_TEST_DBLV_GATE_MODE_RELEASE;
    uvm_test_dblv_gate(&params, NULL);
    sim_live_stop();
    nv_wipe(sim_h2d, sizeof(sim_h2d));
    nv_wipe(sim_d2h, sizeof(sim_d2h));
    free(results);
    return (run_status == NV_OK && flagged == 0 && link.served == link.rounds) ? 0 : 1;
}
