#include <limits>
#include "dxs_meta_priv.h"

GST_DEBUG_CATEGORY(dxs_meta_debug);

void dxs_meta_debug_init() noexcept
{
    static gsize done = 0;
    if (g_once_init_enter(&done)) {
        GST_DEBUG_CATEGORY_INIT(dxs_meta_debug, "dxs-meta", 0, "DX-Stream meta library");
        g_once_init_leave(&done, 1);
    }
}

bool dxs_map_set(dxs_map_t *m, const void *data, uint32_t w, uint32_t h, uint32_t elem) noexcept
{
    g_return_val_if_fail(data != nullptr && w > 0 && h > 0 && elem > 0, false);
    const size_t max = std::numeric_limits<size_t>::max();
    if (static_cast<size_t>(w) > max / h || static_cast<size_t>(w) * h > max / elem) {
        dxs_meta_debug_init();
        GST_CAT_WARNING(dxs_meta_debug, "map refused size=%ux%ux%u reason='size overflows'", w, h,
                        elem);
        return false;
    }
    return dxs_guard(false, "dxs_map_set", [&] {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        std::vector<uint8_t> v(p, p + static_cast<size_t>(w) * h * elem);
        dxs_map_clear(m);
        m->data.swap(v);
        m->width = w;
        m->height = h;
        m->elem = elem;
        return true;
    });
}

void dxs_map_copy(dxs_map_t *dst, const dxs_map_t *src)
{
    *dst = *src;
}

void dxs_map_clear(dxs_map_t *m)
{
    *m = dxs_map_t(); /* releases the buffer, unlike data.clear() */
}

void dxs_rect_scale(dxs_rect_t *r, float sx, float sy)
{
    r->x1 *= sx;
    r->x2 *= sx;
    r->y1 *= sy;
    r->y2 *= sy;
}

void dxs_points_scale(dxs_point_t *p, uint32_t n, float sx, float sy)
{
    for (uint32_t i = 0; i < n; i++) {
        p[i].x *= sx;
        p[i].y *= sy;
    }
}
