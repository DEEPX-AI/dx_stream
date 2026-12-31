#pragma once
#include <dxstream/dxs_export.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DXS_MSG_LEN 256

typedef enum {
    DXS_OK = 0,
    DXS_ERR_INVALID,
    DXS_ERR_NOT_FOUND,
    DXS_ERR_FORMAT,
    DXS_ERR_DEVICE,
    DXS_ERR_NO_MEMORY,
    DXS_ERR_TIMEOUT,
    DXS_ERR_FAILED,
    DXS_ERR_AGAIN, /* nothing done, call again */
    DXS_ERR_FULL,  /* a queue is full, nothing done */
} dxs_status_t;

typedef struct _GError GError;
void dxs_status_to_gerror(int st, const char *msg, GError **err) DXS_NOEXCEPT;

#ifdef __cplusplus
}
#endif
