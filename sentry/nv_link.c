/* The link between the Sentry and the relay. See nv_link.h. */

#include "nv_link.h"

#include <sys/socket.h>
#include <sys/types.h>

static bool write_all(int socket, const void *data, size_t size)
{
    const uint8_t *p = data;

    while (size > 0) {
        ssize_t sent = send(socket, p, size, MSG_NOSIGNAL);

        if (sent <= 0)
            return false;
        p += sent;
        size -= (size_t)sent;
    }
    return true;
}

static bool read_all(int socket, void *data, size_t size)
{
    uint8_t *p = data;

    while (size > 0) {
        ssize_t got = recv(socket, p, size, 0);

        if (got <= 0)
            return false;
        p += got;
        size -= (size_t)got;
    }
    return true;
}

bool nv_link_send_record(int socket, uint8_t kind, const void *data, size_t size)
{
    uint8_t word[4] = { (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)(size >> 16), kind };

    if (size > NV_LINK_MAX_RECORD)
        return false;
    return write_all(socket, word, sizeof(word)) && (size == 0 || write_all(socket, data, size));
}

bool nv_link_receive_record(int socket, uint8_t *kind, void *data, size_t *size)
{
    uint8_t word[4];
    size_t announced;

    if (!read_all(socket, word, sizeof(word)))
        return false;

    announced = (size_t)word[0] | ((size_t)word[1] << 8) | ((size_t)word[2] << 16);

    /* Nothing longer than the shared buffer can have come from a GPU. */
    if (announced > NV_LINK_MAX_RECORD || announced > *size)
        return false;

    *kind = word[3];
    *size = announced;
    return announced == 0 || read_all(socket, data, announced);
}

bool nv_link_send(int socket, const void *frame, size_t size)
{
    return size != 0 && nv_link_send_record(socket, NV_LINK_FRAME, frame, size);
}

bool nv_link_receive(int socket, void *frame, size_t *size)
{
    uint8_t kind;

    return nv_link_receive_record(socket, &kind, frame, size) && kind == NV_LINK_FRAME && *size != 0;
}
