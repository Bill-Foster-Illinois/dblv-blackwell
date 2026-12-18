/*
 * Runs the relay's driver code in an ordinary program.
 *
 * No kernel here can load the patched driver, and there is no GPU. So this
 * program builds the two driver files of the relay, unchanged, against
 * stand-ins for Linux (kernel_stubs.h) and for the rest of NVIDIA's driver
 * (rm_stubs.h). One thread plays the driver starting a GPU: it calls
 * spdmRelaySession and then takes the key, as the patched driver would. The
 * relay program's calls on the device go straight to the driver file's
 * functions.
 *
 * Usage:
 *     relay_harness --unit
 *         Calls the device directly, with a made-up GPU that answers anything.
 *         Checks what is refused and what state the driver is left in.
 *
 *     relay_harness --mock HOST:PORT [--listen PORT] [--timeout-sec N] [--capture FILE]
 *         The whole chain. The real relay program (spdm_relayd.c) is built in
 *         and serves one Sentry. The driver thread passes frames to a mock GPU.
 *         With --capture, the driver runs as with RmSpdmCapture=1, and the
 *         relay program also writes its own capture to FILE, to compare.
 *
 * What this cannot show: that the code builds and behaves inside a kernel,
 * or anything about a real GPU.
 */

#include <fcntl.h>
#include <stdarg.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>

#include "kernel_stubs.h"
#include "rm_stubs.h"

#include "spdm/rmspdmtransport.h"

#include "../driver/nv-spdm-relay-ioctl.h"
#include "../driver/nv-spdm-relay.h"
#include "../driver/spdm_relay.h"

#include "nv_keys.h"
#include "nv_link.h"

int relayd_main(int argc, char **argv);     /* spdm_relayd.c, built with redirect.h */

/* ---- stand-ins for Linux ---- */

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static const struct file_operations *device_fops;      /* set while the device exists */
static const struct file_operations *kept_fops;        /* as an open file keeps them */
static bool is_root = true;

int misc_register(struct miscdevice *device)
{
    pthread_mutex_lock(&registry_lock);
    device_fops = device->fops;
    kept_fops = device->fops;
    pthread_mutex_unlock(&registry_lock);
    return 0;
}

void misc_deregister(struct miscdevice *device)
{
    (void)device;
    pthread_mutex_lock(&registry_lock);
    device_fops = NULL;
    pthread_mutex_unlock(&registry_lock);
}

long long noop_llseek(struct file *file, long long offset, int whence)
{
    (void)file;
    (void)whence;
    return offset;
}

bool capable(int capability)
{
    (void)capability;
    return is_root;
}

static bool device_exists(void)
{
    bool exists;

    pthread_mutex_lock(&registry_lock);
    exists = device_fops != NULL;
    pthread_mutex_unlock(&registry_lock);
    return exists;
}

/* The relay program's open and ioctl, by way of redirect.h. */
int harness_open(const char *path, int flags)
{
    int result;

    (void)path;
    (void)flags;
    if (!device_exists()) {
        errno = ENOENT;
        return -1;
    }
    result = kept_fops->open(NULL, NULL);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return open("/dev/null", O_RDWR);
}

int harness_ioctl(int descriptor, unsigned long command, void *argument)
{
    long result = kept_fops->unlocked_ioctl(NULL, (unsigned int)command, (unsigned long)argument);

    (void)descriptor;
    if (result < 0) {
        errno = (int)-result;
        return -1;
    }
    return 0;
}

/* ---- stand-ins for the rest of the driver ---- */

static unsigned capture_lines;
static char last_capture_line[512];

void harness_log(const char *format, ...)
{
    char line[512];
    va_list args;

    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    printf("driver: %s", line);
    fflush(stdout);
    if (strncmp(line, "SPDM capture: ", 14) == 0) {
        capture_lines++;
        snprintf(last_capture_line, sizeof(last_capture_line), "%s", line);
    }
}

static NvU32 registry_timeout_sec;      /* 0: the key is not set */
static NvU32 registry_capture;
static NvU32 registry_delay_ms;
static NvU32 last_delay_ms;             /* what osDelay was last asked for */
static int mock_gpu = -1;               /* a link to a mock GPU, or -1 for the made-up GPU */
static unsigned made_up_calls;
static bool made_up_fails;

NV_STATUS osReadRegistryDword(OBJGPU *pGpu, const char *name, NvU32 *pData)
{
    (void)pGpu;
    if (strcmp(name, "RmSpdmRelay") == 0) {
        *pData = 1;
        return NV_OK;
    }
    if (strcmp(name, "RmSpdmRelayTimeoutSec") == 0 && registry_timeout_sec != 0) {
        *pData = registry_timeout_sec;
        return NV_OK;
    }
    if (strcmp(name, "RmSpdmCapture") == 0 && registry_capture != 0) {
        *pData = registry_capture;
        return NV_OK;
    }
    if (strcmp(name, "RmSpdmDelayMs") == 0 && registry_delay_ms != 0) {
        *pData = registry_delay_ms;
        return NV_OK;
    }
    return NV_ERR_OBJECT_NOT_FOUND;
}

/* Records what it was asked for, and waits a twentieth of it, up to a second. */
NV_STATUS osDelay(NvU32 milliseconds)
{
    last_delay_ms = milliseconds;
    usleep((milliseconds / 20 > 1000 ? 1000 : milliseconds / 20) * 1000);
    return NV_OK;
}

/*
 * As spdmMessageProcess_GH100: one frame to the GPU, and its answer. Like it,
 * once patched, it captures the frame as it starts and the answer as it ends.
 */
NV_STATUS spdmMessageProcess_HAL(OBJGPU *pGpu, Spdm *pSpdm, NvU8 *pRequest, NvU32 requestSize,
                                 NvU8 *pResponse, NvU32 *pResponseSize)
{
    (void)pSpdm;

    if (mock_gpu >= 0) {
        size_t size = *pResponseSize;

        spdmRelayCaptureRequest(pGpu, pRequest, requestSize);
        if (!nv_link_send(mock_gpu, pRequest, requestSize) || !nv_link_receive(mock_gpu, pResponse, &size))
            return NV_ERR_TIMEOUT;
        *pResponseSize = (NvU32)size;
        spdmRelayCaptureResponse(pGpu, pResponse, *pResponseSize);
        return NV_OK;
    }

    /* The made-up GPU: the same header back, and eight bytes. */
    made_up_calls++;
    if (made_up_fails)
        return NV_ERR_TIMEOUT;
    {
        NV_SPDM_DESC_HEADER header;

        memcpy(&header, pRequest, sizeof(header));
        header.msgSizeByte = 8;
        if (*pResponseSize < sizeof(header) + 8)
            return NV_ERR_BUFFER_TOO_SMALL;
        memcpy(pResponse, &header, sizeof(header));
        memcpy(pResponse + sizeof(header), "ANSWERED", 8);
        *pResponseSize = sizeof(header) + 8;
    }
    return NV_OK;
}

/* ---- the driver starting a GPU ---- */

static OBJGPU gpu, other_gpu;
static Spdm spdm;
static NV_STATUS driver_status;
static pthread_t driver;

static void *driver_thread(void *unused)
{
    (void)unused;
    memset(&spdm, 0, sizeof(spdm));
    spdm.payloadBufferSize = 0x1200;        /* NV_SPDM_SYSMEM_SURFACE_SIZE_DEFAULT */
    spdm.bUsePolling = NV_TRUE;
    driver_status = spdmRelayEnabled(&gpu) ? spdmRelaySession(&gpu, &spdm) : NV_ERR_NOT_SUPPORTED;
    return NULL;
}

static bool start_driver(bool wait_for_device)
{
    int tries;

    if (pthread_create(&driver, NULL, driver_thread, NULL) != 0)
        return false;
    for (tries = 0; wait_for_device && tries < 5000 && !device_exists(); tries++)
        usleep(1000);
    return !wait_for_device || device_exists();
}

static void print_check_value(const char *text, const uint8_t key[32])
{
    uint8_t digest[32];

    nv_sha256(key, 32, digest);
    printf("%s %02x%02x%02x%02x%02x%02x%02x%02x\n", text,
           digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7]);
}

/* ---- the whole chain ---- */

static bool connect_mock(const char *host_and_port)
{
    char host[128];
    const char *colon = strrchr(host_and_port, ':');
    struct addrinfo hints, *found = NULL;
    int attempt, yes = 1;

    if (colon == NULL || (size_t)(colon - host_and_port) >= sizeof(host))
        return false;
    memcpy(host, host_and_port, (size_t)(colon - host_and_port));
    host[colon - host_and_port] = '\0';

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, colon + 1, &hints, &found) != 0)
        return false;

    for (attempt = 0; attempt < 50 && mock_gpu < 0; attempt++) {
        int s = socket(found->ai_family, found->ai_socktype, found->ai_protocol);

        if (s >= 0 && connect(s, found->ai_addr, found->ai_addrlen) == 0)
            mock_gpu = s;
        else {
            if (s >= 0)
                close(s);
            usleep(100000);
        }
    }
    freeaddrinfo(found);
    if (mock_gpu >= 0)
        setsockopt(mock_gpu, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    return mock_gpu >= 0;
}

static int whole_chain(const char *mock_address, const char *listen_port, const char *capture)
{
    char *relayd_arguments[] = { "spdm_relayd", "--device", "/harness", "--listen", (char *)listen_port,
                                 "--wait", "10", NULL, NULL, NULL };
    int relayd_argc = 7;
    uint8_t key[32];
    int relayd_result;

    if (!connect_mock(mock_address)) {
        printf("harness: cannot reach a mock GPU at %s\n", mock_address);
        return 2;
    }
    if (capture != NULL) {
        registry_capture = 1;
        relayd_arguments[relayd_argc++] = "--capture";
        relayd_arguments[relayd_argc++] = (char *)capture;
    }
    if (!start_driver(false))
        return 2;

    relayd_result = relayd_main(relayd_argc, relayd_arguments);
    pthread_join(driver, NULL);
    close(mock_gpu);

    printf("harness: the relay program returned %d\n", relayd_result);
    printf("harness: the driver's relay returned status 0x%x\n", driver_status);

    if (driver_status == NV_OK) {
        printf("harness: the driver holds session id 0x%08x, session established %u, polling %u\n",
               spdm.sessionId, spdm.bSessionEstablished, spdm.bUsePolling);
    }

    if (spdmRelayTakeExportMasterKey(&gpu, &spdm, sizeof(key), key) == NV_OK) {
        print_check_value("harness: the driver took the key, check value", key);
        if (spdmRelayTakeExportMasterKey(&gpu, &spdm, sizeof(key), key) != NV_OK)
            printf("harness: a second take was refused\n");
    }
    else {
        printf("harness: the driver has no key\n");
    }

    /* With a key package: what the keystore's hooks would get, as the driver asks. */
    if (spdmRelayHasKeyPackage()) {
        static const uint8_t filler[] = NV_KEY_PACKAGE_WITHHELD_FILLER;
        uint8_t seed[32] = { 0 }, h2d[32], d2h[32];
        NV_STATUS status = NV_ERR_GENERIC;
        unsigned n;
        bool zeros = true;

        for (n = 0; n < sizeof(key); n++)
            zeros = zeros && key[n] == 0;
        printf("harness: the driver holds a key package; the key it took is %s\n",
               zeros ? "all zeros, as it should be" : "NOT all zeros");
        if (spdmRelayLabelKey("cpu_gsp_locked_rpc", key, sizeof(key), &status) && status == NV_OK)
            print_check_value("harness: from the package, the key cpu_gsp_locked_rpc, check value", key);
        if (spdmRelayLabelKey("Lce02_h2d_kernel", key, sizeof(key), &status) && status != NV_OK)
            printf("harness: the package has no key Lce02_h2d_kernel, and the driver says so\n");
        for (n = 0; spdmRelayChannelKeys(seed, sizeof(seed), h2d, d2h, sizeof(h2d), 100 + n, 13); n++) {
            if (memcmp(h2d, filler, sizeof(h2d)) == 0) {
                print_check_value("harness: the driver's host-to-GPU key for the withheld channel, check value", h2d);
                printf("harness: copy-engine channel %u got the filler in place of its host-to-GPU key\n", n);
            }
        }
        printf("harness: the package keyed %u copy-engine channels; later ones come from the seed\n", n);
    }

    return relayd_result;
}

/* ---- the device, called directly ---- */

static int failures;

static void check(bool condition, const char *what)
{
    printf("    %s  %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition)
        failures++;
}

static long device_call(unsigned int command, void *argument)
{
    return kept_fops->unlocked_ioctl(NULL, command, (unsigned long)argument);
}

static struct nv_spdm_relay_exchange exchange;

/* Hand in a frame with this header and so many bytes in all. */
static long send_frame(uint32_t type, uint32_t size_field, uint32_t version, uint32_t total, uint32_t session_id)
{
    NV_SPDM_DESC_HEADER header = { type, size_field, version };

    memset(&exchange, 0x5a, sizeof(exchange));
    memcpy(exchange.frame, &header, sizeof(header));
    memcpy(exchange.frame + sizeof(header), &session_id, sizeof(session_id));
    exchange.request_size = total;
    exchange.response_size = 0;
    return device_call(NV_SPDM_RELAY_EXCHANGE, &exchange);
}

static long good_frame(uint32_t type, uint32_t total, uint32_t session_id)
{
    return send_frame(type, total - 12, 0x10, total, session_id);
}

static long finish(bool with_key, uint8_t fill)
{
    struct nv_spdm_relay_finish last;

    memset(&last, 0, sizeof(last));
    last.have_key = with_key;
    memset(last.key, fill, sizeof(last.key));
    return device_call(NV_SPDM_RELAY_FINISH, &last);
}

static long finish_package(const uint8_t *package, uint32_t size)
{
    static struct nv_spdm_relay_finish_package last;

    memset(&last, 0, sizeof(last));
    last.size = size;
    memcpy(last.package, package, sizeof(last.package));
    return device_call(NV_SPDM_RELAY_FINISH_PACKAGE, &last);
}

static void begin(const char *name)
{
    static int number;

    printf("%d. %s\n", ++number, name);
    made_up_calls = 0;
    made_up_fails = false;
    registry_timeout_sec = 0;
    registry_capture = 0;
    registry_delay_ms = 0;
    last_delay_ms = 0;
}

static int unit(void)
{
    struct nv_spdm_relay_info info;
    uint8_t key[32], expected[32];
    time_t before;

    begin("what the device refuses, with the relay left running");
    check(start_driver(true), "the driver creates the device and waits");
    is_root = false;
    check(kept_fops->open(NULL, NULL) == -EPERM, "a program that is not root cannot open it");
    is_root = true;
    check(kept_fops->open(NULL, NULL) == 0, "root can");
    check(kept_fops->open(NULL, NULL) == -EBUSY, "a second program cannot");
    memset(&info, 0, sizeof(info));
    check(device_call(NV_SPDM_RELAY_INFO, &info) == 0 && info.max_frame == 0x1200,
          "it reports the GPU's buffer size, 0x1200");
    check(device_call(0x1234, &info) == -ENOTTY, "an unknown call is refused");
    check(send_frame(0, 20, 0x11, 32, 0) == -EIO, "a frame with the wrong header version is refused");
    check(send_frame(0, 21, 0x10, 32, 0) == -EIO, "a frame whose size field is one too large is refused");
    check(send_frame(0, 19, 0x10, 32, 0) == -EIO, "a frame whose size field is one too small is refused");
    check(send_frame(3, 20, 0x10, 32, 0) == -EIO, "a frame of an unknown type is refused");
    check(send_frame(0, 0, 0x10, 12, 0) == -EIO, "a header with nothing after it is refused");
    check(send_frame(0, 0, 0x10, 0, 0) == -EMSGSIZE, "an empty frame is refused");
    check(send_frame(0, 0x1201 - 12, 0x10, 0x1201, 0) == -EMSGSIZE, "a frame one byte longer than the GPU's buffer is refused");
    check(send_frame(0, 0x2001 - 12, 0x10, 0x2001, 0) == -EMSGSIZE, "a frame longer than any GPU's buffer is refused");
    check(made_up_calls == 0, "none of those reached the GPU");
    check(good_frame(0, 32, 0) == 0 && exchange.response_size == 20 && memcmp(exchange.frame + 12, "ANSWERED", 8) == 0,
          "a good frame then goes to the GPU, and its answer comes back");
    check(good_frame(0, 0x1200, 0) == 0, "so does the longest frame the GPU's buffer holds");
    check(made_up_calls == 2, "the GPU saw exactly those two");
    check(finish(false, 0) == 0, "the relay program says no key is coming");
    pthread_join(driver, NULL);
    check(driver_status == NV_ERR_INSUFFICIENT_PERMISSIONS, "the driver gives up on the GPU");
    check(spdm.sessionId == INVALID_SESSION_ID && !spdm.bSessionEstablished, "and records no session");
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_ERR_NOT_READY, "and has no key to take");
    check(!device_exists(), "the device is gone");
    check(good_frame(0, 32, 0) == -ENOTCONN && finish(true, 1) == -ENOTCONN, "a program that still has it open gets nothing more");
    kept_fops->release(NULL, NULL);
    check(kept_fops->open(NULL, NULL) == -ENOTCONN, "and cannot open it again");

    begin("a key with no session behind it");
    check(start_driver(true) && kept_fops->open(NULL, NULL) == 0, "the driver waits again, and the device opens again");
    check(good_frame(0, 32, 0) == 0, "a plain frame passes");
    check(finish(true, 0x77) == -EIO, "a key is refused when no session message has passed");
    pthread_join(driver, NULL);
    check(driver_status == NV_ERR_INVALID_STATE, "the driver gives up on the GPU");
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_ERR_NOT_READY, "and has no key to take");
    kept_fops->release(NULL, NULL);

    begin("a session, and then a key");
    check(start_driver(true) && kept_fops->open(NULL, NULL) == 0, "the driver waits");
    check(good_frame(0, 64, 0) == 0, "a plain frame passes");
    check(good_frame(1, 64, 0xa1b2c3d4) == 0, "a secured frame passes");
    check(good_frame(2, 64, 0xa1b2c3d4) == 0, "an application frame passes");
    check(finish(true, 0x77) == 0, "the key is taken");
    pthread_join(driver, NULL);
    check(driver_status == NV_OK, "the driver goes on");
    check(spdm.sessionId == 0xa1b2c3d4, "it kept the session's id");
    check(spdm.bSessionEstablished && !spdm.bUsePolling, "it is in the state the stock driver is in after its own session");
    check(!device_exists() && good_frame(1, 64, 0xa1b2c3d4) == -ENOTCONN, "the device is gone, and no more frames pass");
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 16, key) == NV_ERR_NOT_READY, "a key of another size cannot be taken");
    check(spdmRelayTakeExportMasterKey(&other_gpu, &spdm, 32, key) == NV_ERR_NOT_READY, "another GPU cannot take it");
    memset(expected, 0x77, sizeof(expected));
    memset(key, 0, sizeof(key));
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_OK && memcmp(key, expected, 32) == 0,
          "the driver takes the key, and it is the one handed in");
    check(spdm.bExportSecretCleared, "the driver marks it taken");
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_ERR_NOT_READY, "it cannot be taken twice");
    kept_fops->release(NULL, NULL);

    begin("a session, and then a key package");
    {
        static uint8_t package[NV_KEY_PACKAGE_SIZE], broken[NV_KEY_PACKAGE_SIZE];
        static const uint8_t filler[] = NV_KEY_PACKAGE_WITHHELD_FILLER;
        uint8_t master[32], withheld[32], seed[32] = { 0 }, h2d[32], d2h[32], label_key[32];
        NV_STATUS status = NV_ERR_GENERIC;
        nv_channel_seed_t chain;
        unsigned n;
        bool right = true;

        memset(master, 0x5a, sizeof(master));
        check(nv_key_package_make(master, 3, package, withheld), "the Sentry makes a package withholding channel 3");
        check(start_driver(true) && kept_fops->open(NULL, NULL) == 0, "the driver waits");
        check(good_frame(0, 64, 0) == 0, "a plain frame passes");
        memcpy(broken, package, sizeof(broken));
        broken[0] ^= 1;
        check(finish_package(package, sizeof(package) - 1) == -EINVAL, "a package of the wrong size is refused at the device");
        check(good_frame(1, 64, 0xa1b2c3d4) == 0, "a secured frame passes");
        check(finish_package(broken, sizeof(broken)) == -EIO, "a package with a wrong magic is refused by the driver");
        pthread_join(driver, NULL);
        check(driver_status == NV_ERR_INVALID_DATA && !spdmRelayHasKeyPackage(), "the driver gives up, and holds no package");
        kept_fops->release(NULL, NULL);

        check(start_driver(true) && kept_fops->open(NULL, NULL) == 0, "the driver waits again");
        check(good_frame(1, 64, 0xa1b2c3d4) == 0, "a secured frame passes");
        check(finish_package(package, sizeof(package)) == 0, "the package is taken");
        pthread_join(driver, NULL);
        check(driver_status == NV_OK && spdm.bSessionEstablished, "the driver goes on, with the session");
        check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_OK, "it takes a key, as it always does");
        memset(expected, 0, sizeof(expected));
        check(memcmp(key, expected, 32) == 0, "and the key is all zeros: there is no export master key");
        check(spdmRelayHasKeyPackage(), "the package stays, for keys derived later");
        check(spdmRelayLabelKey("cpu_sec2_hmac_kernel", label_key, 32, &status) && status == NV_OK &&
              nv_derive_key(master, "cpu_sec2_hmac_kernel", expected) && memcmp(label_key, expected, 32) == 0,
              "a SEC2 key comes from the package, and is the Sentry's");
        check(spdmRelayLabelKey("Lce02_h2d_kernel", label_key, 32, &status) && status == NV_ERR_OBJECT_NOT_FOUND,
              "a key the package lacks is an error, not a key");
        check(nv_channel_seed_init(&chain, master), "the Sentry's chain");
        for (n = 0; n < 4; n++) {
            right = right && spdmRelayChannelKeys(seed, 32, h2d, d2h, 32, n, 13) && nv_channel_keys_next(&chain, key, expected) &&
                    memcmp(d2h, expected, 32) == 0 &&
                    memcmp(h2d, n == 3 ? filler : key, 32) == 0;
        }
        check(right, "channels 0 to 3: the Sentry's keys, but the filler for channel 3's host-to-GPU key");
        check(memcmp(seed, chain.seed, 32) == 0, "after channel 3 the driver holds the seed for channel 4");
        check(!spdmRelayChannelKeys(seed, 32, h2d, d2h, 32, 4, 13), "channel 4 is left to the driver's own derivation");
        kept_fops->release(NULL, NULL);

        check(start_driver(true) && kept_fops->open(NULL, NULL) == 0 && !spdmRelayHasKeyPackage(),
              "a new session starts with no package");
        check(finish(false, 0) == 0, "no key this time");
        pthread_join(driver, NULL);
        kept_fops->release(NULL, NULL);
    }

    begin("a GPU that does not answer");
    check(start_driver(true) && kept_fops->open(NULL, NULL) == 0, "the driver waits");
    check(good_frame(1, 64, 0xa1b2c3d4) == 0, "a secured frame passes");
    made_up_fails = true;
    check(good_frame(1, 64, 0xa1b2c3d4) == -EIO, "the next gets no answer, and the relay program is told");
    pthread_join(driver, NULL);
    check(driver_status == NV_ERR_TIMEOUT, "the driver gives up on the GPU");
    check(finish(true, 0x77) == -ENOTCONN, "a key offered afterwards is not taken");
    check(spdmRelayTakeExportMasterKey(&gpu, &spdm, 32, key) == NV_ERR_NOT_READY, "and the driver has none");
    kept_fops->release(NULL, NULL);

    begin("no Sentry comes");
    registry_timeout_sec = 1;
    before = time(NULL);
    check(start_driver(true), "the driver waits, with RmSpdmRelayTimeoutSec=1");
    pthread_join(driver, NULL);
    check(driver_status == NV_ERR_TIMEOUT && time(NULL) - before <= 3, "it gives up after about a second");
    check(!device_exists(), "the device is gone");

    begin("the delay before the driver's own session");
    spdmRelayDelay(&gpu);
    check(last_delay_ms == 0, "without RmSpdmDelayMs there is no delay");
    registry_delay_ms = 2500;
    spdmRelayDelay(&gpu);
    check(last_delay_ms == 2500, "with RmSpdmDelayMs=2500 the driver waits 2500 ms");
    registry_delay_ms = 4000000000u;
    spdmRelayDelay(&gpu);
    check(last_delay_ms == 600000, "a delay longer than ten minutes is cut to ten minutes");

    begin("the capture");
    {
        uint8_t request[70], answer[32];
        unsigned i;

        for (i = 0; i < sizeof(request); i++)
            request[i] = (uint8_t)i;
        memset(answer, 0xab, sizeof(answer));
        uint8_t shared[128];

        capture_lines = 0;
        spdmRelayCaptureRequest(&gpu, request, sizeof(request));
        spdmRelayCaptureResponse(&gpu, answer, sizeof(answer));
        check(capture_lines == 0, "without RmSpdmCapture nothing is written");
        registry_capture = 1;

        /* As the stock driver does: one buffer, the answer written over the frame. */
        memcpy(shared, request, sizeof(request));
        spdmRelayCaptureRequest(&gpu, shared, sizeof(request));
        check(capture_lines == 3, "with RmSpdmCapture=1 a 70-byte frame takes three lines, written as it goes in");
        check(strcmp(last_capture_line, "SPDM capture: 1 > 70 64 404142434445\n") == 0,
              "the frame's last line holds its number, direction, size, offset and its own bytes");
        memset(shared, 0xab, sizeof(answer));
        spdmRelayCaptureResponse(&gpu, shared, sizeof(answer));
        check(capture_lines == 4, "the 32-byte answer, written over the frame in the same buffer, takes one line");
        check(strcmp(last_capture_line,
                     "SPDM capture: 1 < 32 0 abababababababababababababababababababababababababababababababab\n") == 0,
              "the answer's line holds the same frame number and the answer's bytes");
        spdmRelayCaptureRequest(&gpu, NULL, 0);
        check(capture_lines == 4, "a frame with no request is not written");
    }

    printf(failures == 0 ? "\nall checks passed\n" : "\n%d checks FAILED\n", failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *mock_address = NULL;
    const char *capture = NULL;
    const char *listen_port = "2324";
    bool run_unit = false;
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--unit") == 0)
            run_unit = true;
        else if (strcmp(argv[i], "--mock") == 0 && i + 1 < argc)
            mock_address = argv[++i];
        else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc)
            listen_port = argv[++i];
        else if (strcmp(argv[i], "--timeout-sec") == 0 && i + 1 < argc)
            registry_timeout_sec = (NvU32)atoi(argv[++i]);
        else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc)
            capture = argv[++i];
        else {
            fprintf(stderr, "usage: relay_harness --unit | --mock HOST:PORT [--listen PORT] [--timeout-sec N] [--capture FILE]\n");
            return 2;
        }
    }

    if (run_unit == (mock_address != NULL)) {
        fprintf(stderr, "usage: relay_harness --unit | --mock HOST:PORT [--listen PORT] [--timeout-sec N] [--capture FILE]\n");
        return 2;
    }

    return run_unit ? unit() : whole_chain(mock_address, listen_port, capture);
}
