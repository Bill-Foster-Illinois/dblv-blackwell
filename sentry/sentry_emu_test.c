/*
 * Runs the Sentry's SPDM requester against DMTF's responder emulator, then
 * runs NVIDIA's key schedule on the session secret.
 *
 * Usage:
 *     sentry_emu_test [--port N] [--no-mutual-auth] [--wrong-root] [--show-secret]
 *
 * Run it from libspdm's unit_test/sample_key directory, where the emulator's
 * sample certificates and keys are. run_tests.sh does that.
 *
 * --show-secret prints the export master key, so that run_tests.sh can
 * compare it with the one in the emulator's debug log. It exists for that
 * test only. A real Sentry never prints a key.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_support.h"
#include "transport_emu.h"

int main(int argc, char **argv)
{
    test_options_t options;
    uint16_t port = TRANSPORT_EMU_DEFAULT_PORT;
    int result;
    int i;

    memset(&options, 0, sizeof(options));
    options.mutual_auth = true;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-mutual-auth") == 0)
            options.mutual_auth = false;
        else if (strcmp(argv[i], "--wrong-root") == 0)
            options.wrong_root = true;
        else if (strcmp(argv[i], "--show-secret") == 0)
            options.show_secret = true;
        else {
            fprintf(stderr, "usage: sentry_emu_test [--port N] [--no-mutual-auth] [--wrong-root] [--show-secret]\n");
            return 2;
        }
    }

    if (!transport_emu_open("127.0.0.1", port)) {
        fprintf(stderr, "error: cannot reach the emulator on port %u\n", port);
        return 2;
    }

    result = test_sentry_walk(&transport_emu, &options);
    transport_emu_close(true);
    return result;
}
