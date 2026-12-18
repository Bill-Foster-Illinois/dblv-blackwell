/*
 * Forced into spdm_relayd.c when it is built into the harness: its calls on
 * the driver's device go to the driver code inside the same program.
 */

#include <fcntl.h>
#include <sys/ioctl.h>

int harness_open(const char *path, int flags);
int harness_ioctl(int descriptor, unsigned long command, void *argument);

#define open    harness_open
#define ioctl   harness_ioctl
#define main    relayd_main
