#include "dxs_wrap.h"
#include <cstring>

static GstEvent *wrap(GstEventType t, const char *name, gint stream_id, GstEvent *inner)
{
    GstStructure *s = gst_structure_new(name, "stream-id", G_TYPE_INT, stream_id,
                                        "event", GST_TYPE_EVENT, inner, NULL);
    gst_event_unref(inner);
    return gst_event_new_custom(t, s);
}

GstEvent *dxs_event_wrap(gint stream_id, GstEvent *inner) noexcept
{
    return wrap(GST_EVENT_CUSTOM_DOWNSTREAM, DXS_WRAPPED_EVENT, stream_id, inner);
}

GstEvent *dxs_event_wrap_upstream(gint stream_id, GstEvent *inner) noexcept
{
    return wrap(GST_EVENT_CUSTOM_UPSTREAM, DXS_WRAPPED_EVENT_UPSTREAM, stream_id, inner);
}

gboolean dxs_event_is_wrapped(GstEvent *e) noexcept
{
    const GstStructure *s = gst_event_get_structure(e);
    return GST_EVENT_TYPE(e) == GST_EVENT_CUSTOM_DOWNSTREAM && s &&
           gst_structure_has_name(s, DXS_WRAPPED_EVENT);
}

gboolean dxs_event_is_wrapped_upstream(GstEvent *e) noexcept
{
    const GstStructure *s = gst_event_get_structure(e);
    return GST_EVENT_TYPE(e) == GST_EVENT_CUSTOM_UPSTREAM && s &&
           (gst_structure_has_name(s, DXS_WRAPPED_EVENT_UPSTREAM) ||
            gst_structure_has_name(s, DXS_WRAPPED_EVENT));
}

GstEvent *dxs_event_unwrap(GstEvent *outer, gint *stream_id) noexcept
{
    const GstStructure *s = gst_event_get_structure(outer);
    GstEvent *inner = nullptr;
    if (s) {
        if (stream_id)
            gst_structure_get_int(s, "stream-id", stream_id);
        gst_structure_get(s, "event", GST_TYPE_EVENT, &inner, NULL);
    }
    gst_event_unref(outer);
    return inner;
}

gint dxs_name_index(const gchar *name, const char *prefix) noexcept
{
    if (!name || !g_str_has_prefix(name, prefix))
        return -1;
    const gchar *num = name + std::strlen(prefix);
    if (!g_ascii_isdigit(*num))
        return -1;
    gchar *end = nullptr;
    guint64 v = g_ascii_strtoull(num, &end, 10);
    if (*end || v > static_cast<guint64>(G_MAXINT))
        return -1;
    return static_cast<gint>(v);
}

gint dxs_pad_index(GstPad *pad, const char *prefix) noexcept
{
    gchar *name = gst_pad_get_name(pad);
    gint idx = dxs_name_index(name, prefix);
    g_free(name);
    return idx;
}

GstClockTime dxs_caps_frame_duration(const GstCaps *caps) noexcept
{
    gint num = 0, den = 1;
    if (caps && gst_caps_get_size(caps) > 0 &&
        gst_structure_get_fraction(gst_caps_get_structure(caps, 0), "framerate", &num, &den) &&
        num > 0 && den > 0)
        return gst_util_uint64_scale_int(GST_SECOND, den, num);
    return 0;
}

gboolean dxs_caps_is_videoraw(const GstCaps *caps) noexcept
{
    if (!caps || gst_caps_is_empty(caps) || gst_caps_is_any(caps))
        return FALSE;
    return gst_structure_has_name(gst_caps_get_structure(caps, 0), DXS_VIDEORAW_MEDIA_TYPE);
}
