/* The relay program's work, apart from how it reaches the GPU. See relay_core.h. */

#include "relay_core.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "nv_keys.h"
#include "nv_link.h"

static void capture_frame(FILE *capture, char direction, const uint8_t *frame, size_t size)
{
    size_t i;

    if (capture == NULL)
        return;
    fprintf(capture, "%c %zu ", direction, size);
    for (i = 0; i < size; i++)
        fprintf(capture, "%02x", frame[i]);
    fputc('\n', capture);
    fflush(capture);
}

static int accept_one_sentry(uint16_t port)
{
    struct sockaddr_in where;
    int listener, sentry, yes = 1;

    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    memset(&where, 0, sizeof(where));
    where.sin_family = AF_INET;
    where.sin_port = htons(port);
    where.sin_addr.s_addr = htonl(INADDR_LOOPBACK);     /* this machine only */

    if (bind(listener, (struct sockaddr *)&where, sizeof(where)) != 0 || listen(listener, 1) != 0) {
        close(listener);
        return -1;
    }

    printf("relay: waiting for a Sentry on 127.0.0.1 port %u\n", port);
    fflush(stdout);

    sentry = accept(listener, NULL, NULL);
    close(listener);
    if (sentry >= 0)
        setsockopt(sentry, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    return sentry;
}

int relay_serve(uint16_t port, const relay_way_t *way, FILE *capture, bool expect_last_word)
{
    static uint8_t request[NV_LINK_MAX_RECORD];
    static uint8_t response[NV_LINK_MAX_RECORD];
    unsigned frames = 0;
    bool failed = false;
    bool last_word_said = false;
    bool last_word_taken = false;
    int sentry;

    sentry = accept_one_sentry(port);
    if (sentry < 0) {
        printf("relay: cannot listen on port %u\n", port);
        return 1;
    }
    printf("relay: a Sentry connected. Frames go to %s.\n", way->name);

    for (;;) {
        size_t size = sizeof(request);
        uint8_t kind = 0;

        if (!nv_link_receive_record(sentry, &kind, request, &size))
            break;      /* the Sentry hung up, or sent something too long to be a frame */

        if (kind == NV_LINK_FRAME) {
            size_t response_size = sizeof(response);

            if (size == 0 || size > way->max_frame) {
                printf("relay: a frame of %zu bytes is not one the GPU's side will take\n", size);
                failed = true;
                break;
            }
            capture_frame(capture, '>', request, size);
            if (!way->exchange(request, size, response, &response_size)) {
                printf("relay: no answer from %s to frame %u\n", way->name, frames + 1);
                failed = true;
                break;
            }
            capture_frame(capture, '<', response, response_size);
            if (!nv_link_send(sentry, response, response_size)) {
                failed = true;
                break;
            }
            frames++;
        }
        else if ((kind == NV_LINK_HOST_KEY && size == RELAY_KEY_SIZE) || (kind == NV_LINK_NO_KEY && size == 0) ||
                 (kind == NV_LINK_KEY_PACKAGE && size == NV_KEY_PACKAGE_SIZE)) {
            uint8_t result;

            if (last_word_said) {
                printf("relay: the Sentry said its last word twice\n");
                failed = true;
                break;
            }
            last_word_said = true;
            last_word_taken = way->finish(kind, size ? request : NULL, size);

            if (kind == NV_LINK_KEY_PACKAGE) {
                uint8_t digest[32];

                nv_sha256(request, NV_KEY_PACKAGE_SIZE, digest);
                printf("relay: the Sentry gave the host a key package, check value %02x%02x%02x%02x%02x%02x%02x%02x, "
                       "withholding one key of copy-engine channel %u. %s\n",
                       digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7],
                       request[NV_KEY_PACKAGE_OFFSET_WITHHELD],
                       last_word_taken ? "The host took it." : "The host did NOT take it.");
                nv_wipe(request, sizeof(request));
            }
            else if (kind == NV_LINK_HOST_KEY) {
                uint8_t digest[32];

                nv_sha256(request, RELAY_KEY_SIZE, digest);
                printf("relay: the Sentry gave the host a key, check value %02x%02x%02x%02x%02x%02x%02x%02x. %s\n",
                       digest[0], digest[1], digest[2], digest[3], digest[4], digest[5], digest[6], digest[7],
                       last_word_taken ? "The host took it." : "The host did NOT take it.");
                nv_wipe(request, sizeof(request));
            }
            else {
                printf("relay: the Sentry gave the host no key. %s\n",
                       last_word_taken ? "The host was told." : "The host could NOT be told.");
            }

            result = last_word_taken ? 0 : 1;
            if (!nv_link_send_record(sentry, NV_LINK_RESULT, &result, 1) || !last_word_taken) {
                failed = true;
                break;
            }
        }
        else {
            printf("relay: a record of kind %u and %zu bytes is not one a Sentry sends\n", kind, size);
            failed = true;
            break;
        }
    }

    close(sentry);
    nv_wipe(request, sizeof(request));

    printf("relay: %u frames each way. %s\n", frames,
           failed ? "Ended on a failure."
                  : last_word_taken ? "The Sentry said its last word and hung up."
                                    : "The Sentry hung up without a last word.");

    if (failed || frames == 0)
        return 1;
    return (expect_last_word && !last_word_taken) ? 1 : 0;
}
