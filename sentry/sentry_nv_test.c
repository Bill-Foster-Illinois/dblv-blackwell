/*
 * Runs the Sentry against the mock GPU, with every message framed the way
 * NVIDIA's driver frames it.
 *
 * Usage:
 *     sentry_nv_test [--port N] [--no-mutual-auth] [--wrong-root] [--profile DIR]
 *                    [--no-measurements] [--no-heartbeat] [--no-extras]
 *                    [--give-host-key | --give-no-key] [--leave-session-open]
 *                    [--withhold-channel N] [--key-out FILE] [--compare-with-driver]
 *
 * Run it from libspdm's unit_test/sample_key directory. run_nv_tests.sh does.
 *
 * At the other end of the link is the mock GPU, or the relay program of
 * experiments/spdm-relay with a mock or a real GPU behind it. The --give
 * options are the Sentry's last word to a relay: the key the host's driver
 * is to have, or none. With a real GPU, also leave the session open, since
 * the GPU's keys live only as long as the session.
 *
 * --withhold-channel N is the Sentry's last word in place of --give-host-key,
 * on Blackwell: a key package with every key the host's driver needs but the
 * host-to-GPU key of the copy-engine channel at place N in the seed chain
 * (nv_key_package.h). The driver must carry the relay's keystore hooks.
 *
 * --key-out FILE is for the nonce experiment only: it writes the export
 * master key to FILE, readable by its owner only, for dblv_nonce.
 *
 * --profile DIR is for a real GPU, or for a mock GPU shaped like one: the
 * folder of a profile (see nv_profile.h). Without it, the Sentry trusts
 * DMTF's sample certificates.
 *
 * --compare-with-driver frames and unframes every message twice, once with
 * the Sentry's code and once with NVIDIA's own functions, and stops at the
 * first difference. It is there only when build.sh could fetch the driver
 * source. See check_framing/.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_support.h"
#include "transport_nv.h"

#ifdef WITH_DRIVER_FRAMING
#include "check_framing/compare_framing.h"
#endif

int main(int argc, char **argv)
{
    const sentry_transport_t *transport = &transport_nv;
    test_options_t options;
    uint16_t port = TRANSPORT_NV_DEFAULT_PORT;
    bool compare = false;
    int result;
    int i;

    memset(&options, 0, sizeof(options));
    options.mutual_auth = true;
    options.check_ct_exponent = true;
    options.nvidia_extras = true;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = (uint16_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-mutual-auth") == 0)
            options.mutual_auth = false;
        else if (strcmp(argv[i], "--wrong-root") == 0)
            options.wrong_root = true;
        else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc)
            options.profile_dir = argv[++i];
        else if (strcmp(argv[i], "--no-measurements") == 0)
            options.skip_measurements = true;
        else if (strcmp(argv[i], "--no-heartbeat") == 0)
            options.skip_heartbeat = true;
        else if (strcmp(argv[i], "--no-extras") == 0)
            options.nvidia_extras = false;
        else if (strcmp(argv[i], "--give-host-key") == 0)
            options.give_host_key = transport_nv_give_host_key;
        else if (strcmp(argv[i], "--give-no-key") == 0)
            options.give_no_key = transport_nv_give_no_key;
        else if (strcmp(argv[i], "--leave-session-open") == 0)
            options.leave_session_open = true;
        else if (strcmp(argv[i], "--key-out") == 0 && i + 1 < argc)
            options.key_out = argv[++i];
        else if (strcmp(argv[i], "--withhold-channel") == 0 && i + 1 < argc) {
            char *end;
            unsigned long place = strtoul(argv[++i], &end, 10);

            if (*end != '\0' || place >= NV_KEY_PACKAGE_MAX_CHANNELS) {
                fprintf(stderr, "error: --withhold-channel takes a place from 0 to %u\n", NV_KEY_PACKAGE_MAX_CHANNELS - 1);
                return 2;
            }
            options.give_key_package = transport_nv_give_key_package;
            options.withhold_channel = (unsigned)place;
        }
        else if (strcmp(argv[i], "--compare-with-driver") == 0)
            compare = true;
        else {
            fprintf(stderr, "usage: sentry_nv_test [--port N] [--no-mutual-auth] [--wrong-root] [--profile DIR]\n"
                            "                      [--no-measurements] [--no-heartbeat] [--no-extras]\n"
                            "                      [--give-host-key | --give-no-key] [--leave-session-open]\n"
                            "                      [--withhold-channel N] [--key-out FILE] [--compare-with-driver]\n");
            return 2;
        }
    }

    if ((options.give_host_key != NULL) + (options.give_no_key != NULL) + (options.give_key_package != NULL) > 1) {
        fprintf(stderr, "error: --give-host-key, --give-no-key and --withhold-channel exclude each other\n");
        return 2;
    }

    if (compare) {
#ifdef WITH_DRIVER_FRAMING
        transport = &transport_compare;
#else
        fprintf(stderr, "error: this build has no copy of NVIDIA's framing functions to compare with\n");
        return 2;
#endif
    }

    if (!transport_nv_open("127.0.0.1", port)) {
        fprintf(stderr, "error: cannot reach the mock GPU on port %u\n", port);
        return 2;
    }

    result = test_sentry_walk(transport, &options);
    transport_nv_close();

#ifdef WITH_DRIVER_FRAMING
    if (compare) {
        printf("framed by both the Sentry's code and NVIDIA's: %u messages sent, %u received, %u differences\n",
               compare_framing_sent, compare_framing_received, compare_framing_differences);
        if (compare_framing_differences != 0 && result == 0)
            result = 1;
    }
#endif

    return result;
}
