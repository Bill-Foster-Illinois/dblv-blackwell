/*
 * The calls a relay program makes on /dev/nvidia-spdm-relay.
 *
 * The device exists only while the NVIDIA driver, started with RmSpdmRelay=1,
 * is waiting for a Sentry to run the GPU's SPDM session. See nv-spdm-relay.c.
 *
 * Shared by the driver and the relay program. Part of the DBLV experiments,
 * not of NVIDIA's driver.
 */

#ifndef NV_SPDM_RELAY_IOCTL_H
#define NV_SPDM_RELAY_IOCTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define NV_SPDM_RELAY_DEVICE_NAME   "nvidia-spdm-relay"
#define NV_SPDM_RELAY_MAX_FRAME     0x2000      /* the largest buffer any GPU shares with the driver */
#define NV_SPDM_RELAY_KEY_SIZE      32

/* What the driver will accept. */
struct nv_spdm_relay_info
{
    __u32 max_frame;        /* the size of the buffer this GPU shares with the driver */
    __u32 reserved;
};

/* One frame to the GPU, and the GPU's answer. Frames are in NVIDIA's own framing. */
struct nv_spdm_relay_exchange
{
    __u32 request_size;     /* in */
    __u32 response_size;    /* out */
    __u8  frame[NV_SPDM_RELAY_MAX_FRAME];   /* in: the request. out: the answer. */
};

/*
 * The end of the relay. With a key, the driver takes it as the session's
 * export master key and goes on starting the GPU. Without one, the driver
 * gives up on the GPU.
 */
struct nv_spdm_relay_finish
{
    __u32 have_key;
    __u8  key[NV_SPDM_RELAY_KEY_SIZE];
};

/*
 * The end of the relay, with a key package in place of the key: every key
 * the driver needs but one. See nv_key_package.h. Blackwell only.
 */
#define NV_SPDM_RELAY_PACKAGE_SIZE  3152        /* NV_KEY_PACKAGE_SIZE */

struct nv_spdm_relay_finish_package
{
    __u32 size;             /* NV_SPDM_RELAY_PACKAGE_SIZE */
    __u32 reserved;
    __u8  package[NV_SPDM_RELAY_PACKAGE_SIZE];
};

#define NV_SPDM_RELAY_IOCTL_MAGIC   'S'
#define NV_SPDM_RELAY_INFO      _IOR(NV_SPDM_RELAY_IOCTL_MAGIC, 1, struct nv_spdm_relay_info)
#define NV_SPDM_RELAY_EXCHANGE  _IOWR(NV_SPDM_RELAY_IOCTL_MAGIC, 2, struct nv_spdm_relay_exchange)
#define NV_SPDM_RELAY_FINISH    _IOW(NV_SPDM_RELAY_IOCTL_MAGIC, 3, struct nv_spdm_relay_finish)
#define NV_SPDM_RELAY_FINISH_PACKAGE _IOW(NV_SPDM_RELAY_IOCTL_MAGIC, 4, struct nv_spdm_relay_finish_package)

#endif /* NV_SPDM_RELAY_IOCTL_H */
