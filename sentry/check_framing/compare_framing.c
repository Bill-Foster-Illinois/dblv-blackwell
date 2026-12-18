/*
 * Checks nv_framing.c against NVIDIA's own framing functions, on the messages
 * of a real session.
 *
 * Every message the Sentry sends is framed twice: by nv_framing_encode and by
 * NVIDIA's _spdmEncodeMessageGsp. The two frames must be the same bytes.
 * Every frame the Sentry receives is unwrapped twice, and the two results
 * must be the same.
 *
 * A secured message is encrypted under a counter that moves on with each
 * message. To frame the same message twice, the session's state is put back
 * as it was between the two. With no random padding, the same state and the
 * same message give the same bytes.
 *
 * What goes down the link is always NVIDIA's result. So a session in this
 * mode also shows that the mock GPU accepts what NVIDIA's code produces, and
 * that NVIDIA's code accepts what the mock GPU sends.
 */

#include "compare_framing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "library/spdm_secured_message_lib.h"

#include "nv_framing.h"
#include "transport_nv.h"

unsigned compare_framing_sent;
unsigned compare_framing_received;
unsigned compare_framing_differences;

static uint8_t *saved_state;         /* a copy of libspdm's state for one session */
static uint8_t saved_bytes[NV_FRAME_MAX_SIZE];
static uint8_t first_result[NV_FRAME_MAX_SIZE];

static bool room_for(size_t state_size)
{
    if (saved_state == NULL)
        saved_state = malloc(state_size);
    return saved_state != NULL;
}

static void difference(const char *what, unsigned which)
{
    compare_framing_differences++;
    printf("FRAMING DIFFERS: %s, message %u\n", what, which);
}

static libspdm_return_t both_encode(void *spdm_context, const uint32_t *session_id,
                                    bool is_app_message, bool is_requester,
                                    size_t message_size, void *message,
                                    size_t *frame_size, void **frame)
{
    size_t state_size = libspdm_secured_message_get_context_size();
    void *state = NULL;
    size_t capacity = *frame_size;
    size_t first_size = capacity;
    void *first_frame = *frame;
    libspdm_return_t first_status, status;

    compare_framing_sent++;

    if (session_id != NULL)
        state = libspdm_get_secured_message_context_via_session_id(spdm_context, *session_id);
    if (!room_for(state_size) || message_size > sizeof(saved_bytes)) {
        difference("too large to compare", compare_framing_sent);
        return LIBSPDM_STATUS_BUFFER_TOO_SMALL;
    }
    if (state != NULL)
        memcpy(saved_state, state, state_size);
    memcpy(saved_bytes, message, message_size);

    /* First the Sentry's code. Keep its frame aside. */
    first_status = nv_framing_encode(spdm_context, session_id, is_app_message, is_requester,
                                     message_size, message, &first_size, &first_frame);
    if (first_status == LIBSPDM_STATUS_SUCCESS && first_size <= sizeof(first_result))
        memcpy(first_result, first_frame, first_size);

    /* Put everything back, then NVIDIA's code. */
    if (state != NULL)
        memcpy(state, saved_state, state_size);
    memcpy(message, saved_bytes, message_size);

    status = driver_framing_encode(spdm_context, session_id, is_app_message, is_requester,
                                   message_size, message, frame_size, frame);

    if ((first_status == LIBSPDM_STATUS_SUCCESS) != (status == LIBSPDM_STATUS_SUCCESS))
        difference("one framed it and the other refused", compare_framing_sent);
    else if (status == LIBSPDM_STATUS_SUCCESS &&
             (first_size != *frame_size || memcmp(first_result, *frame, first_size) != 0))
        difference("the frames are not the same bytes", compare_framing_sent);

    return status;
}

static libspdm_return_t both_decode(void *spdm_context, uint32_t **session_id,
                                    bool *is_app_message, bool is_requester,
                                    size_t frame_size, void *frame,
                                    size_t *message_size, void **message)
{
    size_t state_size = libspdm_secured_message_get_context_size();
    void *state = NULL;
    uint32_t type, payload_size, version;
    uint32_t *first_session = NULL;
    uint32_t first_session_value = 0;
    bool first_is_app = false;
    size_t first_size = *message_size;
    void *first_message = *message;
    libspdm_return_t first_status, status;

    compare_framing_received++;

    if (!room_for(state_size) || frame_size > sizeof(saved_bytes)) {
        difference("too large to compare", compare_framing_received);
        return LIBSPDM_STATUS_BUFFER_TOO_SMALL;
    }

    /* A secured frame names its session in the four bytes after the header. */
    if (frame_size >= NV_FRAME_HEADER_SIZE + 4) {
        const uint8_t *p = (const uint8_t *)frame + NV_FRAME_HEADER_SIZE;

        nv_frame_read_header(frame, &type, &payload_size, &version);
        if (type == NV_FRAME_SECURED || type == NV_FRAME_APPLICATION)
            state = libspdm_get_secured_message_context_via_session_id(
                spdm_context,
                (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
    }
    if (state != NULL)
        memcpy(saved_state, state, state_size);
    memcpy(saved_bytes, frame, frame_size);

    /* First the Sentry's code. Keep its result aside. */
    first_status = nv_framing_decode(spdm_context, &first_session, &first_is_app, is_requester,
                                     frame_size, frame, &first_size, &first_message);
    if (first_status == LIBSPDM_STATUS_SUCCESS) {
        if (first_session != NULL)
            first_session_value = *first_session;
        if (first_size <= sizeof(first_result))
            memcpy(first_result, first_message, first_size);
    }

    /* Put everything back, then NVIDIA's code. */
    if (state != NULL)
        memcpy(state, saved_state, state_size);
    memcpy(frame, saved_bytes, frame_size);

    status = driver_framing_decode(spdm_context, session_id, is_app_message, is_requester,
                                   frame_size, frame, message_size, message);

    if ((first_status == LIBSPDM_STATUS_SUCCESS) != (status == LIBSPDM_STATUS_SUCCESS))
        difference("one accepted the frame and the other refused it", compare_framing_received);
    else if (status == LIBSPDM_STATUS_SUCCESS &&
             ((first_session == NULL) != (*session_id == NULL) ||
              (*session_id != NULL && first_session_value != **session_id) ||
              first_is_app != *is_app_message ||
              first_size != *message_size ||
              memcmp(first_result, *message, first_size) != 0))
        difference("the unwrapped messages are not the same", compare_framing_received);

    return status;
}

static libspdm_return_t compare_send(void *spdm_context, size_t size, const void *message, uint64_t timeout)
{
    return transport_nv.send(spdm_context, size, message, timeout);
}

static libspdm_return_t compare_receive(void *spdm_context, size_t *size, void **message, uint64_t timeout)
{
    return transport_nv.receive(spdm_context, size, message, timeout);
}

const sentry_transport_t transport_compare = {
    compare_send,
    compare_receive,
    both_encode,
    both_decode,
    NV_FRAME_MAX_SIZE,
    NV_FRAME_MAX_PAYLOAD,
    NV_FRAME_HEADER_SIZE,
    0,
};
