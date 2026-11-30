/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#include "gst-dxrate.hpp"
#include "./../metadata/gst-dxframemeta.hpp"
#include "utils.hpp"
#include <array>
#include <map>

#define GST_DXRATE_SCALED_TIME(self, count)                                    \
    gst_util_uint64_scale(count, GST_SECOND, self->_framerate)

#define DEFAULT_THROTTLE FALSE

enum class PropertyID { PROP_0, PROP_THROTTLE, PROP_FRAMERATE, N_PROPERTIES };

GST_DEBUG_CATEGORY_STATIC(gst_dxrate_debug_category);
#define GST_CAT_DEFAULT gst_dxrate_debug_category

#define THROTTLE_DELAY_RATIO (0.999)

// Upper bound on duplicates emitted when draining up to a segment boundary.
constexpr guint kMaxDrainDuplicates = 25;

static inline guint64 time_distance(GstClockTime a, GstClockTime b) {
    return a > b ? a - b : b - a;
}

// Per-stream rate engine state. One instance per DXFrameMeta._stream_id (or
// stream_id=0 in NORMAL_MODE). All timing fields previously element-global.
struct RateStreamState {
    GstBuffer *held_buf = nullptr;
    GstSegment segment;
    guint64 out_frame_count = 0;
    guint64 base_ts = 0;
    guint64 held_ts = 0;
    guint64 next_ts = GST_CLOCK_TIME_NONE;
    guint64 last_ts = GST_CLOCK_TIME_NONE;

    RateStreamState() { gst_segment_init(&segment, GST_FORMAT_TIME); }
    ~RateStreamState() {
        if (held_buf) gst_buffer_unref(held_buf);
    }

    RateStreamState(const RateStreamState&) = delete;
    RateStreamState& operator=(const RateStreamState&) = delete;

    RateStreamState(RateStreamState&& o) noexcept
        : held_buf(o.held_buf), segment(o.segment),
          out_frame_count(o.out_frame_count), base_ts(o.base_ts),
          held_ts(o.held_ts), next_ts(o.next_ts), last_ts(o.last_ts) {
        o.held_buf = nullptr;
    }
    RateStreamState& operator=(RateStreamState&& o) noexcept {
        if (this != &o) {
            if (held_buf) gst_buffer_unref(held_buf);
            held_buf = o.held_buf;  o.held_buf = nullptr;
            segment = o.segment;
            out_frame_count = o.out_frame_count;
            base_ts = o.base_ts;
            held_ts = o.held_ts;
            next_ts = o.next_ts;
            last_ts = o.last_ts;
        }
        return *this;
    }
};

using RateStreamMap = std::map<int, RateStreamState>;

static inline RateStreamMap &streams_map(GstDxRate *self) {
    return *reinterpret_cast<RateStreamMap *>(self->_streams);
}

static inline RateStreamState &get_state(GstDxRate *self, int stream_id) {
    return streams_map(self)[stream_id];
}

static int buffer_stream_id(GstBuffer *buf) {
    if (!buf) return 0;
    DXFrameMeta *fm = dx_get_frame_meta(buf);
    if (fm && fm->_stream_id >= 0 && fm->_stream_id < DX_MAX_STREAMS)
        return fm->_stream_id;
    return 0;
}

static GstFlowReturn gst_dxrate_transform_ip(GstBaseTransform *trans,
                                             GstBuffer *buf);
static void hold_frame(RateStreamState &st, GstBuffer *buffer,
                       GstClockTime ts);
static GstFlowReturn emit_held_frame(GstDxRate *self, RateStreamState &st,
                                     gboolean duplicate);
static gboolean gst_dxrate_validate_and_get_timestamp(GstDxRate *self,
                                                       RateStreamState &st,
                                                       GstBuffer *buf,
                                                       GstClockTime *out_intime);
static void gst_dxrate_handle_first_buffer(GstDxRate *self, RateStreamState &st,
                                           GstBuffer *buf, GstClockTime intime,
                                           GstClockTime in_ts);
static GstFlowReturn gst_dxrate_process_buffer(GstDxRate *self,
                                                RateStreamState &st,
                                                GstBuffer *buf,
                                                GstClockTime intime);

static gboolean gst_dxrate_start(GstBaseTransform *trans);
static gboolean gst_dxrate_stop(GstBaseTransform *trans);
static gboolean gst_dxrate_sink_event(GstBaseTransform *trans, GstEvent *event);
static gboolean gst_dxrate_query(GstBaseTransform *trans, GstPadDirection direction,
                                 GstQuery *query);
static gboolean gst_dxrate_propose_allocation(GstBaseTransform *trans,
                                              GstQuery *decide_query,
                                              GstQuery *query);

G_DEFINE_TYPE(GstDxRate, gst_dxrate, GST_TYPE_BASE_TRANSFORM);

static GstElementClass *parent_class = nullptr;  // NOSONAR - GStreamer standard pattern with G_DEFINE_TYPE macro

static void dxrate_set_property(GObject *object, guint property_id,
                                const GValue *value, GParamSpec *pspec) {
    GstDxRate *self = GST_DXRATE(object);

    GST_OBJECT_LOCK(self);

    switch (property_id) {
    case static_cast<guint>(PropertyID::PROP_THROTTLE):
        self->_throttle = g_value_get_boolean(value);
        break;
    case static_cast<guint>(PropertyID::PROP_FRAMERATE):
        self->_framerate = g_value_get_uint(value);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
        break;
    }

    GST_OBJECT_UNLOCK(self);
}

static void dxrate_get_property(GObject *object, guint property_id,
                                GValue *value, GParamSpec *pspec) {
    GstDxRate *self = GST_DXRATE(object);

    GST_OBJECT_LOCK(self);

    switch (property_id) {
    case static_cast<guint>(PropertyID::PROP_THROTTLE):
        g_value_set_boolean(value, self->_throttle);
        break;
    case static_cast<guint>(PropertyID::PROP_FRAMERATE):
        g_value_set_uint(value, self->_framerate);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, property_id, pspec);
        break;
    }

    GST_OBJECT_UNLOCK(self);
}

static void gst_dxrate_send_qos_throttle(GstDxRate *self,
                                         GstClockTime timestamp) {
    GstPad *sinkpad = GST_BASE_TRANSFORM_SINK_PAD(&self->_parent_instance);
    GstClockTimeDiff delay;
    GstEvent *event;

    delay = GST_DXRATE_SCALED_TIME(self, 1);
    delay = (GstClockTimeDiff)(((gdouble)delay) * THROTTLE_DELAY_RATIO);

    event = gst_event_new_qos(GST_QOS_TYPE_THROTTLE, 0.9, delay, timestamp);

    gst_pad_push_event(sinkpad, event);
}

static GstStateChangeReturn dxrate_change_state(GstElement *element,
                                                GstStateChange transition) {
    GstDxRate *self = GST_DXRATE(element);
    const gchar *transition_name = gst_state_change_get_name(transition);
    GST_DEBUG_OBJECT(self, "State transition: %s", transition_name);
    GstStateChangeReturn result =
        GST_ELEMENT_CLASS(parent_class)->change_state(element, transition);
    GST_DEBUG_OBJECT(self, "State change completed: %s",
                     gst_element_state_change_return_get_name(result));
    return result;
}

static void dxrate_finalize(GObject *object) {
    GstDxRate *self = GST_DXRATE(object);
    if (self->_streams) {
        delete reinterpret_cast<RateStreamMap *>(self->_streams);
        self->_streams = nullptr;
    }
    G_OBJECT_CLASS(parent_class)->finalize(object);
}

static void gst_dxrate_class_init(GstDxRateClass *klass) {
    GST_DEBUG_CATEGORY_INIT(gst_dxrate_debug_category, "dxrate", 0,
                            "DXRate plugin");

    auto *gobject_class = G_OBJECT_CLASS(klass);
    gobject_class->set_property = dxrate_set_property;
    gobject_class->get_property = dxrate_get_property;
    gobject_class->finalize = dxrate_finalize;

    static std::array<GParamSpec*, static_cast<int>(PropertyID::N_PROPERTIES)> obj_properties = {
        nullptr,
    };

    obj_properties[static_cast<guint>(PropertyID::PROP_THROTTLE)] =
        g_param_spec_boolean("throttle", "Throttle",
                             "Send Throttle type QoS events to upstream "
                             "Determines whether to send Throttle QoS Events "
                             "upstream on frame drops. ",
                             DEFAULT_THROTTLE, G_PARAM_READWRITE);

    obj_properties[static_cast<guint>(PropertyID::PROP_FRAMERATE)] = g_param_spec_uint(
        "framerate", "Framerate",
        "Sets the target framerate (FPS). This property must be configured. ",
        0, 10000, 0, G_PARAM_READWRITE);

    g_object_class_install_properties(gobject_class, static_cast<guint>(PropertyID::N_PROPERTIES),
                                      obj_properties.data());

    parent_class = GST_ELEMENT_CLASS(g_type_class_peek_parent(klass));

    auto *element_class = GST_ELEMENT_CLASS(klass);

    gst_element_class_set_static_metadata(
        element_class, "DXRate", "Generic",
        "control a frame rate of tensor streams in the pipeline",
        "Yongjun Song <yjsong@deepx.ai>");

    gst_element_class_add_pad_template(
        GST_ELEMENT_CLASS(klass),
        gst_pad_template_new("src", GST_PAD_SRC, GST_PAD_ALWAYS,
                             gst_caps_from_string(DX_VIDEORAW_CAPS_STR
                                                  "; video/x-raw")));
    gst_element_class_add_pad_template(
        GST_ELEMENT_CLASS(klass),
        gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
                             gst_caps_from_string(DX_VIDEORAW_CAPS_STR
                                                  "; video/x-raw")));

    element_class->change_state = dxrate_change_state;

    auto *base_transform_class =
        GST_BASE_TRANSFORM_CLASS(klass);
    base_transform_class->transform_ip =
        GST_DEBUG_FUNCPTR(gst_dxrate_transform_ip);
    base_transform_class->sink_event = GST_DEBUG_FUNCPTR(gst_dxrate_sink_event);
    base_transform_class->start = GST_DEBUG_FUNCPTR(gst_dxrate_start);
    base_transform_class->stop = GST_DEBUG_FUNCPTR(gst_dxrate_stop);
    base_transform_class->query = GST_DEBUG_FUNCPTR(gst_dxrate_query);
    base_transform_class->propose_allocation =
        GST_DEBUG_FUNCPTR(gst_dxrate_propose_allocation);
}

static GstFlowReturn gst_dxrate_push_buffer(GstDxRate *self,
                                            RateStreamState &st,
                                            GstBuffer *outbuf,
                                            gboolean duplicate) {
    const GstClockTime slot_ts = st.next_ts;
    const guint64 seq = self->_out++;
    ++st.out_frame_count;

    if (self->_framerate) {
        const GstClockTime origin =
            st.segment.base + st.segment.start + st.base_ts;
        st.next_ts = origin + GST_DXRATE_SCALED_TIME(self, st.out_frame_count);
        GST_BUFFER_DURATION(outbuf) = st.next_ts - slot_ts;
    } else {
        const GstClockTime pts = GST_BUFFER_PTS(outbuf);
        const GstClockTime dur = GST_BUFFER_DURATION(outbuf);
        if (!GST_CLOCK_TIME_IS_VALID(pts) || !GST_CLOCK_TIME_IS_VALID(dur) ||
            dur == 0) {
            GST_ELEMENT_ERROR(self, STREAM, FORMAT,
                              ("Buffer has invalid PTS or duration in passthrough mode"), (NULL));
            gst_buffer_unref(outbuf);
            return GST_FLOW_ERROR;
        }
        st.next_ts = pts + dur;
    }

    GST_BUFFER_PTS(outbuf) = slot_ts - st.segment.base;
    GST_BUFFER_OFFSET(outbuf) = seq;
    GST_BUFFER_OFFSET_END(outbuf) = seq + 1;
    GST_BUFFER_FLAG_UNSET(outbuf, static_cast<GstBufferFlags>(
                                      GST_BUFFER_FLAG_DISCONT | GST_BUFFER_FLAG_GAP));
    if (duplicate)
        GST_BUFFER_FLAG_SET(outbuf, GST_BUFFER_FLAG_GAP);

    return gst_pad_push(GST_BASE_TRANSFORM_SRC_PAD(self), outbuf);
}

static GstFlowReturn emit_held_frame(GstDxRate *self, RateStreamState &st,
                                     gboolean duplicate) {
    if (!st.held_buf)
        return GST_FLOW_OK;
    return gst_dxrate_push_buffer(self, st, gst_buffer_copy_deep(st.held_buf),
                                  duplicate);
}

static void hold_frame(RateStreamState &st, GstBuffer *buffer,
                       GstClockTime ts) {
    gst_buffer_replace(&st.held_buf, buffer);
    st.held_ts = ts;
}

static void gst_dxrate_reset_state(GstDxRate *self, RateStreamState &st) {
    st.out_frame_count = 0;
    st.base_ts = 0;
    st.next_ts = GST_CLOCK_TIME_NONE;
    st.last_ts = GST_CLOCK_TIME_NONE;
    hold_frame(st, nullptr, 0);
}

static void gst_dxrate_reset_all(GstDxRate *self) {
    self->_out = 0;
    if (self->_streams) {
        for (auto &kv : streams_map(self)) {
            gst_dxrate_reset_state(self, kv.second);
        }
        streams_map(self).clear();
    }
}

static void gst_dxrate_init(GstDxRate *self) {
    self->_streams = new RateStreamMap();
    self->_out = 0;
    self->_throttle = false;
    self->_framerate = 0;
}

// Emits the held frame once, then duplicates it until next_ts reaches limit.
static gboolean drain_held_frame(GstDxRate *self, RateStreamState &st,
                                 GstClockTime limit) {
    for (guint emitted = 0; emitted <= kMaxDrainDuplicates; ++emitted) {
        const bool before_limit = GST_CLOCK_TIME_IS_VALID(limit) &&
                                  GST_CLOCK_TIME_IS_VALID(st.next_ts) &&
                                  st.next_ts - st.segment.base < limit;
        if (emitted > 0 && !before_limit)
            break;
        if (emit_held_frame(self, st, emitted > 0) != GST_FLOW_OK)
            return FALSE;
    }
    return TRUE;
}

// Apply a SEGMENT to the given stream's state.
static void apply_segment(GstDxRate *self, RateStreamState &st,
                          const GstSegment &segment) {
    if (st.held_buf) {
        drain_held_frame(self, st, st.segment.stop);
        hold_frame(st, nullptr, 0);
    }
    st.base_ts = 0;
    st.out_frame_count = 0;
    st.next_ts = GST_CLOCK_TIME_NONE;
    gst_segment_copy_into(&segment, &st.segment);
}

static gboolean gst_dxrate_sink_event(GstBaseTransform *trans,
                                      GstEvent *event) {
    GstDxRate *self = GST_DXRATE(trans);

    // L2 wrapped SEGMENT (CUSTOM_DOWNSTREAM, Part C.5): unwrap and apply to
    // the per-stream state of the wrapped stream_id. The wrapped event itself
    // is still forwarded by the BaseTransform parent class.
    if (dx_event_is_wrapped_downstream(event)) {
        gint sid = -1;
        GstEvent *inner = dx_event_peek_inner(event, &sid);
        if (inner && GST_EVENT_TYPE(inner) == GST_EVENT_SEGMENT) {
            GstSegment segment;
            gst_event_copy_segment(inner, &segment);
            if (segment.format == GST_FORMAT_TIME) {
                int stream_id = (sid >= 0) ? sid : 0;
                apply_segment(self, get_state(self, stream_id), segment);
                // NOTE: multi-stream domain mode — last arriving stream's
                // segment wins for trans->segment. Per-stream timing uses
                // RateStreamState::segment, so this only affects BaseTransform
                // internals (clip/QoS). Acceptable when streams share the
                // same segment base, which is the common case.
                gst_segment_copy_into(&segment, &trans->segment);
            }
        }
        return GST_BASE_TRANSFORM_CLASS(parent_class)->sink_event(trans, event);
    }

    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_SEGMENT: {
        GstSegment segment;
        gint seqnum;

        gst_event_copy_segment(event, &segment);
        if (segment.format != GST_FORMAT_TIME) {
            GST_WARNING_OBJECT(self, "Non-TIME segment, forwarding as-is");
            break;
        }

        // Raw SEGMENT (NORMAL_MODE or domain L1A): apply to stream_id=0 as
        // default. Per-stream wrapped SEGMENT (above) handles DOMAIN_MODE.
        apply_segment(self, get_state(self, 0), segment);

        seqnum = gst_event_get_seqnum(event);
        gst_event_unref(event);
        event = gst_event_new_segment(&segment);
        gst_event_set_seqnum(event, seqnum);

        break;
    }
    case GST_EVENT_SEGMENT_DONE:
    case GST_EVENT_EOS: {
        for (auto &kv : streams_map(self)) {
            RateStreamState &st = kv.second;
            if (!st.held_buf)
                continue;
            // Without a segment stop, pad the stream by one held-frame duration.
            GstClockTime limit = st.segment.stop;
            if (!GST_CLOCK_TIME_IS_VALID(limit) &&
                GST_BUFFER_DURATION_IS_VALID(st.held_buf))
                limit = st.next_ts + GST_BUFFER_DURATION(st.held_buf);
            drain_held_frame(self, st, limit);
        }
        break;
    }
    case GST_EVENT_FLUSH_STOP:
        gst_dxrate_reset_all(self);
        break;
    case GST_EVENT_GAP:
        break;
    default:
        break;
    }

    return GST_BASE_TRANSFORM_CLASS(parent_class)->sink_event(trans, event);
}

static gboolean gst_dxrate_start(GstBaseTransform *trans) {
    GST_DEBUG_OBJECT(trans, "start");
    GstDxRate *self = GST_DXRATE(trans);

    if (self->_framerate == 0) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS,
                          ("[dxrate] framerate property must be set to a non-zero value. "
                           "Example: dxrate framerate=30"),
                          (NULL));
        return FALSE;
    }

    gst_dxrate_reset_all(self);
    return TRUE;
}

static gboolean gst_dxrate_stop(GstBaseTransform *trans) {
    GST_DEBUG_OBJECT(trans, "stop");
    GstDxRate *self = GST_DXRATE(trans);
    gst_dxrate_reset_all(self);
    return TRUE;
}

static gboolean gst_dxrate_validate_and_get_timestamp(GstDxRate *self,
                                                       RateStreamState &st,
                                                       GstBuffer *buf,
                                                       GstClockTime *out_intime) {
    // A buffer without PTS takes the expected end time of the previous one.
    GstClockTime pts = GST_BUFFER_PTS(buf);
    if (!GST_CLOCK_TIME_IS_VALID(pts))
        pts = st.last_ts;
    if (G_UNLIKELY(!GST_CLOCK_TIME_IS_VALID(pts))) {
        GST_WARNING_OBJECT(self, "Discarding buffer with invalid timestamp");
        return FALSE;
    }

    const GstClockTime dur = GST_BUFFER_DURATION(buf);
    st.last_ts = GST_CLOCK_TIME_IS_VALID(dur) ? pts + dur : pts;
    *out_intime = st.segment.base + pts;
    return TRUE;
}

static void gst_dxrate_handle_first_buffer(GstDxRate *self, RateStreamState &st,
                                           GstBuffer *buf, GstClockTime intime,
                                           GstClockTime in_ts) {
    hold_frame(st, buf, intime);
    if (GST_CLOCK_TIME_IS_VALID(st.next_ts))
        return;
    st.out_frame_count = 0;
    st.base_ts = in_ts - st.segment.start;
    st.next_ts = intime;
}

static GstFlowReturn gst_dxrate_process_buffer(GstDxRate *self,
                                                RateStreamState &st,
                                                GstBuffer *buf,
                                                GstClockTime intime) {
    const GstClockTime held_ts = st.held_ts;

    if (intime < held_ts)
        return GST_BASE_TRANSFORM_FLOW_DROPPED;

    if (!GST_BUFFER_DURATION_IS_VALID(st.held_buf))
        GST_BUFFER_DURATION(st.held_buf) = intime - held_ts;

    // Emit the held frame for every output slot it is at least as close to
    // as the incoming frame; a tie emits once and hands over to the new frame.
    guint emitted = 0;
    for (;;) {
        const guint64 held_dist = time_distance(held_ts, st.next_ts);
        const guint64 in_dist = time_distance(intime, st.next_ts);
        if (held_dist > in_dist)
            break;

        ++emitted;
        GstFlowReturn r = emit_held_frame(self, st, emitted > 1);
        if (r != GST_FLOW_OK)
            return r;

        if (held_dist == in_dist)
            break;
    }

    if (emitted == 0 && self->_throttle) {
        gst_dxrate_send_qos_throttle(self, intime);
    }

    hold_frame(st, buf, intime);
    return GST_BASE_TRANSFORM_FLOW_DROPPED;
}

static GstFlowReturn gst_dxrate_transform_ip(GstBaseTransform *trans,
                                             GstBuffer *buf) {
    GstDxRate *self = GST_DXRATE(trans);

    GST_LOG_OBJECT(self, "Processing buffer: pts=%" GST_TIME_FORMAT,
                     GST_TIME_ARGS(GST_BUFFER_PTS(buf)));

    if (self->_framerate == 0) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS,
                          ("[dxrate] framerate property must be set to a non-zero value. "
                           "Example: dxrate framerate=30"),
                          (NULL));
        return GST_FLOW_ERROR;
    }

    int stream_id = buffer_stream_id(buf);
    RateStreamState &st = get_state(self, stream_id);

    if (G_UNLIKELY(st.segment.rate < 0.0)) {
        GST_ERROR_OBJECT(self, "Unsupported reverse playback");
        return GST_FLOW_ERROR;
    }

    GstClockTime intime;
    if (!gst_dxrate_validate_and_get_timestamp(self, st, buf, &intime)) {
        GST_DEBUG_OBJECT(self, "Dropping buffer: invalid timestamp");
        return GST_BASE_TRANSFORM_FLOW_DROPPED;
    }

    GstClockTime in_ts = GST_BUFFER_TIMESTAMP(buf);

    if (st.held_buf == nullptr) {
        GST_DEBUG_OBJECT(self, "First buffer received for stream %d", stream_id);
        gst_dxrate_handle_first_buffer(self, st, buf, intime, in_ts);
        return GST_BASE_TRANSFORM_FLOW_DROPPED;
    }

    return gst_dxrate_process_buffer(self, st, buf, intime);
}

static gboolean gst_dxrate_query(GstBaseTransform *trans, GstPadDirection direction,
                                 GstQuery *query) {
    GstDxRate *self = GST_DXRATE(trans);

    if (direction == GST_PAD_SRC && GST_QUERY_TYPE(query) == GST_QUERY_LATENCY) {
        if (!GST_BASE_TRANSFORM_CLASS(parent_class)->query(trans, direction, query))
            return FALSE;

        if (self->_framerate > 0) {
            gboolean live;
            GstClockTime min_latency, max_latency;
            gst_query_parse_latency(query, &live, &min_latency, &max_latency);

            GstClockTime frame_duration =
                gst_util_uint64_scale(GST_SECOND, 1, self->_framerate);
            min_latency += frame_duration;
            if (max_latency != GST_CLOCK_TIME_NONE)
                max_latency += frame_duration;

            gst_query_set_latency(query, live, min_latency, max_latency);
        }
        return TRUE;
    }

    return GST_BASE_TRANSFORM_CLASS(parent_class)->query(trans, direction, query);
}

static gboolean gst_dxrate_propose_allocation(GstBaseTransform *trans,
                                              GstQuery *decide_query,
                                              GstQuery *query) {
    GstBaseTransformClass *base_class =
        GST_BASE_TRANSFORM_CLASS(parent_class);
    gboolean ret = TRUE;
    if (base_class && base_class->propose_allocation)
        ret = base_class->propose_allocation(trans, decide_query, query);
    gst_query_add_allocation_meta(query, DX_FRAME_META_API_TYPE, NULL);
    return ret;
}
