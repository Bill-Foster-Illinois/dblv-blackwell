/*
 * Hardware port time stamps for UDP live rounds: the network card stamps each
 * packet as it leaves and as it arrives, with its own clock (Linux
 * SO_TIMESTAMPING, raw hardware stamps). Used by the Sentry (dblv_live
 * --hw-stamps) and by the host side (sim_live --hw-stamps): an interval
 * between two stamps on one card is free of both machines' software and
 * PCIe, and needs no clock to be mapped onto another.
 *
 * Needs root (to turn stamping on for the interface) and a card that stamps
 * in hardware (ethtool -T shows hardware-transmit and hardware-receive).
 */

#ifndef LIVE_HWSTAMP_H
#define LIVE_HWSTAMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <errno.h>
#include <linux/errqueue.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

/*
 * live_hwstamp_enable: turn on hardware stamping for the interface, both ways, and ask for it on the socket.
 * live_hwstamp_recv: recvfrom, with the packet's hardware arrival stamp in *stamp_ns (0 if none).
 * live_hwstamp_drain: drop any departure stamps still queued.
 * live_hwstamp_departure: the hardware departure stamp of the last packet sent, waiting up to timeout_us.
 * Header-only, so that the programs that build live_link.c need nothing more.
 */

static inline bool live_hwstamp_enable(int sock, const char *interface, char *error, size_t error_size)
{
    struct hwtstamp_config config;
    struct ifreq request;
    int flags = SOF_TIMESTAMPING_TX_HARDWARE | SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE |
                SOF_TIMESTAMPING_OPT_TSONLY;

    memset(&config, 0, sizeof(config));
    config.tx_type = HWTSTAMP_TX_ON;
    config.rx_filter = HWTSTAMP_FILTER_ALL;
    memset(&request, 0, sizeof(request));
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", interface);
    request.ifr_data = (void *)&config;
    if (ioctl(sock, SIOCSHWTSTAMP, &request) != 0) {
        snprintf(error, error_size, "cannot turn on hardware stamping for %s: %s (root? a card that stamps?)",
                 interface, strerror(errno));
        return false;
    }
    if (setsockopt(sock, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags)) != 0) {
        snprintf(error, error_size, "cannot ask for stamps on the socket: %s", strerror(errno));
        return false;
    }
    return true;
}

/* The raw hardware stamp in a message's control data, or 0. */
static inline uint64_t live_hwstamp_of(struct msghdr *message)
{
    struct cmsghdr *control;

    for (control = CMSG_FIRSTHDR(message); control; control = CMSG_NXTHDR(message, control)) {
        if (control->cmsg_level == SOL_SOCKET && control->cmsg_type == SCM_TIMESTAMPING) {
            struct scm_timestamping stamps;

            memcpy(&stamps, CMSG_DATA(control), sizeof(stamps));
            return (uint64_t)stamps.ts[2].tv_sec * 1000000000ull + (uint64_t)stamps.ts[2].tv_nsec;
        }
    }
    return 0;
}

static inline ssize_t live_hwstamp_recv(int sock, void *buffer, size_t size, int flags, struct sockaddr *from,
                          socklen_t *from_size, uint64_t *stamp_ns)
{
    char control[256];
    struct iovec piece = { buffer, size };
    struct msghdr message;
    ssize_t got;

    memset(&message, 0, sizeof(message));
    message.msg_name = from;
    message.msg_namelen = from_size ? *from_size : 0;
    message.msg_iov = &piece;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    got = recvmsg(sock, &message, flags);
    if (got >= 0) {
        if (from_size)
            *from_size = message.msg_namelen;
        *stamp_ns = live_hwstamp_of(&message);
    }
    return got;
}

static inline void live_hwstamp_drain(int sock)
{
    char control[256], data[64];
    struct iovec piece = { data, sizeof(data) };
    struct msghdr message;

    for (;;) {
        memset(&message, 0, sizeof(message));
        message.msg_iov = &piece;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        if (recvmsg(sock, &message, MSG_ERRQUEUE | MSG_DONTWAIT) < 0)
            return;
    }
}

static inline uint64_t live_hwstamp_now_ns(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static inline bool live_hwstamp_departure(int sock, unsigned timeout_us, uint64_t *stamp_ns)
{
    const uint64_t deadline = live_hwstamp_now_ns() + (uint64_t)timeout_us * 1000ull;
    char control[256], data[64];
    struct iovec piece = { data, sizeof(data) };
    struct msghdr message;

    for (;;) {
        memset(&message, 0, sizeof(message));
        message.msg_iov = &piece;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        if (recvmsg(sock, &message, MSG_ERRQUEUE | MSG_DONTWAIT) >= 0) {
            *stamp_ns = live_hwstamp_of(&message);
            if (*stamp_ns)
                return true;
        }
        if (live_hwstamp_now_ns() > deadline)
            return false;
    }
}

#endif /* LIVE_HWSTAMP_H */
