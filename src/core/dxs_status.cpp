#include "dxs_status.h"
#include <gst/gst.h>
#include <cstring>

void dxs_status_to_gerror(int st, const char *msg, GError **err) noexcept
{
    GQuark dom = GST_LIBRARY_ERROR;
    int code = GST_LIBRARY_ERROR_FAILED;
    const char *m = msg && *msg ? msg : "backend error";

    switch (st) {
    case DXS_OK:
        return;
    case DXS_ERR_INVALID:
        code = GST_LIBRARY_ERROR_SETTINGS;
        break;
    case DXS_ERR_NOT_FOUND:
        dom = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_NOT_FOUND;
        break;
    case DXS_ERR_FORMAT:
        dom = GST_STREAM_ERROR;
        code = GST_STREAM_ERROR_FORMAT;
        break;
    case DXS_ERR_DEVICE:
        dom = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_FAILED;
        break;
    case DXS_ERR_NO_MEMORY:
    case DXS_ERR_FULL:
        dom = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_NO_SPACE_LEFT;
        break;
    case DXS_ERR_AGAIN:
        dom = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_BUSY;
        break;
    case DXS_ERR_TIMEOUT:
        dom = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_FAILED;
        if (!std::strstr(m, "timeout")) {
            g_set_error(err, dom, code, "%s (timeout)", m);
            return;
        }
        break;
    default:
        break;
    }
    g_set_error_literal(err, dom, code, m);
}
