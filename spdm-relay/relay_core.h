/*
 * The relay program's work, apart from how it reaches the GPU.
 *
 * It listens for one Sentry on this machine, and passes each frame the
 * Sentry sends to a GPU and the GPU's answer back. How it reaches the GPU is
 * a "way": through the patched driver's device, or straight to a mock GPU.
 *
 * It reads nothing. It cannot: after the first few messages every frame is
 * encrypted with keys only the Sentry and the GPU hold.
 */

#ifndef RELAY_CORE_H
#define RELAY_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define RELAY_DEFAULT_PORT  2324
#define RELAY_KEY_SIZE      32

typedef struct
{
    const char *name;
    size_t max_frame;       /* the largest frame the GPU's side will take */

    /* One frame to the GPU, and its answer. On entry *response_size is the room in response. */
    bool (*exchange)(const uint8_t *request, size_t request_size, uint8_t *response, size_t *response_size);

    /*
     * The Sentry's last word: NV_LINK_HOST_KEY with the key, NV_LINK_NO_KEY,
     * or NV_LINK_KEY_PACKAGE with the package. True when the host took it.
     */
    bool (*finish)(uint8_t kind, const uint8_t *data, size_t size);
} relay_way_t;

/*
 * Listen on 127.0.0.1, serve one Sentry until it hangs up, and print what
 * happened. With capture, also write every frame there as a line of hex.
 * The key, or the key package, is never written anywhere.
 *
 * Returns 0 if frames went both ways and nothing failed. With
 * expect_last_word, the Sentry must also have said its last word and the
 * host must have taken it.
 */
int relay_serve(uint16_t port, const relay_way_t *way, FILE *capture, bool expect_last_word);

#endif /* RELAY_CORE_H */
