/*
 * The Sentry's transport for NVIDIA's framing.
 *
 * The Sentry frames each message as NVIDIA's driver would (nv_framing.c) and
 * sends the frame down a link. At the other end a relay in the host's driver
 * would copy the frame into the buffer the driver shares with the GPU, signal
 * the GPU, and send back the frame the GPU leaves there. In the driver that
 * exchange is one function, spdmMessageProcess_GH100. The relay needs no key
 * and learns none.
 *
 * The link is TCP (nv_link.c). At its other end is the relay program
 * (experiments/spdm-relay), or in the tests the mock GPU itself.
 *
 * The sizes are the driver's: a buffer of 0x1200 bytes, of which the header
 * takes 12 (spdmDeviceInit_GH100). libspdm reports them to the GPU in SPDM
 * 1.2, so the Sentry must report the same.
 */

#include "transport_nv.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "nv_framing.h"
#include "nv_link.h"

#define ANSWER_TIMEOUT_SECONDS 10

/* The largest frame is the largest record the link carries. */
_Static_assert(NV_LINK_MAX_RECORD == NV_FRAME_MAX_SIZE, "the link and the framing disagree on the largest frame");

static int relay_socket = -1;

static libspdm_return_t nv_send(void *spdm_context, size_t size, const void *message, uint64_t timeout)
{
    (void)spdm_context;
    (void)timeout;
    return nv_link_send(relay_socket, message, size) ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_SEND_FAIL;
}

static libspdm_return_t nv_receive(void *spdm_context, size_t *size, void **message, uint64_t timeout)
{
    (void)spdm_context;
    (void)timeout;
    return nv_link_receive(relay_socket, *message, size) ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_RECEIVE_FAIL;
}

const sentry_transport_t transport_nv = {
    nv_send,
    nv_receive,
    nv_framing_encode,
    nv_framing_decode,
    NV_FRAME_MAX_SIZE,      /* buffer */
    NV_FRAME_MAX_PAYLOAD,   /* largest SPDM message */
    NV_FRAME_HEADER_SIZE,   /* room before a message */
    0,                      /* room after */
};

bool transport_nv_open(const char *address, uint16_t port)
{
    struct sockaddr_in where;
    struct timeval patience = { ANSWER_TIMEOUT_SECONDS, 0 };
    int one = 1;
    int attempt;

    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    if (inet_pton(AF_INET, address, &where.sin_addr) != 1)
        return false;

    /* The other end may still be starting. Try for five seconds. */
    for (attempt = 0; ; attempt++) {
        relay_socket = socket(AF_INET, SOCK_STREAM, 0);
        if (relay_socket < 0)
            return false;
        if (connect(relay_socket, (struct sockaddr *)&where, sizeof(where)) == 0)
            break;
        close(relay_socket);
        relay_socket = -1;
        if (attempt >= 50)
            return false;
        usleep(100 * 1000);
    }
    setsockopt(relay_socket, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    /* A GPU that stops answering must not hang the Sentry. */
    setsockopt(relay_socket, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));

    return true;
}

/* Send the Sentry's last word and wait for the relay to say the host's driver took it. */
static bool last_word(uint8_t kind, const void *data, size_t size)
{
    uint8_t answer[16];
    size_t answer_size = sizeof(answer);
    uint8_t answer_kind = 0;

    if (relay_socket < 0 || !nv_link_send_record(relay_socket, kind, data, size))
        return false;
    if (!nv_link_receive_record(relay_socket, &answer_kind, answer, &answer_size))
        return false;
    return answer_kind == NV_LINK_RESULT && answer_size == 1 && answer[0] == 0;
}

bool transport_nv_give_host_key(const uint8_t key[NV_KEY_SIZE])
{
    return last_word(NV_LINK_HOST_KEY, key, NV_KEY_SIZE);
}

bool transport_nv_give_no_key(void)
{
    return last_word(NV_LINK_NO_KEY, NULL, 0);
}

bool transport_nv_give_key_package(const uint8_t package[NV_KEY_PACKAGE_SIZE])
{
    return last_word(NV_LINK_KEY_PACKAGE, package, NV_KEY_PACKAGE_SIZE);
}

void transport_nv_close(void)
{
    if (relay_socket >= 0) {
        close(relay_socket);
        relay_socket = -1;
    }
}
