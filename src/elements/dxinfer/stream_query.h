#pragma once
#include <gst/gst.h>

/* Per-stream caps through dxinputselector. Its src pad carries application/x-dxvideoraw, so
 * for a sink pad CAPS / ACCEPT_CAPS query it sends this custom query downstream with the pad's
 * stream id and candidate caps. Each dxinfer on the way keeps the structures its preprocessors
 * take for that stream and answers TRUE; unanswered means no dxinfer downstream. Custom queries
 * are not serialized, so queue / tee pass them on. */
#define DXS_STREAM_CAPS_QUERY "dxs-stream-caps"

static inline GstQuery *dxs_stream_caps_query_new(gint stream_id, GstCaps *caps)
{
    return gst_query_new_custom(GST_QUERY_CUSTOM,
                                gst_structure_new(DXS_STREAM_CAPS_QUERY, "stream-id", G_TYPE_INT,
                                                  stream_id, "caps", GST_TYPE_CAPS, caps, NULL));
}

static inline gboolean dxs_stream_caps_query_is(GstQuery *q)
{
    const GstStructure *s;
    if (GST_QUERY_TYPE(q) != GST_QUERY_CUSTOM)
        return FALSE;
    s = gst_query_get_structure(q);
    return s && gst_structure_has_name(s, DXS_STREAM_CAPS_QUERY);
}

/* caps: new reference or NULL */
static inline void dxs_stream_caps_query_parse(GstQuery *q, gint *stream_id, GstCaps **caps)
{
    const GstStructure *s = gst_query_get_structure(q);
    *stream_id = 0;
    *caps = NULL;
    if (!s)
        return;
    gst_structure_get_int(s, "stream-id", stream_id);
    gst_structure_get(s, "caps", GST_TYPE_CAPS, caps, NULL);
}

static inline void dxs_stream_caps_query_set_caps(GstQuery *q, GstCaps *caps)
{
    gst_structure_set(gst_query_writable_structure(q), "caps", GST_TYPE_CAPS, caps, NULL);
}
