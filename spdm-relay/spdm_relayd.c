/*
 * The relay program. It carries a Sentry's frames to a GPU and back.
 *
 * Usage:
 *     spdm_relayd --device [PATH]     through the patched NVIDIA driver (run as root)
 *     spdm_relayd --mock HOST:PORT    straight to a mock GPU, for tests with no GPU
 *
 *     [--listen PORT]     where the Sentry connects, on this machine only. Default 2324.
 *     [--wait SECONDS]    how long to wait for the driver's device to appear. Default 600.
 *     [--capture FILE]    also write every frame to FILE, one line of hex each
 *
 * With --device, start this program first. It waits for the device, which
 * the driver creates when it reaches the point of starting the GPU's SPDM
 * session (for example when nvidia-smi is first run). Then run the Sentry.
 *
 * The Sentry connects to 127.0.0.1. To run the Sentry on another machine,
 * carry the port over ssh:   ssh -L 2324:127.0.0.1:2324 root@gpu-machine
 *
 * Needs nothing but a C compiler. build.sh builds it.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "nv_link.h"
#include "relay_core.h"

#include "driver/nv-spdm-relay-ioctl.h"
#include "nv_key_package.h"

_Static_assert(NV_SPDM_RELAY_PACKAGE_SIZE == NV_KEY_PACKAGE_SIZE, "the driver's package size differs from the Sentry's");

/* ---- the way through the patched driver ---- */

static int device = -1;
static bool device_finished;

static bool device_exchange(const uint8_t *request, size_t request_size, uint8_t *response, size_t *response_size)
{
    static struct nv_spdm_relay_exchange exchange;

    if (device_finished || request_size > sizeof(exchange.frame))
        return false;

    memcpy(exchange.frame, request, request_size);
    exchange.request_size = (uint32_t)request_size;
    exchange.response_size = 0;

    if (ioctl(device, NV_SPDM_RELAY_EXCHANGE, &exchange) != 0) {
        printf("relay: the driver refused a frame: %s\n", strerror(errno));
        return false;
    }
    if (exchange.response_size == 0 || exchange.response_size > *response_size)
        return false;

    memcpy(response, exchange.frame, exchange.response_size);
    *response_size = exchange.response_size;
    return true;
}

static bool device_finish(uint8_t kind, const uint8_t *data, size_t size)
{
    static struct nv_spdm_relay_finish finish;
    static struct nv_spdm_relay_finish_package package;
    volatile uint8_t *wipe;
    size_t i;
    bool ok;

    if (kind == NV_LINK_KEY_PACKAGE) {
        if (data == NULL || size != sizeof(package.package))
            return false;
        memset(&package, 0, sizeof(package));
        package.size = (uint32_t)size;
        memcpy(package.package, data, size);
        ok = ioctl(device, NV_SPDM_RELAY_FINISH_PACKAGE, &package) == 0;
    }
    else {
        memset(&finish, 0, sizeof(finish));
        if (kind == NV_LINK_HOST_KEY) {
            if (data == NULL || size != sizeof(finish.key))
                return false;
            finish.have_key = 1;
            memcpy(finish.key, data, sizeof(finish.key));
        }
        ok = ioctl(device, NV_SPDM_RELAY_FINISH, &finish) == 0;
    }
    if (!ok)
        printf("relay: the driver refused the Sentry's last word: %s\n", strerror(errno));

    wipe = (volatile uint8_t *)&finish;
    for (i = 0; i < sizeof(finish); i++)
        wipe[i] = 0;
    wipe = (volatile uint8_t *)&package;
    for (i = 0; i < sizeof(package); i++)
        wipe[i] = 0;

    /* With or without a key, the driver has stopped relaying. */
    device_finished = true;
    return ok;
}

static relay_way_t device_way = { "the NVIDIA driver", 0, device_exchange, device_finish };

static bool device_open(const char *path, unsigned wait_seconds)
{
    struct nv_spdm_relay_info info;
    unsigned tenths;

    printf("relay: waiting for %s\n", path);
    fflush(stdout);

    for (tenths = 0; ; tenths++) {
        device = open(path, O_RDWR | O_CLOEXEC);
        if (device >= 0)
            break;
        if (errno != ENOENT && errno != ENOTCONN && errno != ENXIO && errno != ENODEV) {
            printf("relay: cannot open %s: %s\n", path, strerror(errno));
            return false;
        }
        if (tenths >= wait_seconds * 10) {
            printf("relay: %s did not appear in %u s. Is the patched driver loaded with RmSpdmRelay=1, "
                   "and has something asked it to start the GPU?\n", path, wait_seconds);
            return false;
        }
        usleep(100000);
    }

    if (ioctl(device, NV_SPDM_RELAY_INFO, &info) != 0 || info.max_frame == 0) {
        printf("relay: %s does not answer as the relay device: %s\n", path, strerror(errno));
        return false;
    }

    /* The link carries nothing longer than NV_LINK_MAX_RECORD. */
    device_way.max_frame = info.max_frame < NV_LINK_MAX_RECORD ? info.max_frame : NV_LINK_MAX_RECORD;
    printf("relay: the driver is waiting for a Sentry. Largest frame %u bytes.\n", info.max_frame);
    return true;
}

/* ---- the way straight to a mock GPU ---- */

static int mock = -1;

static bool mock_exchange(const uint8_t *request, size_t request_size, uint8_t *response, size_t *response_size)
{
    return nv_link_send(mock, request, request_size) && nv_link_receive(mock, response, response_size);
}

/* There is no host driver to take a key. The relay itself stands in for it. */
static bool mock_finish(uint8_t kind, const uint8_t *data, size_t size)
{
    (void)kind;
    (void)data;
    (void)size;
    return true;
}

static relay_way_t mock_way = { "a mock GPU", NV_LINK_MAX_RECORD, mock_exchange, mock_finish };

static bool mock_open(const char *host_and_port)
{
    char host[128];
    const char *colon = strrchr(host_and_port, ':');
    struct addrinfo hints, *found = NULL, *each;
    int attempt, yes = 1;

    if (colon == NULL || colon == host_and_port || (size_t)(colon - host_and_port) >= sizeof(host))
        return false;
    memcpy(host, host_and_port, (size_t)(colon - host_and_port));
    host[colon - host_and_port] = '\0';

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, colon + 1, &hints, &found) != 0)
        return false;

    /* The mock GPU may still be starting. */
    for (attempt = 0; attempt < 50 && mock < 0; attempt++) {
        for (each = found; each != NULL && mock < 0; each = each->ai_next) {
            int s = socket(each->ai_family, each->ai_socktype, each->ai_protocol);

            if (s >= 0 && connect(s, each->ai_addr, each->ai_addrlen) == 0)
                mock = s;
            else if (s >= 0)
                close(s);
        }
        if (mock < 0)
            usleep(100000);
    }
    freeaddrinfo(found);

    if (mock >= 0)
        setsockopt(mock, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    return mock >= 0;
}

/* ---- */

static int usage(void)
{
    fprintf(stderr, "usage: spdm_relayd (--device [PATH] | --mock HOST:PORT)\n"
                    "                   [--listen PORT] [--wait SECONDS] [--capture FILE]\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *device_path = NULL;
    const char *mock_address = NULL;
    const char *capture_path = NULL;
    const relay_way_t *way;
    unsigned wait_seconds = 600;
    uint16_t port = RELAY_DEFAULT_PORT;
    FILE *capture = NULL;
    int i, result;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0) {
            device_path = "/dev/" NV_SPDM_RELAY_DEVICE_NAME;
            if (i + 1 < argc && argv[i + 1][0] == '/')
                device_path = argv[++i];
        }
        else if (strcmp(argv[i], "--mock") == 0 && i + 1 < argc)
            mock_address = argv[++i];
        else if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc)
            wait_seconds = (unsigned)atoi(argv[++i]);
        else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc)
            capture_path = argv[++i];
        else
            return usage();
    }

    if ((device_path == NULL) == (mock_address == NULL))
        return usage();

    if (device_path != NULL) {
        if (!device_open(device_path, wait_seconds))
            return 1;
        way = &device_way;
    }
    else {
        if (!mock_open(mock_address)) {
            printf("relay: cannot reach a mock GPU at %s\n", mock_address);
            return 1;
        }
        way = &mock_way;
    }

    if (capture_path != NULL) {
        capture = fopen(capture_path, "w");
        if (capture == NULL) {
            printf("relay: cannot write %s\n", capture_path);
            return 1;
        }
    }

    /* The patched driver cannot go on without the Sentry's last word. A mock GPU can. */
    result = relay_serve(port, way, capture, device_path != NULL);

    if (device_path != NULL && !device_finished) {
        /* The Sentry left without a last word. Tell the driver, so it does not wait out its timeout. */
        printf("relay: telling the driver that no key is coming\n");
        device_finish(NV_LINK_NO_KEY, NULL, 0);
    }

    if (capture != NULL)
        fclose(capture);
    if (device >= 0)
        close(device);
    if (mock >= 0)
        close(mock);
    return result;
}
