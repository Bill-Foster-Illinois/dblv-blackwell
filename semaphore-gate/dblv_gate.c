/*
 * DBLV semaphore-gate experiment: user-space runner.
 *
 * Opens /dev/nvidia-uvm, registers one GPU, and calls the built-in test that
 * apply_to_driver.py adds to the nvidia-uvm module. Writes one CSV line for
 * each round and prints a summary.
 *
 * Build:   gcc -O2 -Wall -Wextra -o dblv_gate dblv_gate.c live_link.c -lpthread
 * Run:     sudo ./dblv_gate --mode both --rounds 100000 --cpu 3 --out rounds.csv
 *          sudo ./dblv_gate --mode doorbell-both ...   in Confidential Computing mode
 *          sudo ./dblv_gate --mode doorbell --sentry-nonces table.bin --crypto-out rounds.bin ...
 *                                                       with the Sentry's nonces
 *          sudo ./dblv_gate --mode doorbell --live 2325 --strict ...       live rounds: a Sentry (dblv_live)
 *                                                       sends each nonce over the network
 *          sudo ./dblv_gate --mode plain-doorbell --live-rdma 2326 ...     the same without Confidential
 *                                                       Computing: plain copies, for timing only
 * Help:    ./dblv_gate --help
 *
 * The module must be loaded with uvm_enable_builtin_tests=1.
 *
 * The three driver calls used here, and the layout of their arguments, are
 * copied from NVIDIA open-gpu-kernel-modules 620.85.02. apply_to_driver.py
 * checks them against the driver tree it patches.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <inttypes.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "uvm_dblv_gate_ioctl.h"
#include "live_link.h"
#ifdef WITH_RDMA
#include "live_rdma.h"
#endif

#include <pthread.h>

_Static_assert(sizeof(UVM_TEST_DBLV_GATE_PARAMS) == UVM_TEST_DBLV_GATE_PARAMS_SIZE,
               "UVM_TEST_DBLV_GATE_PARAMS has an unexpected size");
_Static_assert(sizeof(UVM_TEST_DBLV_GATE_SEALED) == UVM_TEST_DBLV_GATE_SEALED_SIZE,
               "UVM_TEST_DBLV_GATE_SEALED has an unexpected size");
_Static_assert(sizeof(UVM_TEST_DBLV_GATE_CRYPTO) == UVM_TEST_DBLV_GATE_CRYPTO_SIZE,
               "UVM_TEST_DBLV_GATE_CRYPTO has an unexpected size");

/* From uvm_linux_ioctl.h */
#define UVM_INITIALIZE 0x30000001
typedef struct
{
    NvU64     flags;
    NV_STATUS rmStatus;
} UVM_INITIALIZE_PARAMS;

/* From uvm_ioctl.h */
#define UVM_REGISTER_GPU UVM_IOCTL_BASE(37)
typedef struct
{
    NvU8      gpu_uuid[16];
    NvU8      numaEnabled;
    NvS32     numaNodeId;
    NvS32     rmCtrlFd;
    NvU32     hClient;
    NvU32     hSmcPartRef;
    NV_STATUS rmStatus;
} UVM_REGISTER_GPU_PARAMS;

_Static_assert(sizeof(UVM_REGISTER_GPU_PARAMS) == 40, "UVM_REGISTER_GPU_PARAMS has an unexpected size");

/* From uvm_test_ioctl.h: the driver's own test, which parks a channel for 10 ms. */
#define UVM_TEST_HOST_SANITY_DEFAULT_NUMBER 88
typedef struct
{
    NV_STATUS rmStatus;
} UVM_TEST_HOST_SANITY_PARAMS;

#define UVM_DEVICE "/dev/nvidia-uvm"

static void die(const char *message)
{
    fprintf(stderr, "error: %s\n", message);
    exit(1);
}

/*
 * The driver lets a process register a GPU with UVM only if it holds that
 * GPU's device file open (nv_is_gpu_accessible). CUDA programs open it first.
 * So does this runner: every /dev/nvidiaN node, kept open for the whole run.
 */
static int open_gpu_device_files(void)
{
    glob_t nodes;
    size_t i;
    int opened = 0;

    if (glob("/dev/nvidia[0-9]*", 0, NULL, &nodes) != 0)
        return 0;
    for (i = 0; i < nodes.gl_pathc; i++) {
        if (open(nodes.gl_pathv[i], O_RDWR | O_CLOEXEC) >= 0)
            opened++;
        else
            fprintf(stderr, "warning: cannot open %s: %s\n", nodes.gl_pathv[i], strerror(errno));
    }
    globfree(&nodes);
    return opened;
}

static void usage(FILE *out)
{
    fputs(
        "usage: dblv_gate [options]\n"
        "\n"
        "  --mode MODE             what follows the gate (default both)\n"
        "                            gate: a marker, to time the bare wake\n"
        "                            copy: a copy-engine round, host to GPU to host\n"
        "                            both: marker, then the copy-engine round\n"
        "                            secure: decrypt the nonce into protected GPU\n"
        "                              memory, encrypt it back out (step 2; needs\n"
        "                              Confidential Computing mode)\n"
        "                            secure-both: marker, then the secure round\n"
        "                              (step 2 faults on a real GPU: its gate reads\n"
        "                              host memory in the clear)\n"
        "                            doorbell: the secure round, queued on the GPU\n"
        "                              and started by the CPU ringing its doorbell\n"
        "                              (step 3; needs Confidential Computing mode)\n"
        "                            doorbell-both: a marker first, then the round\n"
        "                            plain-doorbell: the doorbell round without\n"
        "                              Confidential Computing, plain copies in place\n"
        "                              of the decryption and encryption (step 4).\n"
        "                              For timing only: no keys, so nothing proves\n"
        "                              that the GPU answered\n"
        "                            plain-doorbell-both: a marker first, then that\n"
        "  --no-barrier            doorbell modes: no flush after the marker or the\n"
        "                          decryption (or first copy); a wrong answer is\n"
        "                          flagged 0x8\n"
        "  --crypto-out FILE       doorbell modes: write, for each round, the nonce as\n"
        "                          the GPU received it and the answer it sent back,\n"
        "                          with their IVs, 120 bytes a round, for the Sentry\n"
        "                          (sentry/dblv_nonce)\n"
        "  --sentry-nonces FILE    doorbell modes: use the Sentry's sealed nonces, made\n"
        "                          by dblv_nonce prepare. A round whose IV has no\n"
        "                          nonce in the table uses the test's own and is\n"
        "                          flagged 0x40. Use with --crypto-out and\n"
        "                          --channel-index, as the table was made for one\n"
        "                          channel.\n"
        "  --probe                 doorbell-both only: probe rounds for a Sentry that\n"
        "                          withheld the channel's host-to-GPU key. The GPU\n"
        "                          encrypts the marker only; nothing is decrypted.\n"
        "                          Use with --crypto-out, for dblv_nonce probe.\n"
        "  --strict                with --sentry-nonces: never the test's own nonce.\n"
        "                          A round with none in the table ends the run,\n"
        "                          flagged 0x80. Needed when the key is withheld.\n"
        "  --live PORT             doorbell modes: live rounds. Wait for a Sentry\n"
        "                          (sentry/dblv_live) on UDP PORT; it says how many\n"
        "                          rounds, and sends each round's nonce while the\n"
        "                          round waits. With --strict for a withheld key.\n"
        "                          With the plain doorbell, the Sentry runs with\n"
        "                          --plain and sends the nonce in the clear.\n"
        "  --live-rdma PORT        the same over RDMA: the Sentry writes each nonce\n"
        "                          straight into the test's mailbox. Needs a build\n"
        "                          with -DWITH_RDMA and an RDMA device on the address.\n"
        "  --shared-mailbox        with --live-rdma: the mailbox in shared pages from\n"
        "                          shmem/dblv_shmem.ko, which a card can write in a\n"
        "                          confidential VM, registered by its dma-buf\n"
        "  --live-address ADDRESS  listen there (default 127.0.0.1)\n"
        "  --link-cpu N            pin the network thread to CPU N\n"
        "  --busy-poll             the network thread spins on its socket\n"
        "  --hw-stamps IFACE       with --live: the card on IFACE stamps the UDP\n"
        "                          packets in hardware; the host's port interval\n"
        "                          goes to the Sentry in each ready message\n"
        "  --channel-index N       run on channel N of the driver's pool for that kind,\n"
        "                          not the one the driver chooses (secure and doorbell)\n"
        "  --channel cpu-to-gpu|gpu-to-cpu\n"
        "                          the kind of channel for the secure or doorbell round\n"
        "                          (default cpu-to-gpu)\n"
        "  --rounds N              rounds to run (default 1000, at most 10000000),\n"
        "                          all in one call to the test\n"
        "  --park-us U             microseconds to leave the GPU parked before\n"
        "                          opening the gate, or before ringing the\n"
        "                          doorbell (default 100)\n"
        "  --timeout-ms T          limit for each wait (default 2000, at most 60000)\n"
        "  --cpu N                 pin to CPU N\n"
        "  --gpu N                 use the Nth GPU listed under /proc (default 0)\n"
        "  --uuid GPU-xxxxxxxx-... use this GPU UUID and do not read /proc\n"
        "  --out FILE              write one CSV line for each round\n"
        "  --stock                 first run the driver's own host test, which\n"
        "                          parks a channel on a semaphore for 10 ms.\n"
        "                          Not in Confidential Computing mode: it writes\n"
        "                          host memory in the clear, and the GPU faults.\n"
        "  --stock-number N        call number of that test (default 88)\n"
        "  --release               free the buffers, and the hold on the GPU, that\n"
        "                          the test keeps from one run to the next, and stop.\n"
        "                          Unloading nvidia-uvm frees them too.\n"
        "  --help\n",
        out);
}

static int hex_value(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* "GPU-9f8e7d6c-1234-5678-9abc-def012345678" to 16 bytes. Returns 0 on success. */
static int parse_uuid(const char *text, NvU8 uuid[16])
{
    int digits = 0;
    int high = -1;

    if (strncmp(text, "GPU-", 4) == 0)
        text += 4;

    for (; *text != '\0' && *text != '\n' && *text != ' ' && *text != '\t'; text++) {
        int value;

        if (*text == '-')
            continue;

        value = hex_value((unsigned char)*text);
        if (value < 0 || digits >= 32)
            return -1;

        if (high < 0) {
            high = value;
        }
        else {
            uuid[digits / 2] = (NvU8)((high << 4) | value);
            high = -1;
        }
        digits++;
    }

    return digits == 32 ? 0 : -1;
}

/* Read the UUID of the Nth GPU from /proc/driver/nvidia/gpus/<address>/information. */
static void find_uuid(unsigned int index, NvU8 uuid[16], char *shown, size_t shown_size)
{
    glob_t found;
    char line[256];
    FILE *file;

    if (glob("/proc/driver/nvidia/gpus/*/information", 0, NULL, &found) != 0 || found.gl_pathc == 0)
        die("no GPU under /proc/driver/nvidia/gpus. Is the nvidia module loaded?");

    if (index >= found.gl_pathc)
        die("--gpu is larger than the number of GPUs");

    file = fopen(found.gl_pathv[index], "r");
    if (!file)
        die("cannot read the GPU information file under /proc");

    while (fgets(line, sizeof(line), file)) {
        const char *value;

        if (strncmp(line, "GPU UUID:", 9) != 0)
            continue;

        value = line + 9;
        while (*value == ' ' || *value == '\t')
            value++;

        if (parse_uuid(value, uuid) != 0)
            break;

        snprintf(shown, shown_size, "%.48s", value);
        shown[strcspn(shown, "\r\n")] = '\0';
        fclose(file);
        globfree(&found);
        return;
    }

    fclose(file);
    globfree(&found);
    die("the GPU has no UUID under /proc yet. Run nvidia-smi once, or pass --uuid.");
}

static void check_ioctl(int result, const char *name)
{
    if (result == 0)
        return;

    if (errno == ENOSYS)
        fprintf(stderr, "error: %s: the module was loaded without uvm_enable_builtin_tests=1\n", name);
    else if (errno == EINVAL)
        fprintf(stderr, "error: %s: the module does not know this call. Was the driver patched and reloaded?\n", name);
    else
        fprintf(stderr, "error: %s: %s\n", name, strerror(errno));

    exit(1);
}

static int compare_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;

    return (x > y) - (x < y);
}

/* Print count, minimum, median, 99th percentile and maximum, in microseconds. */
/*
 * For each channel the rounds ran on: how many, and the fastest, 5% and
 * median answer. values is scratch space for up to count entries.
 */
static void summarize_by_channel(const UVM_TEST_DBLV_GATE_ROUND *results, size_t count, uint64_t *values)
{
    NvU32 seen[64];
    size_t kinds = 0;
    size_t i, k;

    for (i = 0; i < count && kinds < 64; i++) {
        if (results[i].flags != 0)
            continue;
        for (k = 0; k < kinds && seen[k] != results[i].channel_id; k++)
            ;
        if (k == kinds)
            seen[kinds++] = results[i].channel_id;
    }

    printf("by channel (answer, us):\n");
    for (k = 0; k < kinds; k++) {
        size_t n = 0;
        NvU32 runlist = 0, ce = 0, index = 0;

        for (i = 0; i < count; i++) {
            if (results[i].flags != 0 || results[i].channel_id != seen[k])
                continue;
            values[n++] = results[i].copy_ns;
            runlist = results[i].runlist_id;
            ce = results[i].ce_index;
            index = results[i].channel_index;
        }
        qsort(values, n, sizeof(values[0]), compare_u64);
        printf("  channel %4u (pool index %u, copy engine %u, runlist %u)  n=%-8zu min %9.3f  5%% %9.3f  median %9.3f\n",
               seen[k], index, ce, runlist, n,
               values[0] / 1000.0, values[(size_t)((n - 1) * 0.05)] / 1000.0, values[n / 2] / 1000.0);
    }
}

static void summarize(const char *label, uint64_t *values, size_t count)
{
    if (count == 0) {
        printf("%-22s no samples\n", label);
        return;
    }

    qsort(values, count, sizeof(values[0]), compare_u64);

    printf("%-22s n=%-8zu min %9.3f  median %9.3f  p99 %9.3f  max %9.3f  (us)\n",
           label,
           count,
           values[0] / 1000.0,
           values[count / 2] / 1000.0,
           values[(size_t)((count - 1) * 0.99)] / 1000.0,
           values[count - 1] / 1000.0);
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        {"mode",         required_argument, NULL, 'm'},
        {"channel",      required_argument, NULL, 'C'},
        {"rounds",       required_argument, NULL, 'r'},
        {"park-us",      required_argument, NULL, 'p'},
        {"timeout-ms",   required_argument, NULL, 't'},
        {"cpu",          required_argument, NULL, 'c'},
        {"gpu",          required_argument, NULL, 'g'},
        {"uuid",         required_argument, NULL, 'u'},
        {"out",          required_argument, NULL, 'o'},
        {"stock",        no_argument,       NULL, 's'},
        {"stock-number", required_argument, NULL, 'n'},
        {"release",      no_argument,       NULL, 'R'},
        {"no-barrier",   no_argument,       NULL, 'B'},
        {"channel-index", required_argument, NULL, 'I'},
        {"crypto-out",   required_argument, NULL, 'X'},
        {"sentry-nonces", required_argument, NULL, 'S'},
        {"probe",        no_argument,       NULL, 'P'},
        {"strict",       no_argument,       NULL, 'T'},
        {"live",         required_argument, NULL, 'L'},
        {"live-address", required_argument, NULL, 'A'},
        {"link-cpu",     required_argument, NULL, 'K'},
        {"busy-poll",    no_argument,       NULL, 'Y'},
        {"hw-stamps",    required_argument, NULL, 'W'},
        {"live-rdma",    required_argument, NULL, 'D'},
        {"shared-mailbox", no_argument,     NULL, 'H'},
        {"help",         no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    NvU32 mode = UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_COPY;
    NvU32 channel = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;
    const NvU32 any_copy = UVM_TEST_DBLV_GATE_MODE_COPY | UVM_TEST_DBLV_GATE_MODE_SECURE_COPY |
                           UVM_TEST_DBLV_GATE_MODE_DOORBELL | UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
    const NvU32 cc_modes = UVM_TEST_DBLV_GATE_MODE_SECURE_COPY | UVM_TEST_DBLV_GATE_MODE_DOORBELL;
    const NvU32 doorbells = UVM_TEST_DBLV_GATE_MODE_DOORBELL | UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
    unsigned long long rounds = 1000;
    unsigned long long park_us = 100;
    unsigned long long timeout_ms = 2000;
    long cpu = -1;
    unsigned int gpu_index = 0;
    const char *uuid_text = NULL;
    const char *out_path = NULL;
    const char *crypto_path = NULL;
    const char *nonces_path = NULL;
    UVM_TEST_DBLV_GATE_CRYPTO *crypto = NULL;
    UVM_TEST_DBLV_GATE_SEALED *nonces = NULL;
    size_t nonce_count = 0;
    unsigned long long own_nonces = 0;
    int run_stock = 0;
    int run_probe = 0;
    unsigned long live_port = 0;
    int live_rdma = 0;
    int shared_mailbox = 0;
#ifdef WITH_RDMA
    live_shared_t shared = { NULL, 0, -1, false };
#endif
    const char *live_address = "127.0.0.1";
    static live_link_t link;
    UVM_TEST_DBLV_GATE_MAILBOX *box = NULL;
    pthread_t link_thread;
    int run_strict = 0;
    int run_release = 0;
    int no_barrier = 0;
    long channel_index = -1;
    unsigned int stock_number = UVM_TEST_HOST_SANITY_DEFAULT_NUMBER;

    UVM_INITIALIZE_PARAMS init_params;
    UVM_REGISTER_GPU_PARAMS register_params;
    UVM_TEST_DBLV_GATE_PARAMS *params;
    UVM_TEST_DBLV_GATE_ROUND *results;
    char uuid_shown[64] = "";
    FILE *out = NULL;
    uint64_t *submit_ns;
    uint64_t *gate_ns;
    uint64_t *copy_ns;
    size_t submit_count = 0;
    size_t gate_count = 0;
    size_t copy_count = 0;
    unsigned long long done = 0;
    unsigned long long flagged = 0;
    NV_STATUS last_status = 0;
    int fd;
    int option;

    link.cpu = -1;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
            case 'm':
                if (strcmp(optarg, "gate") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_MARKER;
                else if (strcmp(optarg, "copy") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_COPY;
                else if (strcmp(optarg, "both") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_COPY;
                else if (strcmp(optarg, "secure") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_SECURE_COPY;
                else if (strcmp(optarg, "secure-both") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_SECURE_COPY;
                else if (strcmp(optarg, "doorbell") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_DOORBELL;
                else if (strcmp(optarg, "doorbell-both") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_DOORBELL;
                else if (strcmp(optarg, "plain-doorbell") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
                else if (strcmp(optarg, "plain-doorbell-both") == 0)
                    mode = UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL;
                else
                    die("--mode must be gate, copy, both, secure, secure-both, doorbell, doorbell-both, "
                        "plain-doorbell or plain-doorbell-both");
                break;
            case 'C':
                if (strcmp(optarg, "cpu-to-gpu") == 0)
                    channel = UVM_TEST_DBLV_GATE_CHANNEL_CPU_TO_GPU;
                else if (strcmp(optarg, "gpu-to-cpu") == 0)
                    channel = UVM_TEST_DBLV_GATE_CHANNEL_GPU_TO_CPU;
                else
                    die("--channel must be cpu-to-gpu or gpu-to-cpu");
                break;
            case 'r':
                rounds = strtoull(optarg, NULL, 10);
                break;
            case 'p':
                park_us = strtoull(optarg, NULL, 10);
                break;
            case 't':
                timeout_ms = strtoull(optarg, NULL, 10);
                break;
            case 'c':
                cpu = strtol(optarg, NULL, 10);
                break;
            case 'g':
                gpu_index = (unsigned int)strtoul(optarg, NULL, 10);
                break;
            case 'u':
                uuid_text = optarg;
                break;
            case 'o':
                out_path = optarg;
                break;
            case 's':
                run_stock = 1;
                break;
            case 'I':
                channel_index = strtol(optarg, NULL, 10);
                if (channel_index < 0 || channel_index > 254)
                    die("--channel-index must be between 0 and 254");
                break;
            case 'B':
                no_barrier = 1;
                break;
            case 'R':
                run_release = 1;
                break;
            case 'X':
                crypto_path = optarg;
                break;
            case 'S':
                nonces_path = optarg;
                break;
            case 'P':
                run_probe = 1;
                break;
            case 'T':
                run_strict = 1;
                break;
            case 'L':
                live_port = strtoul(optarg, NULL, 10);
                if (live_port == 0 || live_port > 65535)
                    die("--live takes a UDP port");
                break;
            case 'A':
                live_address = optarg;
                break;
            case 'K':
                link.cpu = (int)strtol(optarg, NULL, 10);
                link.cpu = link.cpu < 0 ? -1 : link.cpu;
                break;
            case 'Y':
                link.busy_poll = true;
                break;
            case 'D':
#ifdef WITH_RDMA
                live_port = strtoul(optarg, NULL, 10);
                live_rdma = 1;
                if (live_port == 0 || live_port > 65535)
                    die("--live-rdma takes a port");
                break;
#else
                die("this runner was built without RDMA: build it with -DWITH_RDMA live_rdma.c -libverbs -lrdmacm");
                break;
#endif
            case 'H':
                shared_mailbox = 1;
                break;
            case 'W':
                link.hw_stamps = optarg;
                break;
            case 'n':
                stock_number = (unsigned int)strtoul(optarg, NULL, 10);
                break;
            case 'h':
                usage(stdout);
                return 0;
            default:
                usage(stderr);
                return 1;
        }
    }

    if (rounds == 0 || rounds > UVM_TEST_DBLV_GATE_MAX_ROUNDS)
        die("--rounds must be between 1 and 10000000");

    if (cpu >= 0) {
        cpu_set_t set;

        CPU_ZERO(&set);
        CPU_SET((int)cpu, &set);
        if (sched_setaffinity(0, sizeof(set), &set) != 0)
            die("cannot pin to that CPU");
    }

    memset(&register_params, 0, sizeof(register_params));
    if (uuid_text) {
        if (parse_uuid(uuid_text, register_params.gpu_uuid) != 0)
            die("--uuid is not a GPU UUID");
        snprintf(uuid_shown, sizeof(uuid_shown), "%.48s", uuid_text);
    }
    else {
        find_uuid(gpu_index, register_params.gpu_uuid, uuid_shown, sizeof(uuid_shown));
    }

    if (open_gpu_device_files() == 0)
        die("no /dev/nvidiaN device file could be opened. Run nvidia-smi once to create them.");

    fd = open(UVM_DEVICE, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "error: cannot open %s: %s\n", UVM_DEVICE, strerror(errno));
        return 1;
    }

    memset(&init_params, 0, sizeof(init_params));
    check_ioctl(ioctl(fd, UVM_INITIALIZE, &init_params), "UVM_INITIALIZE");
    if (init_params.rmStatus != 0) {
        fprintf(stderr, "error: UVM_INITIALIZE returned status 0x%x\n", init_params.rmStatus);
        return 1;
    }

    /* The control file and handles are needed only for partitioned (SMC) GPUs. */
    register_params.rmCtrlFd = -1;
    check_ioctl(ioctl(fd, UVM_REGISTER_GPU, &register_params), "UVM_REGISTER_GPU");
    if (register_params.rmStatus != 0) {
        fprintf(stderr, "error: UVM_REGISTER_GPU returned status 0x%x for %s\n", register_params.rmStatus, uuid_shown);
        return 1;
    }

    printf("GPU %s registered\n", uuid_shown);

    params = calloc(1, sizeof(*params));
    if (!params)
        die("out of memory");

    if (run_release) {
        params->mode = UVM_TEST_DBLV_GATE_MODE_RELEASE;
        params->rounds = 0;
        check_ioctl(ioctl(fd, UVM_TEST_DBLV_GATE, params), "UVM_TEST_DBLV_GATE");
        if (params->rmStatus != 0) {
            fprintf(stderr, "error: the release returned status 0x%x\n", params->rmStatus);
            return 1;
        }
        printf("released the test's kept buffers and its hold on the GPU\n");
        return 0;
    }

    /*
     * Ask the test whether Confidential Computing is on, before anything
     * runs: a call with no rounds is refused, but reports the mode. In that
     * mode the GPU may not write host memory in the clear. A plain write is
     * a fault that only a reboot clears (seen on Verda, December 2026).
     */
    params->mode = UVM_TEST_DBLV_GATE_MODE_MARKER;
    params->rounds = 0;
    check_ioctl(ioctl(fd, UVM_TEST_DBLV_GATE, params), "UVM_TEST_DBLV_GATE");
    printf("Confidential Computing: %s\n", params->conf_computing ? "on" : "off");
    if (params->conf_computing && run_stock)
        die("--stock cannot run in Confidential Computing mode: the driver's own test writes host memory "
            "in the clear, and the GPU faults until the next reboot. Leave out --stock.");
    if (params->conf_computing && !(mode & cc_modes))
        die("in Confidential Computing mode only --mode doorbell, doorbell-both, secure or secure-both can run");
    if (!params->conf_computing && (mode & cc_modes))
        die("--mode doorbell, doorbell-both, secure and secure-both need Confidential Computing mode; "
            "without it, --mode plain-doorbell or plain-doorbell-both");
    if (mode & UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL)
        printf("plain doorbell: no keys, plain copies. For timing only: nothing proves that the GPU answered\n");

    if (run_stock) {
        UVM_TEST_HOST_SANITY_PARAMS stock_params;

        memset(&stock_params, 0, sizeof(stock_params));
        check_ioctl(ioctl(fd, UVM_IOCTL_BASE(200 + stock_number), &stock_params), "UVM_TEST_HOST_SANITY");
        printf("driver's own host test (call %u): status 0x%x%s\n",
               200 + stock_number,
               stock_params.rmStatus,
               stock_params.rmStatus == 0 ? ", passed" : ", FAILED");
        if (stock_params.rmStatus != 0)
            return 1;
    }

    /* Live rounds: the Sentry says how many, before anything is set up. */
    if (live_port) {
        if (!(mode & doorbells) || run_probe || nonces_path)
            die("--live goes with a doorbell mode, and not with --probe or --sentry-nonces");
        link.timeout_ms = (unsigned)timeout_ms;
        if (shared_mailbox && !live_rdma)
            die("--shared-mailbox goes with --live-rdma");
        if (link.hw_stamps && live_rdma)
            die("--hw-stamps goes with --live (UDP)");
#ifdef WITH_RDMA
        if (shared_mailbox) {
            char why[200];

            /* Shared pages, always in memory: a card can write them in a confidential VM. */
            if (!live_shared_alloc(&shared, sizeof(*box), why, sizeof(why))) {
                fprintf(stderr, "error: %s\n", why);
                return 1;
            }
            box = shared.memory;
            printf("live: the mailbox is in %s\n", shared.shared ? "shared pages (memory encryption is on)"
                                                               : "the module's pages (no memory encryption here)");
        }
        else
#endif
        {
            box = aligned_alloc(64, sizeof(*box));
            if (!box)
                die("out of memory");
            if (mlock(box, sizeof(*box)) != 0)
                die("cannot lock the live mailbox in memory (mlock); run as root");
        }
        memset(box, 0, sizeof(*box));
        link.box = box;
#ifdef WITH_RDMA
        if (live_rdma) {
            /* Over RDMA the Sentry writes into the mailbox itself, so it must exist first. */
            if (!live_link_open_rdma(&link, live_address, (uint16_t)live_port, 600, shared.fd)) {
                fprintf(stderr, "error: %s\n", link.error);
                return 1;
            }
        }
        else
#endif
        if (!live_link_open(&link, live_address, (uint16_t)live_port, 600)) {
            fprintf(stderr, "error: %s\n", link.error);
            return 1;
        }
        (void)live_rdma;
        rounds = link.rounds;
        mode |= UVM_TEST_DBLV_GATE_MODE_LIVE;
    }

    submit_ns = calloc(rounds, sizeof(*submit_ns));
    gate_ns = calloc(rounds, sizeof(*gate_ns));
    copy_ns = calloc(rounds, sizeof(*copy_ns));
    if (!submit_ns || !gate_ns || !copy_ns)
        die("out of memory");

    if (out_path) {
        out = fopen(out_path, "w");
        if (!out)
            die("cannot open the --out file");
        fprintf(out, "round,submit_ns,gate_ns,copy_ns,flags,channel_id,runlist_id,ce_index,channel_index,gpfifo_put\n");
    }

    /*
     * The whole run is one call, so that the test sets up its buffers once.
     * The test writes each round's result here while it holds the driver's
     * lock, and will not wait for a page, so the results are touched and
     * locked in memory first.
     */
    results = calloc(rounds, sizeof(*results));
    if (!results)
        die("out of memory");
    memset(results, 0, rounds * sizeof(*results));
    if (mlock(results, rounds * sizeof(*results)) != 0)
        die("cannot lock the results in memory (mlock); run as root, or with fewer --rounds");

    /* The records and the Sentry's table are locked in memory too. */
    if (crypto_path) {
        if (!(mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL))
            die("--crypto-out goes with --mode doorbell or doorbell-both");
        crypto = calloc(rounds, sizeof(*crypto));
        if (!crypto)
            die("out of memory");
        memset(crypto, 0, rounds * sizeof(*crypto));
        if (mlock(crypto, rounds * sizeof(*crypto)) != 0)
            die("cannot lock the crypto records in memory (mlock); run as root, or with fewer --rounds");
    }

    if (nonces_path) {
        FILE *table;
        long size;

        if (!(mode & UVM_TEST_DBLV_GATE_MODE_DOORBELL))
            die("--sentry-nonces goes with --mode doorbell or doorbell-both");
        table = fopen(nonces_path, "rb");
        if (!table || fseek(table, 0, SEEK_END) != 0 || (size = ftell(table)) < 0 || fseek(table, 0, SEEK_SET) != 0)
            die("cannot read the --sentry-nonces file");
        if (size == 0 || size % UVM_TEST_DBLV_GATE_SEALED_SIZE != 0 ||
            size / UVM_TEST_DBLV_GATE_SEALED_SIZE > UVM_TEST_DBLV_GATE_MAX_ROUNDS)
            die("the --sentry-nonces file is not a table of 48-byte entries");
        nonce_count = (size_t)size / UVM_TEST_DBLV_GATE_SEALED_SIZE;
        nonces = calloc(nonce_count, sizeof(*nonces));
        if (!nonces)
            die("out of memory");
        if (fread(nonces, sizeof(*nonces), nonce_count, table) != nonce_count)
            die("cannot read the --sentry-nonces file");
        fclose(table);
        if (mlock(nonces, nonce_count * sizeof(*nonces)) != 0)
            die("cannot lock the Sentry's nonces in memory (mlock); run as root");
        mode |= UVM_TEST_DBLV_GATE_MODE_SENTRY_NONCE;
        printf("the Sentry's nonces: %zu, for IV counters from %u\n",
               nonce_count,
               (unsigned)nonces[0].iv[0] | ((unsigned)nonces[0].iv[1] << 8) | ((unsigned)nonces[0].iv[2] << 16) |
                   ((unsigned)nonces[0].iv[3] << 24));
        if (channel_index < 0)
            printf("warning: no --channel-index; the driver may choose a channel the table was not made for\n");
        if (!crypto_path)
            printf("warning: no --crypto-out; the Sentry will have nothing to check\n");
    }

    if (run_probe) {
        if (mode != (UVM_TEST_DBLV_GATE_MODE_MARKER | UVM_TEST_DBLV_GATE_MODE_DOORBELL) || nonces_path)
            die("--probe goes with --mode doorbell-both, and not with --sentry-nonces");
        mode |= UVM_TEST_DBLV_GATE_MODE_PROBE;
        printf("probe rounds: the marker only, and the host's own seal of a test nonce\n");
        if (!crypto_path)
            printf("warning: no --crypto-out; the Sentry will have nothing to check\n");
    }

    if (run_strict) {
        if (!nonces_path && !live_port)
            die("--strict goes with --sentry-nonces or --live");
        if (mode & UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL)
            die("--strict is for a withheld key; the plain doorbell has no keys");
        mode |= UVM_TEST_DBLV_GATE_MODE_STRICT;
        printf("strict: a round with no nonce from the Sentry ends the run\n");
    }

    if (no_barrier) {
        if (!(mode & doorbells))
            die("--no-barrier goes with a doorbell mode");
        mode |= UVM_TEST_DBLV_GATE_MODE_NO_BARRIER;
        printf("no flush after the marker or the decryption\n");
    }

    memset(params, 0, sizeof(*params));
    params->mode = mode;
    params->channel = channel;
    if (channel_index >= 0)
        params->channel = UVM_TEST_DBLV_GATE_CHANNEL_PICK(channel, (NvU32)channel_index);
    params->rounds = (NvU32)rounds;
    params->park_us = park_us;
    params->timeout_ms = timeout_ms;
    params->results = (NvU64)(uintptr_t)results;
    params->crypto = (NvU64)(uintptr_t)crypto;
    params->nonces = (NvU64)(uintptr_t)nonces;
    params->nonce_count = (NvU32)nonce_count;
    params->mailbox = (NvU64)(uintptr_t)box;

    if (box && pthread_create(&link_thread, NULL, live_link_serve, &link) != 0)
        die("cannot start the network thread");

    check_ioctl(ioctl(fd, UVM_TEST_DBLV_GATE, params), "UVM_TEST_DBLV_GATE");

    if (box) {
        link.stop = true;
        pthread_join(link_thread, NULL);
#ifdef WITH_RDMA
        live_link_close_rdma(&link);
        live_shared_free(&shared);
        box = NULL;
#endif
        printf("live: the network thread served %u of %u rounds%s%s\n", link.served, link.rounds,
               link.error[0] ? "; " : "", link.error);
    }

    for (done = 0; done < params->rounds_done; done++) {
        const UVM_TEST_DBLV_GATE_ROUND *round = &results[done];

        if (out) {
            fprintf(out,
                    "%llu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",0x%x,%u,%u,%u,%u,%u\n",
                    done + 1,
                    round->submit_ns,
                    round->gate_ns,
                    round->copy_ns,
                    round->flags,
                    round->channel_id,
                    round->runlist_id,
                    round->ce_index,
                    round->channel_index,
                    round->gpfifo_put);
        }

        if (round->flags & UVM_TEST_DBLV_GATE_FLAG_OWN_NONCE)
            own_nonces++;

        if (round->flags != 0) {
            flagged++;
            continue;
        }

        submit_ns[submit_count++] = round->submit_ns;
        if (mode & UVM_TEST_DBLV_GATE_MODE_MARKER)
            gate_ns[gate_count++] = round->gate_ns;
        if (mode & any_copy)
            copy_ns[copy_count++] = round->copy_ns;
    }

    last_status = params->rmStatus;

    if (out)
        fclose(out);

    if (crypto_path) {
        FILE *records = fopen(crypto_path, "wb");

        if (!records || fwrite(crypto, sizeof(*crypto), (size_t)done, records) != (size_t)done || fclose(records) != 0)
            die("cannot write the --crypto-out file");
        printf("crypto records for %llu rounds written to %s\n", done, crypto_path);
    }

    if (nonces_path)
        printf("rounds on the Sentry's nonces: %llu; on the test's own, for want of one: %llu\n",
               done - own_nonces, own_nonces);

    printf("rounds run: %llu of %llu, flagged: %llu, park %llu us\n", done, rounds, flagged, park_us);
    if (mode & doorbells) {
        const int plain = (mode & UVM_TEST_DBLV_GATE_MODE_PLAIN_DOORBELL) != 0;

        summarize("queuing the round", submit_ns, submit_count);
        if (mode & UVM_TEST_DBLV_GATE_MODE_MARKER)
            summarize(plain ? "doorbell to marker" : "doorbell to encrypted marker", gate_ns, gate_count);
        summarize(plain ? "doorbell to copy out" : "doorbell to encrypted answer", copy_ns, copy_count);
        /* gate_ns, already summarized, serves as scratch space. */
        if (copy_count > 0)
            summarize_by_channel(results, done, gate_ns);
    }
    else {
        summarize(mode & UVM_TEST_DBLV_GATE_MODE_SECURE_COPY ? "submit to encrypted 'parked'" : "submit to parked",
                  submit_ns, submit_count);
        if (mode & UVM_TEST_DBLV_GATE_MODE_MARKER)
            summarize(mode & UVM_TEST_DBLV_GATE_MODE_SECURE_COPY ? "gate open to encrypted marker" :
                                                                   "gate open to marker",
                      gate_ns, gate_count);
        if (mode & UVM_TEST_DBLV_GATE_MODE_COPY)
            summarize("gate open to copy out", copy_ns, copy_count);
        if (mode & UVM_TEST_DBLV_GATE_MODE_SECURE_COPY)
            summarize("gate open to encrypted answer", copy_ns, copy_count);
    }

    if (last_status != 0) {
        fprintf(stderr,
                "error: the test stopped with status 0x%x. The kernel log has the name: sudo dmesg | tail\n",
                last_status);
        return 1;
    }

    return flagged == 0 ? 0 : 2;
}
