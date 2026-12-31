/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "gstdxscale.h"
#include "video_backend.h"

GST_DEBUG_CATEGORY_STATIC(dxscale_debug);
#define GST_CAT_DEFAULT dxscale_debug

enum { PROP_0, PROP_WIDTH, PROP_HEIGHT, PROP_BACKEND };

struct _GstDxScale {
    GstVideoFilter parent;
    guint width, height; /* object lock */
};

G_DEFINE_TYPE(GstDxScale, gst_dxscale, GST_TYPE_VIDEO_FILTER)

static void gst_dxscale_set_property(GObject *obj, guint id, const GValue *v,
                                     GParamSpec *ps) noexcept
{
    GstDxScale *self = GST_DXSCALE(obj);
    if (id == PROP_BACKEND)
        return video_backend_set(GST_BASE_TRANSFORM(obj), v);
    GST_OBJECT_LOCK(self);
    switch (id) {
    case PROP_WIDTH:
        self->width = g_value_get_uint(v);
        break;
    case PROP_HEIGHT:
        self->height = g_value_get_uint(v);
        break;
    default:
        GST_OBJECT_UNLOCK(self);
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GST_OBJECT_UNLOCK(self);
    GST_DEBUG_OBJECT(self, "property set %s=%u", ps->name, g_value_get_uint(v));
    gst_base_transform_reconfigure_src(GST_BASE_TRANSFORM(self));
}

static void gst_dxscale_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    GstDxScale *self = GST_DXSCALE(obj);
    if (id == PROP_BACKEND)
        return video_backend_get(GST_BASE_TRANSFORM(obj), v);
    GST_OBJECT_LOCK(self);
    switch (id) {
    case PROP_WIDTH:
        g_value_set_uint(v, self->width);
        break;
    case PROP_HEIGHT:
        g_value_set_uint(v, self->height);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        break;
    }
    GST_OBJECT_UNLOCK(self);
}

/* Like videoscale: the format is kept and any size is possible; a set width/height is the only
 * output size allowed, otherwise downstream caps choose it. */
static GstCaps *gst_dxscale_transform_caps(GstBaseTransform *bt, GstPadDirection dir,
                                           GstCaps *caps, GstCaps *filter) noexcept
{
    GstDxScale *self = GST_DXSCALE(bt);
    GST_OBJECT_LOCK(self);
    gint w = static_cast<gint>(self->width), h = static_cast<gint>(self->height);
    GST_OBJECT_UNLOCK(self);

    GstCaps *ret = gst_caps_new_empty();
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        GstStructure *s = gst_structure_copy(gst_caps_get_structure(caps, i));
        GstCapsFeatures *f = gst_caps_get_features(caps, i);
        gst_structure_set(s, "width", GST_TYPE_INT_RANGE, 1, G_MAXINT, "height",
                          GST_TYPE_INT_RANGE, 1, G_MAXINT, nullptr);
        if (dir == GST_PAD_SINK && w > 0)
            gst_structure_set(s, "width", G_TYPE_INT, w, nullptr);
        if (dir == GST_PAD_SINK && h > 0)
            gst_structure_set(s, "height", G_TYPE_INT, h, nullptr);
        if (gst_structure_has_field(s, "pixel-aspect-ratio"))
            gst_structure_set(s, "pixel-aspect-ratio", GST_TYPE_FRACTION_RANGE, 1, G_MAXINT,
                              G_MAXINT, 1, nullptr);
        ret = gst_caps_merge_structure_full(ret, s, f ? gst_caps_features_copy(f) : nullptr);
    }
    ret = video_memory_caps(bt, dir, ret);
    if (filter) {
        GstCaps *tmp = gst_caps_intersect_full(filter, ret, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(ret);
        ret = tmp;
    }
    GST_DEBUG_OBJECT(self, "transform caps direction=%s width=%d height=%d caps=%" GST_PTR_FORMAT
                     " result=%" GST_PTR_FORMAT, dir == GST_PAD_SINK ? "sink" : "src", w, h, caps,
                     ret);
    return ret;
}

/* Downstream refusing a set width/height ends as not-negotiated posted by the source, so the
 * setting is named here. */
static void log_refused_size(GstDxScale *self, GstCaps *in)
{
    GstBaseTransform *bt = GST_BASE_TRANSFORM(self);
    GST_OBJECT_LOCK(self);
    guint w = self->width, h = self->height;
    GST_OBJECT_UNLOCK(self);
    if ((!w && !h) || !in)
        return;
    GstCaps *tmpl = gst_pad_get_pad_template_caps(bt->sinkpad);
    GstCaps *ok = gst_caps_intersect(in, tmpl);
    gst_caps_unref(tmpl);
    if (!gst_caps_is_empty(ok)) {
        GstCaps *out = gst_dxscale_transform_caps(bt, GST_PAD_SINK, ok, nullptr);
        GstCaps *peer = gst_pad_peer_query_caps(bt->srcpad, out);
        if (gst_caps_is_empty(peer))
            GST_WARNING_OBJECT(self, "caps refused: downstream accepts no output caps width=%u "
                                     "height=%u caps=%" GST_PTR_FORMAT, w, h, out);
        gst_caps_unref(peer);
        gst_caps_unref(out);
    }
    gst_caps_unref(ok);
}

static gboolean gst_dxscale_query(GstBaseTransform *bt, GstPadDirection dir, GstQuery *q) noexcept
{
    gboolean ret = video_backend_query(bt, dir, q);
    if (ret && dir == GST_PAD_SINK && GST_QUERY_TYPE(q) == GST_QUERY_CAPS) {
        GstCaps *filter = nullptr, *res = nullptr;
        gst_query_parse_caps(q, &filter);
        gst_query_parse_caps_result(q, &res);
        if (filter && res && gst_caps_is_empty(res))
            log_refused_size(GST_DXSCALE(bt), filter);
    }
    return ret;
}

static gboolean gst_dxscale_sink_event(GstBaseTransform *bt, GstEvent *e) noexcept
{
    GstCaps *caps = nullptr;
    if (GST_EVENT_TYPE(e) == GST_EVENT_CAPS) {
        gst_event_parse_caps(e, &caps);
        gst_caps_ref(caps);
    }
    gboolean ret = GST_BASE_TRANSFORM_CLASS(gst_dxscale_parent_class)->sink_event(bt, e);
    if (caps) {
        if (!ret)
            log_refused_size(GST_DXSCALE(bt), caps);
        gst_caps_unref(caps);
    }
    return ret;
}

static gint scale_round(gint v, gint num, gint den)
{
    guint64 r = gst_util_uint64_scale_int_round(static_cast<guint64>(v), num, den);
    return static_cast<gint>(CLAMP(r, 1, G_MAXINT));
}

/* Keeps the display aspect ratio of `in`: a fixed size gets a matching PAR, a fixed PAR and one
 * fixed dimension give the other one, and with nothing fixed the input height is preferred
 * unless downstream cannot take the matching width. */
static void fixate_size(const GstStructure *in, GstStructure *out)
{
    gint from_w, from_h, from_pn = 1, from_pd = 1, dar_n, dar_d;
    if (!gst_structure_get_int(in, "width", &from_w) ||
        !gst_structure_get_int(in, "height", &from_h))
        return;
    gst_structure_get_fraction(in, "pixel-aspect-ratio", &from_pn, &from_pd);
    if (!gst_util_fraction_multiply(from_w, from_h, from_pn, from_pd, &dar_n, &dar_d))
        return;
    if (!gst_structure_has_field(out, "pixel-aspect-ratio"))
        gst_structure_set(out, "pixel-aspect-ratio", GST_TYPE_FRACTION_RANGE, 1, G_MAXINT,
                          G_MAXINT, 1, nullptr);
    const bool wfix = gst_value_is_fixed(gst_structure_get_value(out, "width"));
    const bool hfix = gst_value_is_fixed(gst_structure_get_value(out, "height"));
    const bool pfix = gst_value_is_fixed(gst_structure_get_value(out, "pixel-aspect-ratio"));
    gint w = 0, h = 0, pn, pd, rn, rd;
    if (wfix && hfix) {
        gst_structure_get_int(out, "width", &w);
        gst_structure_get_int(out, "height", &h);
        if (!pfix && gst_util_fraction_multiply(dar_n, dar_d, h, w, &pn, &pd))
            gst_structure_fixate_field_nearest_fraction(out, "pixel-aspect-ratio", pn, pd);
        return;
    }
    if (!pfix)
        gst_structure_fixate_field_nearest_fraction(out, "pixel-aspect-ratio", from_pn, from_pd);
    /* output width / height = DAR / PAR */
    if (!gst_structure_get_fraction(out, "pixel-aspect-ratio", &pn, &pd) ||
        !gst_util_fraction_multiply(dar_n, dar_d, pd, pn, &rn, &rd) || rn <= 0 || rd <= 0)
        return;
    if (wfix) {
        gst_structure_get_int(out, "width", &w);
        gst_structure_fixate_field_nearest_int(out, "height", scale_round(w, rd, rn));
        return;
    }
    if (!hfix) {
        /* input height first; when downstream cannot take the matching width, fix the width
         * nearest to it and derive the height instead */
        GstStructure *t = gst_structure_copy(out);
        gst_structure_fixate_field_nearest_int(t, "height", from_h);
        gst_structure_get_int(t, "height", &h);
        const gint want = scale_round(h, rn, rd);
        gst_structure_fixate_field_nearest_int(t, "width", want);
        gst_structure_get_int(t, "width", &w);
        gst_structure_free(t);
        if (w != want) {
            gst_structure_fixate_field_nearest_int(out, "width", want);
            gst_structure_get_int(out, "width", &w);
            gst_structure_fixate_field_nearest_int(out, "height", scale_round(w, rd, rn));
            return;
        }
        gst_structure_fixate_field_nearest_int(out, "height", from_h);
    }
    gst_structure_get_int(out, "height", &h);
    gst_structure_fixate_field_nearest_int(out, "width", scale_round(h, rn, rd));
}

/* Caps without colorimetry mean a size-dependent default (bt601 up to 576 lines, bt709 above), so the
 * output states the input's and a scale across that line keeps the YUV matrix. */
static void keep_colorimetry(GstCaps *in, GstStructure *out)
{
    GstVideoInfo info;
    if (gst_structure_has_field(out, "colorimetry") || !video_input_info(in, &info) ||
        !GST_VIDEO_INFO_IS_YUV(&info))
        return;
    gchar *c = gst_video_colorimetry_to_string(&info.colorimetry);
    if (c)
        gst_structure_set(out, "colorimetry", G_TYPE_STRING, c, nullptr);
    g_free(c);
}

static GstCaps *gst_dxscale_fixate_caps(GstBaseTransform *bt, GstPadDirection dir, GstCaps *caps,
                                        GstCaps *othercaps) noexcept
{
    othercaps = gst_caps_truncate(othercaps);
    fixate_size(gst_caps_get_structure(caps, 0), gst_caps_get_structure(othercaps, 0));
    if (dir == GST_PAD_SINK)
        keep_colorimetry(caps, gst_caps_get_structure(othercaps, 0));
    othercaps = gst_caps_fixate(othercaps);
    GST_DEBUG_OBJECT(bt, "fixated caps=%" GST_PTR_FORMAT, othercaps);
    return othercaps;
}

static gboolean gst_dxscale_set_info(GstVideoFilter *vf, GstCaps *, GstVideoInfo *in,
                                     GstCaps *, GstVideoInfo *out) noexcept
{
    GstDxScale *self = GST_DXSCALE(vf);
    GstVideoFormat fmt = GST_VIDEO_INFO_FORMAT(in);

    if (fmt != GST_VIDEO_INFO_FORMAT(out)) {
        GST_ELEMENT_ERROR(self, CORE, NEGOTIATION, ("Cannot change the video format"),
                          ("format change requested in=%s out=%s", GST_VIDEO_INFO_NAME(in),
                           GST_VIDEO_INFO_NAME(out)));
        return FALSE;
    }
    return TRUE;
}

static void gst_dxscale_before_transform(GstBaseTransform *bt, GstBuffer *buf) noexcept
{
    GST_TRACE_OBJECT(bt, "input bytes=%" G_GSIZE_FORMAT, gst_buffer_get_size(buf));
    GST_LOG_OBJECT(bt, "frame pts=%" GST_TIME_FORMAT " passthrough=%d",
                   GST_TIME_ARGS(GST_BUFFER_PTS(buf)), gst_base_transform_is_passthrough(bt));
}

/* like videoscale: metas tagged only with these get the video scale transform, so
 * dx frame meta coordinates follow the new size */
static gboolean gst_dxscale_transform_meta(GstBaseTransform *bt, GstBuffer *outbuf, GstMeta *meta,
                                           GstBuffer *inbuf) noexcept
{
    static const char *const ok[] = { GST_META_TAG_VIDEO_STR, GST_META_TAG_VIDEO_SIZE_STR,
                                      GST_META_TAG_VIDEO_ORIENTATION_STR,
                                      GST_META_TAG_VIDEO_COLORSPACE_STR, nullptr };
    const GstMetaInfo *info = meta->info;
    const gchar *const *tags = gst_meta_api_type_get_tags(info->api);
    if (!tags)
        return TRUE;
    for (; *tags; tags++)
        if (!g_strv_contains(ok, *tags))
            return FALSE;
    if (info->transform_func) {
        GstVideoFilter *vf = GST_VIDEO_FILTER(bt);
        GstVideoMetaTransform data = { &vf->in_info, &vf->out_info };
        info->transform_func(outbuf, meta, inbuf, gst_video_meta_transform_scale_get_quark(),
                             &data);
    }
    return FALSE;
}

static void gst_dxscale_class_init(GstDxScaleClass *klass)
{
    GObjectClass *gc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *bc = GST_BASE_TRANSFORM_CLASS(klass);
    GstVideoFilterClass *vc = GST_VIDEO_FILTER_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxscale_debug, "dxscale", 0, "DX-Stream video scaler");
    gc->set_property = gst_dxscale_set_property;
    gc->get_property = gst_dxscale_get_property;


    const auto flags = static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                                GST_PARAM_MUTABLE_PLAYING);
    g_object_class_install_property(
        gc, PROP_WIDTH,
        g_param_spec_uint("width", "Width",
                          "Output width (0 = from downstream caps, or from height keeping the "
                          "aspect ratio)",
                          0, 8192, 0, flags));
    g_object_class_install_property(
        gc, PROP_HEIGHT,
        g_param_spec_uint("height", "Height",
                          "Output height (0 = from downstream caps, or from width keeping the "
                          "aspect ratio)",
                          0, 8192, 0, flags));

    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
                                 gst_caps_from_string(DXS_VIDEO_IN)));
    gst_element_class_add_pad_template(
        ec, gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                                 gst_caps_from_string(DXS_VIDEO_OUT)));
    gst_element_class_set_static_metadata(ec, "DXScale", "Filter/Converter/Video/Scaler",
                                          "Scales video, rescaling DX-Stream meta coordinates",
                                          "DEEPX");

    video_backend_class(bc, PROP_BACKEND);
    bc->before_transform = gst_dxscale_before_transform;
    bc->transform_caps = gst_dxscale_transform_caps;
    bc->fixate_caps = gst_dxscale_fixate_caps;
    bc->query = gst_dxscale_query;
    bc->sink_event = gst_dxscale_sink_event;
    bc->transform_meta = gst_dxscale_transform_meta;
    vc->set_info = gst_dxscale_set_info;
}

static void gst_dxscale_init(GstDxScale *self)
{
    self->width = 0;
    self->height = 0;
    video_backend_init(GST_BASE_TRANSFORM(self));
}
