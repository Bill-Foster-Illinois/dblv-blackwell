/* A transport to DMTF's SPDM responder emulator. See transport_emu.c. */

#ifndef TRANSPORT_EMU_H
#define TRANSPORT_EMU_H

#include "sentry_spdm.h"

#define TRANSPORT_EMU_DEFAULT_PORT 2323

extern const sentry_transport_t transport_emu;

/* Connect and exchange the emulator's greeting. */
bool transport_emu_open(const char *address, uint16_t port);

/* Disconnect. With stop_emulator, tell the emulator to exit first. */
void transport_emu_close(bool stop_emulator);

#endif /* TRANSPORT_EMU_H */
