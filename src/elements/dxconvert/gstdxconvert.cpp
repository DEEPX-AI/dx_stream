/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "gstdxconvert.h"
#include "video_backend.h"

GST_DEBUG_CATEGORY_STATIC(dxconvert_debug);
#define GST_CAT_DEFAULT dxconvert_debug

enum { PROP_0, PROP_BACKEND };

struct _GstDxConvert {
    GstVideoFilter parent;
};

G_DEFINE_TYPE(GstDxConvert, gst_dxconvert, GST_TYPE_VIDEO_FILTER)

static bool is_packed(GstVideoFormat f)
{
    return f == GST_VIDEO_FORMAT_RGB || f == GST_VIDEO_FORMAT_BGR;
}

static void set_formats(GstStructure *s, const char *a, const char *b)
{
    GValue l = G_VALUE_INIT, v = G_VALUE_INIT;
    g_value_init(&l, GST_TYPE_LIST);
    g_value_init(&v, G_TYPE_STRING);
    g_value_set_static_string(&v, a);
    gst_value_list_append_value(&l, &v);
    g_value_set_static_string(&v, b);
    gst_value_list_append_value(&l, &v);
    g_value_unset(&v);
    gst_structure_take_value(s, "format", &l);
}

/* every pair among the template formats is supported: identity first, so the
 * same format (passthrough) is preferred, then any template format. YUV made
 * from RGB is always BT.601 limited range (libyuv has no RGB24 matrix variants). */
static GstCaps *gst_dxconvert_transform_caps(GstBaseTransform *bt, GstPadDirection dir,
                                             GstCaps *caps, GstCaps *filter) noexcept
{
    GstCaps *ret = gst_caps_new_empty();
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        const GstStructure *s = gst_caps_get_structure(caps, i);
        GstCapsFeatures *f = gst_caps_get_features(caps, i);
        ret = gst_caps_merge_structure_full(ret, gst_structure_copy(s),
                                            f ? gst_caps_features_copy(f) : nullptr);
        GstStructure *o = gst_structure_copy(s);
        gst_structure_remove_fields(o, "format", "drm-format", "colorimetry", "chroma-site", nullptr);
        const gchar *fs = gst_structure_get_string(s, "format");
        if (dir == GST_PAD_SINK && fs && is_packed(gst_video_format_from_string(fs))) {
            GstStructure *y = gst_structure_copy(o);
            set_formats(y, "NV12", "I420");
            gst_structure_set(y, "colorimetry", G_TYPE_STRING, GST_VIDEO_COLORIMETRY_BT601,
                              nullptr);
            ret = gst_caps_merge_structure_full(ret, y, f ? gst_caps_features_copy(f) : nullptr);
            set_formats(o, "RGB", "BGR");
        }
        ret = gst_caps_merge_structure_full(ret, o, f ? gst_caps_features_copy(f) : nullptr);
    }
    ret = video_memory_caps(bt, dir, ret);
    if (filter) {
        GstCaps *tmp = gst_caps_intersect_full(filter, ret, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(ret);
        ret = tmp;
    }
    GST_DEBUG_OBJECT(bt, "transform caps direction=%s caps=%" GST_PTR_FORMAT " result=%" GST_PTR_FORMAT,
                     dir == GST_PAD_SINK ? "sink" : "src", caps, ret);
    return ret;
}

/* A new YUV format keeps the YUV input's colorimetry; RGB input gives BT.601. */
static GstCaps *gst_dxconvert_fixate_caps(GstBaseTransform *bt, GstPadDirection dir, GstCaps *caps,
                                          GstCaps *othercaps) noexcept
{
    othercaps = gst_caps_truncate(othercaps);
    GstStructure *s = gst_caps_get_structure(othercaps, 0);
    gst_structure_fixate_field(s, "format");
    GstVideoInfo in;
    const gchar *fo = gst_structure_get_string(s, "format");
    GstVideoFormat out = fo ? gst_video_format_from_string(fo) : GST_VIDEO_FORMAT_UNKNOWN;
    if (dir == GST_PAD_SINK && video_input_info(caps, &in) &&
        GST_VIDEO_INFO_FORMAT(&in) != out && !is_packed(out) && out != GST_VIDEO_FORMAT_UNKNOWN) {
        gchar *c = is_packed(GST_VIDEO_INFO_FORMAT(&in))
                       ? g_strdup(GST_VIDEO_COLORIMETRY_BT601)
                       : gst_video_colorimetry_to_string(&in.colorimetry);
        if (c && gst_structure_has_field(s, "colorimetry"))
            gst_structure_fixate_field_string(s, "colorimetry", c);
        else if (c)
            gst_structure_set(s, "colorimetry", G_TYPE_STRING, c, nullptr);
        g_free(c);
        const GstStructure *is = gst_caps_get_structure(caps, 0);
        const gchar *site = gst_structure_get_string(is, "chroma-site");
        if (site && !is_packed(GST_VIDEO_INFO_FORMAT(&in)) &&
            !gst_structure_has_field(s, "chroma-site"))
            gst_structure_set(s, "chroma-site", G_TYPE_STRING, site, nullptr);
    }
    othercaps = gst_caps_fixate(othercaps);
    GST_DEBUG_OBJECT(bt, "fixated caps=%" GST_PTR_FORMAT, othercaps);
    return othercaps;
}

static gboolean gst_dxconvert_set_info(GstVideoFilter *vf, GstCaps *, GstVideoInfo *in,
                                       GstCaps *, GstVideoInfo *out) noexcept
{
    GstDxConvert *self = GST_DXCONVERT(vf);

    if (GST_VIDEO_INFO_WIDTH(in) != GST_VIDEO_INFO_WIDTH(out) ||
        GST_VIDEO_INFO_HEIGHT(in) != GST_VIDEO_INFO_HEIGHT(out)) {
        GST_ELEMENT_ERROR(self, CORE, NEGOTIATION, ("Cannot change the video size"),
                          ("size change requested in=%dx%d out=%dx%d", GST_VIDEO_INFO_WIDTH(in),
                           GST_VIDEO_INFO_HEIGHT(in), GST_VIDEO_INFO_WIDTH(out),
                           GST_VIDEO_INFO_HEIGHT(out)));
        return FALSE;
    }
    return TRUE;
}

/* like videoconvert: copy all metas but colorspace ones; dx frame meta keeps its
 * coordinates since the size does not change */
static gboolean gst_dxconvert_transform_meta(GstBaseTransform *, GstBuffer *, GstMeta *meta,
                                             GstBuffer *) noexcept
{
    return !gst_meta_api_type_has_tag(meta->info->api,
                                      g_quark_from_static_string(GST_META_TAG_VIDEO_COLORSPACE_STR));
}

static void gst_dxconvert_before_transform(GstBaseTransform *bt, GstBuffer *buf) noexcept
{
    GST_TRACE_OBJECT(bt, "input bytes=%" G_GSIZE_FORMAT, gst_buffer_get_size(buf));
    GST_LOG_OBJECT(bt, "frame pts=%" GST_TIME_FORMAT " passthrough=%d",
                   GST_TIME_ARGS(GST_BUFFER_PTS(buf)), gst_base_transform_is_passthrough(bt));
}

static void gst_dxconvert_class_init(GstDxConvertClass *klass)
{
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *bc = GST_BASE_TRANSFORM_CLASS(klass);
    GstVideoFilterClass *vc = GST_VIDEO_FILTER_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxconvert_debug, "dxconvert", 0, "DX-Stream video format converter");
    auto *gc = G_OBJECT_CLASS(klass);
    gc->set_property = [](GObject *o, guint, const GValue *v, GParamSpec *) {
        video_backend_set(GST_BASE_TRANSFORM(o), v);
    };
    gc->get_property = [](GObject *o, guint, GValue *v, GParamSpec *) {
        video_backend_get(GST_BASE_TRANSFORM(o), v);
    };

    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
                                 gst_caps_from_string(DXS_VIDEO_IN)));
    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                                 gst_caps_from_string(DXS_VIDEO_OUT)));
    gst_element_class_set_static_metadata(ec, "DXConvert", "Filter/Converter/Video",
                                          "Converts the video color format", "DEEPX");

    video_backend_class(bc, PROP_BACKEND);
    bc->before_transform = gst_dxconvert_before_transform;
    bc->transform_caps = gst_dxconvert_transform_caps;
    bc->fixate_caps = gst_dxconvert_fixate_caps;
    bc->transform_meta = gst_dxconvert_transform_meta;
    vc->set_info = gst_dxconvert_set_info;
}

static void gst_dxconvert_init(GstDxConvert *self)
{
    video_backend_init(GST_BASE_TRANSFORM(self));
}
