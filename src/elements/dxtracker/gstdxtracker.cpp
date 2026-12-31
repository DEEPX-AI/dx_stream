/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

/* Caps: video/x-raw(ANY) and application/x-dxvideoraw in = out; in place, buffer data untouched.
 * L1: one OC_SORT instance per stream_id, created on its first frame; FLUSH_STOP, STREAM_START
 *     and stop drop all, a wrapped STREAM_START drops its stream's instance.
 * L2: writes track_id on the frame's objects and removes objects the tracker did not output (v1);
 *     objects with a non-finite or empty box or a non-finite confidence are never tracked.
 * L3: frames with DXS_FRAME_FLAG_NOT_INFERRED only advance the tracks one frame (max-age does not
 *     count them) and get the predicted boxes of the tracks output on the last inferred frame
 *     appended, with that frame's label, confidence, inference_id and label name and
 *     DXS_OBJECT_FLAG_PREDICTED, until a track has been predicted max-predict-frames times in a
 *     row (0: never appended); their own objects stay untouched. */

#include "gstdxtracker.h"
#include <cmath>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <dxstream/dxs_c_api.h>
#include "OCSort.hpp"
#include "dxs_frame_check.h"
#include "dxs_wrap.h"

GST_DEBUG_CATEGORY_STATIC(dxtracker_debug);
#define GST_CAT_DEFAULT dxtracker_debug

#define DEFAULT_TRACKER_NAME "OC_SORT"

enum PropertyID {
    PROP_0,
    PROP_TRACKER_NAME,
    PROP_DET_THRESH,
    PROP_MAX_AGE,
    PROP_MIN_HITS,
    PROP_IOU_THRESHOLD,
    PROP_DELTA_T,
    PROP_ASSO_FUNC,
    PROP_INERTIA,
    PROP_USE_BYTE,
    PROP_MAX_PREDICT_FRAMES,
    N_PROPERTIES
};

enum AssoFunc { ASSO_IOU, ASSO_GIOU };

namespace {

struct LastObject {
    int32_t label;
    float confidence;
    uint32_t inference_id;
    std::optional<std::string> name;
    unsigned predicted = 0; /* predict-only frames since the last match */
};

struct Stream {
    std::unique_ptr<ocsort::OCSort> tracker;
    std::map<uint64_t, LastObject> last; /* by track id: objects output on the last inferred frame */
};

struct Impl {
    gchar *tracker_name = g_strdup(DEFAULT_TRACKER_NAME);
    ocsort::Params params;        /* properties; OBJECT_LOCK */
    ocsort::Params active;        /* copied at start; streaming thread */
    std::map<uint32_t, Stream> trackers; /* streaming thread */
    GstVideoInfo info;            /* set_caps; valid when has_info */
    bool has_info = false;
    gint size_warned = 0;         /* atomic, cleared on start */

    ~Impl() { g_free(tracker_name); }
};

} // namespace

struct _GstDxTracker {
    GstBaseTransform parent;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxTracker, gst_dxtracker, GST_TYPE_BASE_TRANSFORM)

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS(DXS_VIDEORAW_CAPS_STR "; video/x-raw(ANY)"));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
    "src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS(DXS_VIDEORAW_CAPS_STR "; video/x-raw(ANY)"));

static GType asso_func_get_type()
{
    static GType type = 0;
    static const GEnumValue values[] = {
        {ASSO_IOU, "IoU", "iou"},
        {ASSO_GIOU, "Generalized IoU", "giou"},
        {0, nullptr, nullptr},
    };
    if (g_once_init_enter(&type))
        g_once_init_leave(&type, g_enum_register_static("GstDxTrackerAssoFunc", values));
    return type;
}

static bool is_trackable_box(const dxs_object_t *o)
{
    return std::isfinite(o->box.x1) && std::isfinite(o->box.y1) && std::isfinite(o->box.x2) &&
           std::isfinite(o->box.y2) && std::isfinite(o->confidence) && o->box.x2 > o->box.x1 &&
           o->box.y2 > o->box.y1;
}

static void predict(GstDxTracker *self, Stream &s, dxs_frame_t *f, GstClockTime pts, unsigned max)
{
    uint32_t added = 0;
    for (const ocsort::Track &t : s.tracker->predict_only()) {
        auto it = s.last.find(t.id);
        if (it == s.last.end())
            continue;
        if (it->second.predicted >= max) {
            s.last.erase(it);
            continue;
        }
        it->second.predicted++;
        if (!t.box.allFinite())
            continue;
        dxs_object_t *o = dxs_frame_add_object(f);
        if (!o)
            continue;
        o->box = {t.box(0), t.box(1), t.box(2), t.box(3)};
        o->track_id = t.id;
        o->label = it->second.label;
        o->confidence = it->second.confidence;
        o->inference_id = it->second.inference_id;
        o->flags |= DXS_OBJECT_FLAG_PREDICTED;
        if (it->second.name)
            dxs_object_set_label_name(o, it->second.name->c_str());
        added++;
    }
    GST_LOG_OBJECT(self, "frame predicted: not inferred stream=%u pts=%" GST_TIME_FORMAT
                   " tracks=%u", f->stream_id, GST_TIME_ARGS(pts), added);
}

static void track(GstDxTracker *self, dxs_frame_t *f, GstClockTime pts)
{
    Impl *p = self->impl;
    const gint64 t0 = g_get_monotonic_time();
    Stream &s = p->trackers[f->stream_id];
    if (!s.tracker) {
        GST_INFO_OBJECT(self, "tracker created stream=%u", f->stream_id);
        s.tracker = std::make_unique<ocsort::OCSort>(p->active);
    }
    ocsort::OCSort *trk = s.tracker.get();
    if (f->flags & DXS_FRAME_FLAG_NOT_INFERRED) {
        predict(self, s, f, pts, p->active.max_predict_frames);
        return;
    }

    /* Empty frames still update so unmatched tracks age out (v1 skipped them). */
    const uint32_t n = dxs_frame_get_num_objects(f);
    std::vector<dxs_object_t *> objs(n);
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++) {
        dxs_object_t *o = objs[i] = dxs_frame_get_object(f, i);
        m += is_trackable_box(o);
    }
    if (m < n)
        GST_LOG_OBJECT(self, "objects skipped: non-finite or empty box stream=%u count=%u",
                       f->stream_id, n - m);
    Eigen::MatrixXf dets(m, 7);
    for (uint32_t i = 0, r = 0; i < n; i++) {
        const dxs_object_t *o = objs[i];
        if (is_trackable_box(o))
            dets.row(r++) << o->box.x1, o->box.y1, o->box.x2, o->box.y2, o->confidence,
                static_cast<float>(o->label), static_cast<float>(i);
    }

    GST_TRACE_OBJECT(self, "match run stream=%u detections=%u", f->stream_id, m);
    const std::vector<ocsort::Track> out = trk->update(dets);
    if (!trk->match_error().empty())
        GST_WARNING_OBJECT(self, "matching failed: %s stream=%u objects=%u",
                           trk->match_error().c_str(), f->stream_id, m);
    s.last.clear();
    for (const ocsort::Track &t : out) {
        const int64_t idx = t.index;
        if (idx < 0 || idx >= n) {
            GST_WARNING_OBJECT(self, "track dropped: invalid object index index=%" G_GINT64_FORMAT
                               " stream=%u", idx, f->stream_id);
            continue;
        }
        dxs_object_t *o = objs[idx];
        o->track_id = t.id;
        o->flags &= ~DXS_OBJECT_FLAG_PREDICTED;
        const char *name = dxs_object_get_label_name(o);
        s.last[t.id] = {o->label, o->confidence, o->inference_id,
                        name ? std::optional<std::string>(name) : std::nullopt};
        GST_TRACE_OBJECT(self, "object matched index=%" G_GINT64_FORMAT " track=%" G_GUINT64_FORMAT
                         " label=%d", idx, objs[idx]->track_id, objs[idx]->label);
    }
    uint32_t removed = 0;
    for (dxs_object_t *o : objs)
        if (o->track_id == DXS_TRACK_ID_NONE) {
            dxs_frame_remove_object(f, o);
            removed++;
        }
    GST_LOG_OBJECT(self, "frame tracked stream=%u pts=%" GST_TIME_FORMAT
                   " objects=%u tracks=%zu removed=%u took=%.1fms", f->stream_id,
                   GST_TIME_ARGS(pts), n, out.size(), removed,
                   (g_get_monotonic_time() - t0) / 1000.0);
}

static gboolean dxtracker_set_caps(GstBaseTransform *trans, GstCaps *incaps,
                                   GstCaps *outcaps) noexcept
{
    (void)outcaps;
    Impl *p = GST_DXTRACKER(trans)->impl;
    p->has_info = dxs::frame_check_info(incaps, &p->info);
    GST_DEBUG_OBJECT(trans, "caps set size_check=%d caps=%" GST_PTR_FORMAT, p->has_info, incaps);
    return TRUE;
}

static GstFlowReturn dxtracker_transform_ip(GstBaseTransform *trans, GstBuffer *buf) noexcept
{
    GstDxTracker *self = GST_DXTRACKER(trans);
    if (self->impl->has_info)
        DXS_CHECK_FRAME_SIZE(self, &self->impl->size_warned, &self->impl->info, buf);
    dxs_frame_t *f = dxs_buffer_get_frame_meta(buf);
    if (!f) {
        GST_LOG_OBJECT(self, "frame not tracked: no frame meta pts=%" GST_TIME_FORMAT,
                       GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_OK;
    }
    try {
        track(self, f, GST_BUFFER_PTS(buf));
    } catch (const std::exception &e) {
        GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Tracking a frame failed"),
                          ("tracker exception stream=%u what=%s", f->stream_id, e.what()));
        return GST_FLOW_ERROR;
    } catch (...) {
        GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Tracking a frame failed"),
                          ("tracker exception stream=%u what=unknown", f->stream_id));
        return GST_FLOW_ERROR;
    }
    return GST_FLOW_OK;
}

static gboolean dxtracker_start(GstBaseTransform *trans) noexcept
{
    GstDxTracker *self = GST_DXTRACKER(trans);
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    const bool known = p->tracker_name && strcmp(p->tracker_name, DEFAULT_TRACKER_NAME) == 0;
    gchar *name = g_strdup(p->tracker_name);
    p->active = p->params;
    GST_OBJECT_UNLOCK(self);
    if (!known) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS,
                          ("Unknown tracker algorithm '%s'", name ? name : "(null)"),
                          ("tracker-name refused value='%s' supported=" DEFAULT_TRACKER_NAME,
                           name ? name : "(null)"));
        g_free(name);
        return FALSE;
    }
    const ocsort::Params &a = p->active;
    GST_DEBUG_OBJECT(self, "start tracker=%s det_thresh=%.2f max_age=%d min_hits=%d iou_threshold=%.2f"
                     " delta_t=%d asso_func=%s inertia=%.2f use_byte=%d max_predict_frames=%u", name,
                     a.det_thresh,
                     a.max_age, a.min_hits, a.iou_threshold, a.delta_t, a.use_giou ? "giou" : "iou",
                     a.inertia, a.use_byte, a.max_predict_frames);
    g_free(name);
    p->trackers.clear();
    p->has_info = false;
    g_atomic_int_set(&p->size_warned, 0);
    return TRUE;
}

static gboolean dxtracker_stop(GstBaseTransform *trans) noexcept
{
    GST_DEBUG_OBJECT(trans, "stop streams=%zu", GST_DXTRACKER(trans)->impl->trackers.size());
    GST_DXTRACKER(trans)->impl->trackers.clear();
    return TRUE;
}

static gboolean dxtracker_sink_event(GstBaseTransform *trans, GstEvent *event) noexcept
{
    GstDxTracker *self = GST_DXTRACKER(trans);
    auto &trackers = self->impl->trackers;
    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_FLUSH_STOP:
    case GST_EVENT_STREAM_START:
        GST_DEBUG_OBJECT(self, "trackers reset event=%s streams=%zu", GST_EVENT_TYPE_NAME(event),
                         trackers.size());
        trackers.clear();
        break;
    case GST_EVENT_CUSTOM_DOWNSTREAM:
        if (dxs_event_is_wrapped(event)) {
            gint sid = -1;
            GstEvent *inner = dxs_event_unwrap(gst_event_ref(event), &sid);
            if (inner && GST_EVENT_TYPE(inner) == GST_EVENT_STREAM_START && sid >= 0 &&
                trackers.erase(static_cast<uint32_t>(sid)))
                GST_DEBUG_OBJECT(self, "tracker reset: stream restarted stream=%d", sid);
            if (inner)
                gst_event_unref(inner);
        }
        break;
    default:
        break;
    }
    return GST_BASE_TRANSFORM_CLASS(gst_dxtracker_parent_class)->sink_event(trans, event);
}

static gboolean dxtracker_propose_allocation(GstBaseTransform *trans, GstQuery *decide_query,
                                             GstQuery *query) noexcept
{
    gboolean ret = GST_BASE_TRANSFORM_CLASS(gst_dxtracker_parent_class)
                       ->propose_allocation(trans, decide_query, query);
    GstCaps *caps = nullptr;
    gst_query_parse_allocation(query, &caps, nullptr);
    if (caps && dxs_caps_is_videoraw(caps) &&
        !gst_query_find_allocation_meta(query, DXS_FRAME_META_API_TYPE, nullptr))
        gst_query_add_allocation_meta(query, DXS_FRAME_META_API_TYPE, nullptr);
    return ret;
}

static void dxtracker_set_property(GObject *obj, guint id, const GValue *v,
                                   GParamSpec *ps) noexcept
{
    GstDxTracker *self = GST_DXTRACKER(obj);
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    switch (id) {
    case PROP_TRACKER_NAME:
        g_free(p->tracker_name);
        p->tracker_name = g_value_dup_string(v);
        break;
    case PROP_DET_THRESH: p->params.det_thresh = g_value_get_float(v); break;
    case PROP_MAX_AGE: p->params.max_age = g_value_get_int(v); break;
    case PROP_MIN_HITS: p->params.min_hits = g_value_get_int(v); break;
    case PROP_IOU_THRESHOLD: p->params.iou_threshold = g_value_get_float(v); break;
    case PROP_DELTA_T: p->params.delta_t = g_value_get_int(v); break;
    case PROP_ASSO_FUNC: p->params.use_giou = g_value_get_enum(v) == ASSO_GIOU; break;
    case PROP_INERTIA: p->params.inertia = g_value_get_float(v); break;
    case PROP_USE_BYTE: p->params.use_byte = g_value_get_boolean(v); break;
    case PROP_MAX_PREDICT_FRAMES: p->params.max_predict_frames = g_value_get_uint(v); break;
    default:
        GST_OBJECT_UNLOCK(self);
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GST_OBJECT_UNLOCK(self);
    if (gst_debug_category_get_threshold(dxtracker_debug) >= GST_LEVEL_DEBUG) {
        gchar *val = g_strdup_value_contents(v);
        GST_DEBUG_OBJECT(self, "property set %s=%s", ps->name, val);
        g_free(val);
    }
}

static void dxtracker_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    GstDxTracker *self = GST_DXTRACKER(obj);
    const Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    switch (id) {
    case PROP_TRACKER_NAME: g_value_set_string(v, p->tracker_name); break;
    case PROP_DET_THRESH: g_value_set_float(v, p->params.det_thresh); break;
    case PROP_MAX_AGE: g_value_set_int(v, p->params.max_age); break;
    case PROP_MIN_HITS: g_value_set_int(v, p->params.min_hits); break;
    case PROP_IOU_THRESHOLD: g_value_set_float(v, p->params.iou_threshold); break;
    case PROP_DELTA_T: g_value_set_int(v, p->params.delta_t); break;
    case PROP_ASSO_FUNC: g_value_set_enum(v, p->params.use_giou ? ASSO_GIOU : ASSO_IOU); break;
    case PROP_INERTIA: g_value_set_float(v, p->params.inertia); break;
    case PROP_USE_BYTE: g_value_set_boolean(v, p->params.use_byte); break;
    case PROP_MAX_PREDICT_FRAMES: g_value_set_uint(v, p->params.max_predict_frames); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
    GST_OBJECT_UNLOCK(self);
}

static void dxtracker_finalize(GObject *obj) noexcept
{
    delete GST_DXTRACKER(obj)->impl;
    G_OBJECT_CLASS(gst_dxtracker_parent_class)->finalize(obj);
}

static void gst_dxtracker_init(GstDxTracker *self)
{
    self->impl = new Impl();
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), TRUE);
}

#define PFLAGS \
    static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY)

static void gst_dxtracker_class_init(GstDxTrackerClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *bc = GST_BASE_TRANSFORM_CLASS(klass);
    GST_DEBUG_CATEGORY_INIT(dxtracker_debug, "dxtracker", 0, "DX-Stream object tracker");

    oc->set_property = dxtracker_set_property;
    oc->get_property = dxtracker_get_property;
    oc->finalize = dxtracker_finalize;

    const ocsort::Params d;
    GParamSpec *props[N_PROPERTIES] = {};
    props[PROP_TRACKER_NAME] = g_param_spec_string(
        "tracker-name", "Tracker name", "Tracking algorithm (only OC_SORT)", DEFAULT_TRACKER_NAME,
        PFLAGS);
    props[PROP_DET_THRESH] = g_param_spec_float(
        "det-thresh", "Detection threshold",
        "Objects scoring at or above this start and update tracks", 0.0f, 1.0f, d.det_thresh, PFLAGS);
    props[PROP_MAX_AGE] = g_param_spec_int(
        "max-age", "Max age", "Frames a track survives without a matching object", 0, G_MAXINT,
        d.max_age, PFLAGS);
    props[PROP_MIN_HITS] = g_param_spec_int(
        "min-hits", "Min hits", "Consecutive matches before a track is reported", 0, G_MAXINT,
        d.min_hits, PFLAGS);
    props[PROP_IOU_THRESHOLD] = g_param_spec_float(
        "iou-threshold", "IoU threshold", "Minimum overlap to associate an object with a track",
        0.0f, 1.0f, d.iou_threshold, PFLAGS);
    props[PROP_DELTA_T] = g_param_spec_int(
        "delta-t", "Delta t", "Frames back used to estimate track direction", 0, G_MAXINT,
        d.delta_t, PFLAGS);
    props[PROP_ASSO_FUNC] = g_param_spec_enum(
        "asso-func", "Association function", "Overlap metric for association",
        asso_func_get_type(), ASSO_IOU, PFLAGS);
    props[PROP_INERTIA] = g_param_spec_float(
        "inertia", "Inertia", "Weight of the direction consistency cost", 0.0f, G_MAXFLOAT,
        d.inertia, PFLAGS);
    props[PROP_USE_BYTE] = g_param_spec_boolean(
        "use-byte", "Use BYTE", "Also associate low-score objects (0.1 < score < det-thresh)",
        d.use_byte, PFLAGS);
    props[PROP_MAX_PREDICT_FRAMES] = g_param_spec_uint(
        "max-predict-frames", "Max predict frames",
        "Not-inferred frames in a row a track's predicted box is attached after its last match "
        "(0: never)", 0, G_MAXUINT, d.max_predict_frames, PFLAGS);
    g_object_class_install_properties(oc, N_PROPERTIES, props);

    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_add_static_pad_template(ec, &src_template);
    gst_element_class_set_static_metadata(ec, "DXTracker", "Filter/Video",
                                          "Multi-object tracking (OC_SORT)", "DEEPX");

    bc->start = GST_DEBUG_FUNCPTR(dxtracker_start);
    bc->stop = GST_DEBUG_FUNCPTR(dxtracker_stop);
    bc->sink_event = GST_DEBUG_FUNCPTR(dxtracker_sink_event);
    bc->set_caps = GST_DEBUG_FUNCPTR(dxtracker_set_caps);
    bc->transform_ip = GST_DEBUG_FUNCPTR(dxtracker_transform_ip);
    bc->propose_allocation = GST_DEBUG_FUNCPTR(dxtracker_propose_allocation);
}
