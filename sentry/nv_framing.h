/*
 * NVIDIA's framing of SPDM messages between the driver and the GPU.
 *
 * Written from NVIDIA open-gpu-kernel-modules 620.85.02:
 * arch/nvalloc/common/inc/spdm/rmspdmtransport.h and the functions
 * _spdmEncodeMessageGsp and _spdmDecodeMessageGsp in
 * kernel/gpu/spdm/arch/hopper/spdm_gh100.c.
 *
 * A frame is a 12-byte header and a payload:
 *
 *     bytes 0-3    type      0 plain SPDM, 1 secured SPDM, 2 secured application message
 *     bytes 4-7    size      of the payload, in bytes
 *     bytes 8-11   version   0x10
 *
 * all little-endian. The driver writes one frame into a buffer it shares with
 * the GPU, and reads the GPU's answer from the same buffer. The buffer is
 * 0x1200 bytes on Hopper and Blackwell, so no frame is longer.
 *
 * A secured payload is an SPDM secured message with two things left out.
 * It carries no sequence number and no random padding. Both ends still count
 * messages, and the count goes into each message's nonce. So a lost, repeated
 * or reordered message breaks the session.
 *
 * NVIDIA's functions frame only what the driver sends and read only what the
 * GPU sends. These do both directions, so that the mock GPU can use them too.
 */

#ifndef NV_FRAMING_H
#define NV_FRAMING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "library/spdm_common_lib.h"

#define NV_FRAME_HEADER_SIZE        12
#define NV_FRAME_VERSION            0x10

#define NV_FRAME_PLAIN              0
#define NV_FRAME_SECURED            1
#define NV_FRAME_APPLICATION        2

#define NV_FRAME_MAX_SIZE           0x1200  /* NV_SPDM_SYSMEM_SURFACE_SIZE_DEFAULT */
#define NV_FRAME_MAX_PAYLOAD        (NV_FRAME_MAX_SIZE - NV_FRAME_HEADER_SIZE)

/* The two functions libspdm calls to wrap and unwrap a message. */
libspdm_return_t nv_framing_encode(void *spdm_context, const uint32_t *session_id,
                                   bool is_app_message, bool is_requester,
                                   size_t message_size, void *message,
                                   size_t *frame_size, void **frame);

libspdm_return_t nv_framing_decode(void *spdm_context, uint32_t **session_id,
                                   bool *is_app_message, bool is_requester,
                                   size_t frame_size, void *frame,
                                   size_t *message_size, void **message);

/* The header's three fields. For tests and for a relay that wants to look. */
void nv_frame_read_header(const uint8_t *frame, uint32_t *type, uint32_t *size, uint32_t *version);
void nv_frame_write_header(uint8_t *frame, uint32_t type, uint32_t size, uint32_t version);

#endif /* NV_FRAMING_H */
