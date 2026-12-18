/*
 * NVIDIA's framing of SPDM messages. See nv_framing.h.
 */

#include "nv_framing.h"

#include <string.h>

#include "library/spdm_secured_message_lib.h"

#define SESSION_ID_SIZE 4   /* a secured message starts with its session id */

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

void nv_frame_read_header(const uint8_t *frame, uint32_t *type, uint32_t *size, uint32_t *version)
{
    *type = read_le32(frame);
    *size = read_le32(frame + 4);
    *version = read_le32(frame + 8);
}

void nv_frame_write_header(uint8_t *frame, uint32_t type, uint32_t size, uint32_t version)
{
    write_le32(frame, type);
    write_le32(frame + 4, size);
    write_le32(frame + 8, version);
}

/* ---- how NVIDIA shapes a secured message ---- */

/* No sequence number in the message. */
static uint8_t no_sequence_number(uint64_t sequence_number, uint8_t *buffer)
{
    (void)sequence_number;
    (void)buffer;
    return 0;
}

/* No random padding. NV_SPDM_MAX_RANDOM_MSG_BYTES is 0. */
static uint32_t no_random_bytes(void)
{
    return 0;
}

static spdm_version_number_t same_version(spdm_version_number_t secured_message_version)
{
    return secured_message_version;
}

static const libspdm_secured_message_callbacks_t secured_shape = {
    LIBSPDM_SECURED_MESSAGE_CALLBACKS_VERSION,
    no_sequence_number,
    no_random_bytes,
    same_version,
};

/* ---- the two functions libspdm calls ---- */

libspdm_return_t nv_framing_encode(void *spdm_context, const uint32_t *session_id,
                                   bool is_app_message, bool is_requester,
                                   size_t message_size, void *message,
                                   size_t *frame_size, void **frame)
{
    uint8_t *header;
    uint8_t *payload;
    size_t payload_size;
    uint32_t type;

    if (spdm_context == NULL || message == NULL || message_size == 0 ||
        frame == NULL || *frame == NULL || frame_size == NULL)
        return LIBSPDM_STATUS_INVALID_PARAMETER;

    /* An application message exists only inside a session. */
    if (is_app_message && session_id == NULL)
        return LIBSPDM_STATUS_INVALID_PARAMETER;

    if (*frame_size < NV_FRAME_HEADER_SIZE || *frame_size - NV_FRAME_HEADER_SIZE < message_size)
        return LIBSPDM_STATUS_BUFFER_TOO_SMALL;

    header = *frame;
    payload = header + NV_FRAME_HEADER_SIZE;

    if (session_id != NULL) {
        void *secured = libspdm_get_secured_message_context_via_session_id(spdm_context, *session_id);
        libspdm_return_t status;

        if (secured == NULL)
            return LIBSPDM_STATUS_SESSION_MSG_ERROR;

        payload_size = *frame_size - NV_FRAME_HEADER_SIZE;
        status = libspdm_encode_secured_message(secured, *session_id, is_requester,
                                                message_size, message,
                                                &payload_size, payload, &secured_shape);
        if (status != LIBSPDM_STATUS_SUCCESS)
            return status;

        type = is_app_message ? NV_FRAME_APPLICATION : NV_FRAME_SECURED;
    }
    else {
        /* libspdm leaves room for the header in front of the message. If it did not, move the message. */
        if ((uint8_t *)message != payload)
            memmove(payload, message, message_size);
        payload_size = message_size;
        type = NV_FRAME_PLAIN;
    }

    if (payload_size > NV_FRAME_MAX_PAYLOAD)
        return LIBSPDM_STATUS_BUFFER_TOO_SMALL;

    nv_frame_write_header(header, type, (uint32_t)payload_size, NV_FRAME_VERSION);
    *frame_size = NV_FRAME_HEADER_SIZE + payload_size;
    return LIBSPDM_STATUS_SUCCESS;
}

libspdm_return_t nv_framing_decode(void *spdm_context, uint32_t **session_id,
                                   bool *is_app_message, bool is_requester,
                                   size_t frame_size, void *frame,
                                   size_t *message_size, void **message)
{
    uint8_t *header = frame;
    uint8_t *payload;
    uint32_t type, payload_size, version;

    if (spdm_context == NULL || session_id == NULL || is_app_message == NULL ||
        frame == NULL || message_size == NULL || message == NULL || *message == NULL)
        return LIBSPDM_STATUS_INVALID_PARAMETER;

    if (frame_size < NV_FRAME_HEADER_SIZE || frame_size > NV_FRAME_MAX_SIZE)
        return LIBSPDM_STATUS_INVALID_MSG_FIELD;

    nv_frame_read_header(header, &type, &payload_size, &version);
    payload = header + NV_FRAME_HEADER_SIZE;

    if (version != NV_FRAME_VERSION)
        return LIBSPDM_STATUS_INVALID_MSG_FIELD;

    /* The header must account for every byte received, no more and no fewer. */
    if (payload_size != frame_size - NV_FRAME_HEADER_SIZE)
        return LIBSPDM_STATUS_INVALID_MSG_FIELD;

    switch (type) {
    case NV_FRAME_SECURED:
    case NV_FRAME_APPLICATION: {
        void *secured;

        if (payload_size < SESSION_ID_SIZE)
            return LIBSPDM_STATUS_INVALID_MSG_FIELD;

        /* libspdm wants a pointer to the session id. It stays in the frame, as in NVIDIA's code. */
        *session_id = (uint32_t *)(void *)payload;
        *is_app_message = (type == NV_FRAME_APPLICATION);

        secured = libspdm_get_secured_message_context_via_session_id(spdm_context, **session_id);
        if (secured == NULL)
            return LIBSPDM_STATUS_SESSION_MSG_ERROR;

        return libspdm_decode_secured_message(secured, **session_id, is_requester,
                                              payload_size, payload,
                                              message_size, message, &secured_shape);
    }

    case NV_FRAME_PLAIN:
        *session_id = NULL;
        *is_app_message = false;
        if (*message_size < payload_size)
            return LIBSPDM_STATUS_BUFFER_TOO_SMALL;
        *message = payload;
        *message_size = payload_size;
        return LIBSPDM_STATUS_SUCCESS;

    default:
        return LIBSPDM_STATUS_INVALID_MSG_FIELD;
    }
}
