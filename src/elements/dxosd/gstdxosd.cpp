/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "gstdxosd.h"
#include <gst/video/video.h>
#include <dxstream/dxs_c_api.h>
#include "canvas.h"
#include "dxs_streams.h"
#include "dxs_wrap.h"
#include "render.h"

GST_DEBUG_CATEGORY_STATIC(dxosd_debug);
#define GST_CAT_DEFAULT dxosd_debug

namespace {

struct Impl {
    dxs::StreamInfo streams; /* streaming thread only; kept across FLUSH_STOP (E1) */
    bool plain = true;       /* video/x-raw: one stream whatever the Meta stream_id */
    bool warned_info = false, warned_format = false, warned_map = false;
};

} // namespace

struct _GstDxOsd {
    GstBaseTransform parent;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxOsd, gst_dxosd, GST_TYPE_BASE_TRANSFORM)

#define PARENT GST_BASE_TRANSFORM_CLASS(gst_dxosd_parent_class)
#define OSD_CAPS                                                                    \
    DXS_VIDEORAW_CAPS_STR "; "                                                      \
                          "video/x-raw, format=(string){ RGB, BGR, I420, NV12 }, " \
                          "width=(int)[1,16384], height=(int)[1,16384], "          \
                          "framerate=(fraction)[0/1,16384/1]"

static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(OSD_CAPS));
static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(OSD_CAPS));

static void trace_objects(GstDxOsd *self, const dxs_frame_t *f)
{
    if (gst_debug_category_get_threshold(GST_CAT_DEFAULT) < GST_LEVEL_TRACE)
        return;
    const uint32_t n = dxs_frame_get_num_objects(f);
    for (uint32_t i = 0; i < n; i++) {
        const dxs_object_t *o = dxs_frame_get_object(f, i);
        if (o)
            GST_TRACE_OBJECT(self, "object drawn index=%u label=%d track=%" G_GUINT64_FORMAT
                             " score=%.2f box=%.0f,%.0f,%.0f,%.0f", i, o->label, o->track_id,
                             o->confidence, o->box.x1, o->box.y1, o->box.x2, o->box.y2);
    }
}

static GstFlowReturn osd_transform_ip(GstBaseTransform *bt, GstBuffer *buf) noexcept
{
    GstDxOsd *self = GST_DXOSD(bt);
    Impl *p = self->impl;
    const dxs_frame_t *f = dxs_buffer_get_frame_meta(buf);
    if (!f) {
        GST_LOG_OBJECT(self, "frame not drawn: no frame meta pts=%" GST_TIME_FORMAT,
                       GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_OK;
    }
    const GstVideoInfo *vi = p->streams.get(p->plain ? 0 : f->stream_id);
    if (!vi) {
        if (!p->warned_info)
            GST_WARNING_OBJECT(self, "frame not drawn: no video info stream=%u", f->stream_id);
        else
            GST_LOG_OBJECT(self, "frame not drawn: no video info stream=%u pts=%" GST_TIME_FORMAT,
                           f->stream_id, GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        p->warned_info = true;
        return GST_FLOW_OK;
    }
    GstVideoFrame frame;
    if (!gst_video_frame_map(&frame, const_cast<GstVideoInfo *>(vi), buf, GST_MAP_READWRITE)) {
        /* as GstVideoFilter: a frame that does not match its caps passes undrawn */
        if (!p->warned_map)
            GST_ELEMENT_WARNING(self, STREAM, FORMAT, ("Frame does not match its caps, not drawn"),
                                ("frame not drawn: map failed bytes=%" G_GSIZE_FORMAT
                                 " stream=%u format=%s size=%dx%d",
                                 gst_buffer_get_size(buf), f->stream_id, GST_VIDEO_INFO_NAME(vi),
                                 GST_VIDEO_INFO_WIDTH(vi), GST_VIDEO_INFO_HEIGHT(vi)));
        else
            GST_DEBUG_OBJECT(self, "frame not drawn: map failed bytes=%" G_GSIZE_FORMAT
                             " stream=%u pts=%" GST_TIME_FORMAT, gst_buffer_get_size(buf),
                             f->stream_id, GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        p->warned_map = true;
        return GST_FLOW_OK;
    }
    const gint64 t0 = g_get_monotonic_time();
    dxosd::Canvas canvas(&frame);
    bool ok = true, drawn = canvas.valid();
    if (drawn) {
        ok = dxosd::render_frame(canvas, f);
    } else {
        if (!p->warned_format)
            GST_ELEMENT_WARNING(self, STREAM, FORMAT, ("Video format not supported by dxosd"),
                                ("frame not drawn: format not supported stream=%u format=%s",
                                 f->stream_id, GST_VIDEO_INFO_NAME(vi)));
        p->warned_format = true;
    }
    gst_video_frame_unmap(&frame);
    if (!ok) {
        GST_ELEMENT_ERROR(self, RESOURCE, NO_SPACE_LEFT, ("Out of memory while drawing"),
                          ("draw failed: out of memory stream=%u objects=%u", f->stream_id,
                           dxs_frame_get_num_objects(f)));
        return GST_FLOW_ERROR;
    }
    if (drawn)
        trace_objects(self, f);
    GST_LOG_OBJECT(self, "frame %s stream=%u pts=%" GST_TIME_FORMAT " objects=%u took=%.1fms",
                   drawn ? "drawn" : "not drawn", f->stream_id, GST_TIME_ARGS(GST_BUFFER_PTS(buf)),
                   dxs_frame_get_num_objects(f), (g_get_monotonic_time() - t0) / 1000.0);
    return GST_FLOW_OK;
}

static gboolean osd_set_caps(GstBaseTransform *bt, GstCaps *incaps, GstCaps *) noexcept
{
    GST_DXOSD(bt)->impl->plain = !dxs_caps_is_videoraw(incaps);
    GST_INFO_OBJECT(bt, "caps set caps=%" GST_PTR_FORMAT, incaps);
    return TRUE;
}

static gboolean osd_sink_event(GstBaseTransform *bt, GstEvent *event) noexcept
{
    bool oom = false;
    if (!GST_DXOSD(bt)->impl->streams.on_event(event, &oom) && oom) {
        GST_ELEMENT_ERROR(bt, RESOURCE, NO_SPACE_LEFT, ("Out of memory"),
                          ("cannot store the stream video info"));
        gst_event_unref(event);
        return FALSE;
    }
    return PARENT->sink_event(bt, event);
}

static gboolean osd_stop(GstBaseTransform *bt) noexcept
{
    GST_DEBUG_OBJECT(bt, "stop");
    Impl *p = GST_DXOSD(bt)->impl;
    p->streams.clear();
    p->warned_info = p->warned_format = p->warned_map = false;
    return TRUE;
}

static void add_meta_once(GstQuery *query, GType api)
{
    if (!gst_query_find_allocation_meta(query, api, nullptr))
        gst_query_add_allocation_meta(query, api, nullptr);
}

static gboolean osd_propose_allocation(GstBaseTransform *bt, GstQuery *decide_query,
                                       GstQuery *query) noexcept
{
    if (!PARENT->propose_allocation(bt, decide_query, query))
        return FALSE;
    GstCaps *caps = nullptr;
    gst_query_parse_allocation(query, &caps, nullptr);
    add_meta_once(query, GST_VIDEO_META_API_TYPE);
    if (caps && dxs_caps_is_videoraw(caps))
        add_meta_once(query, DXS_FRAME_META_API_TYPE);
    return TRUE;
}

static void osd_finalize(GObject *obj) noexcept
{
    delete GST_DXOSD(obj)->impl;
    G_OBJECT_CLASS(gst_dxosd_parent_class)->finalize(obj);
}

static void gst_dxosd_class_init(GstDxOsdClass *klass)
{
    GST_DEBUG_CATEGORY_INIT(dxosd_debug, "dxosd", 0, "DX-Stream on-screen display");
    G_OBJECT_CLASS(klass)->finalize = osd_finalize;

    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_add_static_pad_template(ec, &src_template);
    gst_element_class_set_static_metadata(ec, "DXOsd", "Filter/Effect/Video",
                                          "Draw inference results", "DEEPX");

    GstBaseTransformClass *bc = GST_BASE_TRANSFORM_CLASS(klass);
    bc->transform_ip = osd_transform_ip;
    bc->sink_event = osd_sink_event;
    bc->set_caps = osd_set_caps;
    bc->stop = osd_stop;
    bc->propose_allocation = osd_propose_allocation;
}

static void gst_dxosd_init(GstDxOsd *self)
{
    self->impl = new Impl();
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), TRUE);
    // display lag must not drop frames shared through a tee; qos=true opts in
    gst_base_transform_set_qos_enabled(GST_BASE_TRANSFORM(self), FALSE);
}
