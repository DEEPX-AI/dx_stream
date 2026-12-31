#pragma once
#include <gst/gst.h>

/* Device frame memory shared by the vnpu codecs in the vnpu module (allocator, owns the
 * handle) and the core plugin (reads the fields). The core side never links dxvnpu. */

#define DXS_VNPU_CAPS_FEATURE "memory:DXVnpu"
#define DXS_VNPU_MEMORY_TYPE "DXVnpuMemory"

G_BEGIN_DECLS

typedef struct {
    GstMemory parent;
    void *handle; /* dxvnpu_buffer_t, released when the memory is freed */
    guint32 width, height;
    guint32 stride, slice_height; /* pixels / rows */
    guint32 format;               /* dxvnpu_color_format_t */
    gint32 device;
    gint relays; /* left: each hands one device reference to an inference pipeline */
} DxsVnpuMemory;

static inline DxsVnpuMemory *dxs_vnpu_memory_get(GstBuffer *buf)
{
    if (gst_buffer_n_memory(buf) != 1)
        return NULL;
    GstMemory *m = gst_buffer_peek_memory(buf, 0);
    return gst_memory_is_type(m, DXS_VNPU_MEMORY_TYPE) ? (DxsVnpuMemory *)m : NULL;
}

/* TRUE while a relay is left; the caller then hands the handle over once */
static inline gboolean dxs_vnpu_memory_claim(DxsVnpuMemory *m)
{
    gint n;
    do {
        n = g_atomic_int_get(&m->relays);
        if (n <= 0)
            return FALSE;
    } while (!g_atomic_int_compare_and_exchange(&m->relays, n, n - 1));
    return TRUE;
}

/* Custom query the decoder sends downstream before device output: each dxinfer that relays
 * device frames counts itself, and the decoder reserves that many relays per frame. A dxinfer
 * bound to a device (device-id, vnpu backend) needs the frames there: "device" is -1 for any,
 * DXS_VNPU_DEVICE_CONFLICT when two dxinfers need different ones. */
#define DXS_VNPU_CONSUMERS_QUERY "dxs-vnpu-consumers"
#define DXS_VNPU_DEVICE_CONFLICT (-2)

static inline GstQuery *dxs_vnpu_consumers_query_new(void)
{
    return gst_query_new_custom(GST_QUERY_CUSTOM,
                                gst_structure_new(DXS_VNPU_CONSUMERS_QUERY, "count", G_TYPE_UINT,
                                                  0u, "device", G_TYPE_INT, -1, NULL));
}

static inline gboolean dxs_vnpu_consumers_query_is(GstQuery *q)
{
    const GstStructure *s = gst_query_get_structure(q);
    return GST_QUERY_TYPE(q) == GST_QUERY_CUSTOM && s &&
           gst_structure_has_name(s, DXS_VNPU_CONSUMERS_QUERY);
}

static inline guint dxs_vnpu_consumers_query_count(GstQuery *q)
{
    guint n = 0;
    gst_structure_get_uint(gst_query_get_structure(q), "count", &n);
    return n;
}

static inline gint dxs_vnpu_consumers_query_device(GstQuery *q)
{
    gint d = -1;
    gst_structure_get_int(gst_query_get_structure(q), "device", &d);
    return d;
}

/* device: the one the consumer needs, -1 any */
static inline void dxs_vnpu_consumers_query_add(GstQuery *q, gint device)
{
    const guint n = dxs_vnpu_consumers_query_count(q);
    const gint d = dxs_vnpu_consumers_query_device(q);
    gst_structure_set(gst_query_writable_structure(q), "count", G_TYPE_UINT, n + 1, "device",
                      G_TYPE_INT, device < 0 || d == device ? d
                                  : d == -1                 ? device
                                                            : DXS_VNPU_DEVICE_CONFLICT,
                      NULL);
}

static inline gboolean dxs_vnpu_caps_has_feature(const GstCaps *caps, guint i)
{
    GstCapsFeatures *f = gst_caps_get_features(caps, i);
    return f && !gst_caps_features_is_any(f) &&
           gst_caps_features_contains(f, DXS_VNPU_CAPS_FEATURE);
}

/* TRUE when some structure explicitly carries the device feature */
static inline gboolean dxs_vnpu_caps_any_feature(const GstCaps *caps)
{
    if (!caps || gst_caps_is_any(caps))
        return FALSE;
    for (guint i = 0; i < gst_caps_get_size(caps); i++)
        if (dxs_vnpu_caps_has_feature(caps, i))
            return TRUE;
    return FALSE;
}

/* takes ownership; returns caps without device-feature structures */
static inline GstCaps *dxs_vnpu_caps_strip(GstCaps *caps)
{
    if (!dxs_vnpu_caps_any_feature(caps))
        return caps;
    caps = gst_caps_make_writable(caps);
    for (guint i = gst_caps_get_size(caps); i-- > 0;)
        if (dxs_vnpu_caps_has_feature(caps, i))
            gst_caps_remove_structure(caps, i);
    return caps;
}

G_END_DECLS
