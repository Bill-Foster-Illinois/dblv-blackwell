/*
 * The link between the Sentry and the relay.
 *
 * Each record is a 4-byte little-endian word and then its bytes. The low 24
 * bits of the word are the number of bytes. The top 8 bits say what they are.
 *
 * Plain C and sockets, with no SPDM library, so that the relay program can
 * be built on any machine. The mock GPU speaks the same link.
 */

#ifndef NV_LINK_H
#define NV_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NV_LINK_FRAME       0   /* a frame for the GPU, or the GPU's answer, in NVIDIA's framing */
#define NV_LINK_HOST_KEY    1   /* Sentry to relay: the end, with the key the host is to have */
#define NV_LINK_NO_KEY      2   /* Sentry to relay: the end, and the host gets no key */
#define NV_LINK_RESULT      3   /* relay to Sentry: one byte, 0 if the host's driver took it */
#define NV_LINK_KEY_PACKAGE 4   /* Sentry to relay: the end, with a key package (nv_key_package.h) */

#define NV_LINK_MAX_RECORD  0x1200      /* nothing longer than the buffer the driver shares with the GPU */

bool nv_link_send_record(int socket, uint8_t kind, const void *data, size_t size);

/* On entry *size is the room in data. On return it is the record's length. */
bool nv_link_receive_record(int socket, uint8_t *kind, void *data, size_t *size);

/* The same, for frames only. Receiving anything but a frame fails. */
bool nv_link_send(int socket, const void *frame, size_t size);
bool nv_link_receive(int socket, void *frame, size_t *size);

#endif /* NV_LINK_H */
