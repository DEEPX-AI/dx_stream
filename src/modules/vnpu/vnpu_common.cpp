#include <glib.h>
#include <algorithm>
#include <cstdio>
#include "vnpu_common.h"

GST_DEBUG_CATEGORY(dxs_vnpu_debug);

int vnpu_map_code(dxvnpu_status_t s) noexcept
{
    switch (s) {
    case DXVNPU_OK: return DXS_OK;
    case DXVNPU_ERROR_INVALID_ARGUMENT:
    case DXVNPU_ERROR_NULL_POINTER: return DXS_ERR_INVALID;
    case DXVNPU_ERROR_NOT_SUPPORTED: return DXS_ERR_FORMAT;
    case DXVNPU_ERROR_OUT_OF_MEMORY: return DXS_ERR_NO_MEMORY;
    case DXVNPU_TIMEOUT: return DXS_ERR_TIMEOUT;
    case DXVNPU_ERROR_DEVICE_NOT_FOUND:
    case DXVNPU_ERROR_IO:
    case DXVNPU_ERROR_DEVICE_BUSY:
    case DXVNPU_ERROR_DEVICE_FULL:
#ifdef HAVE_DXVNPU_ERROR_THERMAL
    case DXVNPU_ERROR_THERMAL:
#endif
        return DXS_ERR_DEVICE;
    default: return DXS_ERR_FAILED;
    }
}

int vnpu_fail(char *msg, const char *what, dxvnpu_status_t s) noexcept
{
    std::snprintf(msg, DXS_MSG_LEN, "vnpu: %s failed (%d %s)", what, static_cast<int>(s),
                  dxvnpu_status_string(s));
    return vnpu_map_code(s);
}

dxvnpu_color_format_t vnpu_format(uint32_t pix) noexcept
{
    return pix == DXS_PIX_RGB ? DXVNPU_COLOR_RGB888
         : pix == DXS_PIX_BGR ? DXVNPU_COLOR_BGR888
                              : DXVNPU_COLOR_YUV420SP;
}

int vnpu_devices(uint64_t *n, char *msg) noexcept
{
    dxvnpu_status_t s = dxvnpu_get_device_count(n);
    if (s)
        return vnpu_fail(msg, "get_device_count", s);
    if (*n == 0) {
        std::snprintf(msg, DXS_MSG_LEN, "vnpu: no device");
        return DXS_ERR_DEVICE;
    }
    return DXS_OK;
}

dxs_recti_t vnpu_place(uint32_t mw, uint32_t mh, uint32_t w, uint32_t h, bool keep) noexcept
{
    if (!keep || !w || !h)
        return dxs_recti_t{ 0, 0, static_cast<int>(mw), static_cast<int>(mh) };
    uint64_t dw = mw, dh = mh;
    if (static_cast<uint64_t>(w) * mh > static_cast<uint64_t>(h) * mw)
        dh = static_cast<uint64_t>(h) * mw / w;
    else
        dw = static_cast<uint64_t>(w) * mh / h;
    dw = std::max<uint64_t>(dw & ~1ull, 2);
    dh = std::max<uint64_t>(dh & ~1ull, 2);
    return dxs_recti_t{ static_cast<int>(((mw - dw) / 2) & ~1ull),
                        static_cast<int>(((mh - dh) / 2) & ~1ull), static_cast<int>(dw),
                        static_cast<int>(dh) };
}
