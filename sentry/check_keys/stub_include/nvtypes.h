/*
 * Stand-in for the driver's nvtypes.h, so that the driver's cc_drv.h and
 * cc_keystore.h can be included unchanged in user space.
 */

#ifndef CHECK_KEYS_NVTYPES_H
#define CHECK_KEYS_NVTYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t            NvU8;
typedef uint16_t           NvU16;
typedef uint32_t           NvU32;
typedef unsigned long long NvU64;
typedef uint8_t            NvBool;
typedef size_t             NvLength;
typedef uint32_t           NV_STATUS;

#define NV_TRUE  ((NvBool)1)
#define NV_FALSE ((NvBool)0)

#define NV_DECLARE_ALIGNED(declaration, alignment) declaration __attribute__((aligned(alignment)))

#endif /* CHECK_KEYS_NVTYPES_H */
