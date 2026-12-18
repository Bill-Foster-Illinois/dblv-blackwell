/*
 * A transport to DMTF's SPDM responder emulator (spdm_responder_emu), for
 * testing the Sentry with no GPU.
 *
 * The emulator listens on a TCP port. Each message is three 32-bit big-endian
 * numbers, command, transport type and size, followed by the bytes. The SPDM
 * messages inside are framed as MCTP, by libspdm's own MCTP transport.
 *
 * This is not how a GPU is reached. It stands in for the relay.
 */

#include "transport_emu.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "library/spdm_transport_mctp_lib.h"

#define EMU_TRANSPORT_MCTP      0x01
#define EMU_COMMAND_NORMAL      0x0001
#define EMU_COMMAND_SHUTDOWN    0xFFFE
#define EMU_COMMAND_TEST        0xDEAD

static int emu_socket = -1;

static bool write_all(const void *data, size_t size)
{
    const uint8_t *p = data;

    while (size > 0) {
        ssize_t sent = send(emu_socket, p, size, MSG_NOSIGNAL);

        if (sent <= 0)
            return false;
        p += sent;
        size -= (size_t)sent;
    }
    return true;
}

static bool read_all(void *data, size_t size)
{
    uint8_t *p = data;

    while (size > 0) {
        ssize_t got = recv(emu_socket, p, size, 0);

        if (got <= 0)
            return false;
        p += got;
        size -= (size_t)got;
    }
    return true;
}

static bool send_frame(uint32_t command, const void *data, size_t size)
{
    uint32_t header[3] = { htonl(command), htonl(EMU_TRANSPORT_MCTP), htonl((uint32_t)size) };

    return write_all(header, sizeof(header)) && (size == 0 || write_all(data, size));
}

static bool receive_frame(uint32_t *command, void *data, size_t *size)
{
    uint32_t header[3];
    uint32_t length;

    if (!read_all(header, sizeof(header)))
        return false;

    *command = ntohl(header[0]);
    length = ntohl(header[2]);
    if (ntohl(header[1]) != EMU_TRANSPORT_MCTP || length > *size)
        return false;

    *size = length;
    return length == 0 || read_all(data, length);
}

static libspdm_return_t emu_send(void *spdm_context, size_t size, const void *message, uint64_t timeout)
{
    (void)spdm_context;
    (void)timeout;
    return send_frame(EMU_COMMAND_NORMAL, message, size) ? LIBSPDM_STATUS_SUCCESS : LIBSPDM_STATUS_SEND_FAIL;
}

static libspdm_return_t emu_receive(void *spdm_context, size_t *size, void **message, uint64_t timeout)
{
    uint32_t command;

    (void)spdm_context;
    (void)timeout;
    if (!receive_frame(&command, *message, size) || command != EMU_COMMAND_NORMAL)
        return LIBSPDM_STATUS_RECEIVE_FAIL;
    return LIBSPDM_STATUS_SUCCESS;
}

const sentry_transport_t transport_emu = {
    emu_send,
    emu_receive,
    libspdm_transport_mctp_encode_message,
    libspdm_transport_mctp_decode_message,
    0x1200 + 64 + 64,   /* buffer */
    0x1200,             /* largest SPDM message */
    64,                 /* room before a message */
    64,                 /* room after */
};

bool transport_emu_open(const char *address, uint16_t port)
{
    struct sockaddr_in where;
    char reply[64];
    size_t reply_size = sizeof(reply);
    uint32_t command;
    int one = 1;
    int attempt;

    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    if (inet_pton(AF_INET, address, &where.sin_addr) != 1)
        return false;

    /* The emulator may still be starting. Try for five seconds. */
    for (attempt = 0; ; attempt++) {
        emu_socket = socket(AF_INET, SOCK_STREAM, 0);
        if (emu_socket < 0)
            return false;
        if (connect(emu_socket, (struct sockaddr *)&where, sizeof(where)) == 0)
            break;
        close(emu_socket);
        emu_socket = -1;
        if (attempt >= 50)
            return false;
        usleep(100 * 1000);
    }
    setsockopt(emu_socket, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    /* The emulator expects a greeting before any SPDM. */
    if (!send_frame(EMU_COMMAND_TEST, "Client Hello!", sizeof("Client Hello!")) ||
        !receive_frame(&command, reply, &reply_size) || command != EMU_COMMAND_TEST) {
        close(emu_socket);
        emu_socket = -1;
        return false;
    }

    return true;
}

void transport_emu_close(bool stop_emulator)
{
    char reply[64];
    size_t reply_size = sizeof(reply);
    uint32_t command;

    if (emu_socket < 0)
        return;

    if (stop_emulator && send_frame(EMU_COMMAND_SHUTDOWN, NULL, 0))
        receive_frame(&command, reply, &reply_size);

    close(emu_socket);
    emu_socket = -1;
}
