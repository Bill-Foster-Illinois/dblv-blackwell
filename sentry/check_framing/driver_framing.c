/*
 * NVIDIA's own framing functions, compiled unchanged, for comparison with
 * nv_framing.c.
 *
 * extract_driver_framing.py cuts five functions out of the driver's
 * spdm_gh100.c into driver_framing.inc, and fetches the driver's
 * rmspdmtransport.h. Both are included here as they are. This file supplies
 * only the few things they expect to find around them.
 *
 * Built by build.sh when the driver source can be had.
 */

#include <string.h>

#include "library/spdm_common_lib.h"
#include "library/spdm_secured_message_lib.h"

#include "nvtypes.h"                /* a stand-in, from check_keys/stub_include */
#include "rmspdmtransport.h"        /* the driver's, unchanged */

#include "compare_framing.h"

/* ---- stand-ins for what the driver's functions use ---- */

#define LEVEL_ERROR 1
#define NV_PRINTF(level, ...) ((void)0)
#define DBG_BREAKPOINT()      ((void)0)

#define NV_ASSERT_OR_RETURN(condition, value)   \
    do {                                        \
        if (!(condition))                       \
            return value;                       \
    } while (0)

#define portMemSet(destination, value, size) memset(destination, value, size)

/* Of the driver's SPDM object, the functions read one field: the size of the shared buffer. */
typedef struct
{
    NvU32 payloadBufferSize;
} Spdm;

static Spdm driver_spdm = { NV_SPDM_SYSMEM_SURFACE_SIZE_DEFAULT };

/*
 * The driver's functions find their SPDM object in libspdm's slot for
 * application data. The Sentry keeps its own object in that slot. So for
 * these functions alone, a request for that slot gets the stand-in above.
 */
static libspdm_return_t driver_get_data(void *spdm_context, libspdm_data_type_t type,
                                        const libspdm_data_parameter_t *parameter,
                                        void *data, size_t *size)
{
    if (type == LIBSPDM_DATA_APP_CONTEXT_DATA) {
        *(Spdm **)data = &driver_spdm;
        return LIBSPDM_STATUS_SUCCESS;
    }
    return libspdm_get_data(spdm_context, type, parameter, data, size);
}

#define libspdm_get_data driver_get_data

#include "driver_framing.inc"       /* the driver's functions, unchanged */

#undef libspdm_get_data

libspdm_return_t driver_framing_encode(void *spdm_context, const uint32_t *session_id,
                                       bool is_app_message, bool is_requester,
                                       size_t message_size, void *message,
                                       size_t *frame_size, void **frame)
{
    return _spdmEncodeMessageGsp(spdm_context, session_id, is_app_message, is_requester,
                                 message_size, message, frame_size, frame);
}

libspdm_return_t driver_framing_decode(void *spdm_context, uint32_t **session_id,
                                       bool *is_app_message, bool is_requester,
                                       size_t frame_size, void *frame,
                                       size_t *message_size, void **message)
{
    return _spdmDecodeMessageGsp(spdm_context, session_id, is_app_message, is_requester,
                                 frame_size, frame, message_size, message);
}
