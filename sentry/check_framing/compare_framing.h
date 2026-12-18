/* Frames every message twice, with the Sentry's code and with NVIDIA's. See compare_framing.c. */

#ifndef COMPARE_FRAMING_H
#define COMPARE_FRAMING_H

#include "sentry_spdm.h"

/* A transport like transport_nv, that also checks each frame against NVIDIA's functions. */
extern const sentry_transport_t transport_compare;

extern unsigned compare_framing_sent;           /* messages framed by both */
extern unsigned compare_framing_received;       /* frames unwrapped by both */
extern unsigned compare_framing_differences;    /* times the two disagreed */

/* NVIDIA's _spdmEncodeMessageGsp and _spdmDecodeMessageGsp, compiled unchanged. See driver_framing.c. */
libspdm_return_t driver_framing_encode(void *spdm_context, const uint32_t *session_id,
                                       bool is_app_message, bool is_requester,
                                       size_t message_size, void *message,
                                       size_t *frame_size, void **frame);

libspdm_return_t driver_framing_decode(void *spdm_context, uint32_t **session_id,
                                       bool *is_app_message, bool is_requester,
                                       size_t frame_size, void *frame,
                                       size_t *message_size, void **message);

#endif /* COMPARE_FRAMING_H */
