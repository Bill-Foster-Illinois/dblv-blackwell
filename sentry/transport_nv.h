/* The Sentry's transport for NVIDIA's framing, over a link to a relay. See transport_nv.c. */

#ifndef TRANSPORT_NV_H
#define TRANSPORT_NV_H

#include "sentry_spdm.h"

#define TRANSPORT_NV_DEFAULT_PORT 2324

extern const sentry_transport_t transport_nv;

/* Connect to the relay program, or in the tests straight to the mock GPU. */
bool transport_nv_open(const char *address, uint16_t port);

void transport_nv_close(void);

/*
 * The Sentry's last word to the relay, once it has run the session. Either
 * the key the host's driver is to have, or that the host gets none. Each
 * returns true when the relay answers that the host's driver took it.
 *
 * The key crosses the link as it is. That is good enough for a test on one
 * machine. A real Sentry would send it only to a host it had attested, over
 * a channel that host alone can read.
 */
bool transport_nv_give_host_key(const uint8_t key[NV_KEY_SIZE]);
bool transport_nv_give_no_key(void);

/* Or, on Blackwell, a key package: every key the host needs but one (nv_key_package.h). */
bool transport_nv_give_key_package(const uint8_t package[NV_KEY_PACKAGE_SIZE]);

#endif /* TRANSPORT_NV_H */
