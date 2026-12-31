#include "gstdxgather.h"
#include <algorithm>
#include <vector>
#include <dxstream/dxs_c_api.h>
#include "dxs_frame_check.h"
#include "dxs_wrap.h"

GST_DEBUG_CATEGORY_STATIC(dxgather_debug);
#define GST_CAT_DEFAULT dxgather_debug

struct _GstDxGather {
    GstAggregator parent;
    gint size_warned; /* atomic, cleared on start */
};

G_DEFINE_TYPE(GstDxGather, gst_dxgather, GST_TYPE_AGGREGATOR)

#define GATHER_CAPS "video/x-raw; " DXS_VIDEORAW_CAPS_STR

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink_%u", GST_PAD_SINK, GST_PAD_REQUEST, GST_STATIC_CAPS(GATHER_CAPS));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
    "src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(GATHER_CAPS));

#define SINK_INDEX(p) dxs_pad_index(GST_PAD(p), "sink_")
#define PARENT GST_AGGREGATOR_CLASS(gst_dxgather_parent_class)

namespace {

enum class Pair { MERGE, DROP, LEAVE };

/* Sink pads sorted by index (sink_0 first), referenced. Call with OBJECT_LOCK. */
std::vector<GstAggregatorPad *> sorted_sinkpads_locked(GstElement *e)
{
    std::vector<GstAggregatorPad *> pads;
    for (GList *l = e->sinkpads; l; l = l->next)
        pads.push_back(GST_AGGREGATOR_PAD(gst_object_ref(l->data)));
    std::stable_sort(pads.begin(), pads.end(), [](GstAggregatorPad *x, GstAggregatorPad *y) {
        return SINK_INDEX(x) < SINK_INDEX(y);
    });
    return pads;
}

void unref_pads(std::vector<GstAggregatorPad *> &pads)
{
    for (GstAggregatorPad *p : pads)
        gst_object_unref(p);
    pads.clear();
}

/* Each branch carries a subsequence of the same tee'd buffer order. Within a stream the PTS gives
 * the position: an older head on another pad lost its partner (stale), a newer one waits. Across
 * streams only an older PTS is surely stale. A missing frame meta matches any stream (v1). */
Pair classify(GstBuffer *base, GstBuffer *other)
{
    const dxs_frame_t *fb = dxs_buffer_get_frame_meta(base);
    const dxs_frame_t *fo = dxs_buffer_get_frame_meta(other);
    GstClockTime pb = GST_BUFFER_PTS(base), po = GST_BUFFER_PTS(other);
    bool same_stream = !fb || !fo || fb->stream_id == fo->stream_id;
    if (!GST_CLOCK_TIME_IS_VALID(pb) || !GST_CLOCK_TIME_IS_VALID(po))
        return same_stream && pb == po ? Pair::MERGE : Pair::DROP;
    if (po < pb)
        return Pair::DROP;
    if (same_stream && po == pb)
        return Pair::MERGE;
    return Pair::LEAVE;
}

/* Merges the frame meta of other into base (objects, attributes, user meta, tensors; empty seg and
 * depth maps filled). The base buffer is always the output, with a frame meta added (stream_id
 * from other) when it had none. Returns the buffer to push (transfer full). */
GstBuffer *merge(GstBuffer *base, GstBuffer *other)
{
    const dxs_frame_t *fo = dxs_buffer_get_frame_meta(other);
    if (!fo || base == other)
        return base;
    const bool had_meta = dxs_buffer_get_frame_meta(base) != nullptr;
    base = gst_buffer_make_writable(base);
    dxs_frame_t *fb = dxs_buffer_get_or_add_frame_meta(base);
    if (!fb)
        return base;
    if (!had_meta)
        fb->stream_id = fo->stream_id;
    dxs_frame_merge_objects(fb, fo);
    uint32_t w = 0, h = 0;
    dxs_rect_t area;
    if (!dxs_frame_get_seg_map(fb, nullptr, nullptr, nullptr)) {
        const uint8_t *seg = dxs_frame_get_seg_map(fo, &w, &h, &area);
        if (seg)
            dxs_frame_set_seg_map(fb, seg, w, h, area);
    }
    if (!dxs_frame_get_depth_map(fb, nullptr, nullptr, nullptr)) {
        const float *depth = dxs_frame_get_depth_map(fo, &w, &h, &area);
        if (depth)
            dxs_frame_set_depth_map(fb, depth, w, h, area);
    }
    return base;
}

} // namespace

static GstFlowReturn gather_aggregate(GstAggregator *agg, gboolean timeout) noexcept
{
    GST_OBJECT_LOCK(agg);
    std::vector<GstAggregatorPad *> all = sorted_sinkpads_locked(GST_ELEMENT(agg));
    GST_OBJECT_UNLOCK(agg);

    std::vector<GstAggregatorPad *> pads;
    for (GstAggregatorPad *p : all)
        if (!gst_aggregator_pad_is_eos(p))
            pads.push_back(p);
    GST_TRACE_OBJECT(agg, "aggregate pads=%zu live=%zu timeout=%d", all.size(), pads.size(),
                     timeout);
    if (pads.empty()) {
        unref_pads(all);
        GST_DEBUG_OBJECT(agg, "eos: all sink pads ended");
        return GST_FLOW_EOS;
    }

    /* drop stale heads first; a branch left empty may still deliver the partner of base */
    GstBuffer *base = gst_aggregator_pad_peek_buffer(pads[0]);
    for (size_t i = 1; base && i < pads.size(); i++) {
        bool ready = false;
        GstBuffer *other;
        while (!ready && (other = gst_aggregator_pad_peek_buffer(pads[i]))) {
            ready = classify(base, other) != Pair::DROP;
            gst_buffer_unref(other);
            if (!ready && (other = gst_aggregator_pad_pop_buffer(pads[i]))) {
                GST_LOG_OBJECT(agg, "buffer dropped: unpaired pad=%s pts=%" GST_TIME_FORMAT,
                               GST_PAD_NAME(pads[i]), GST_TIME_ARGS(GST_BUFFER_PTS(other)));
                gst_buffer_unref(other);
            }
        }
        if (!ready) {
            GST_TRACE_OBJECT(agg, "waiting for branch pad=%s base_pts=%" GST_TIME_FORMAT,
                             GST_PAD_NAME(pads[i]), GST_TIME_ARGS(GST_BUFFER_PTS(base)));
            gst_buffer_unref(base);
            base = nullptr;
        }
    }
    if (!base) {
        unref_pads(all);
        return GST_AGGREGATOR_FLOW_NEED_DATA;
    }
    gst_buffer_unref(base);

    base = gst_aggregator_pad_pop_buffer(pads[0]);
    guint merged = 1;
    for (size_t i = 1; base && i < pads.size(); i++) {
        GstBuffer *other = gst_aggregator_pad_peek_buffer(pads[i]);
        if (!other)
            continue;
        Pair r = classify(base, other);
        gst_buffer_unref(other);
        if (r == Pair::MERGE && (other = gst_aggregator_pad_pop_buffer(pads[i]))) {
            base = merge(base, other);
            gst_buffer_unref(other);
            merged++;
            GST_TRACE_OBJECT(agg, "branch merged pad=%s", GST_PAD_NAME(pads[i]));
        } else {
            GST_TRACE_OBJECT(agg, "branch left for later pad=%s pair=%s", GST_PAD_NAME(pads[i]),
                             r == Pair::LEAVE ? "newer" : "stale");
        }
    }
    unref_pads(all);
    if (!base)
        return GST_AGGREGATOR_FLOW_NEED_DATA;
    const dxs_frame_t *f = dxs_buffer_get_frame_meta(base);
    GST_LOG_OBJECT(agg, "frames merged pts=%" GST_TIME_FORMAT " branches=%u objects=%u",
                   GST_TIME_ARGS(GST_BUFFER_PTS(base)), merged,
                   f ? dxs_frame_get_num_objects(f) : 0u);
    return gst_aggregator_finish_buffer(agg, base);
}

/* the lowest-index pad that has not ended yet */
static bool is_base_pad(GstAggregator *agg, GstAggregatorPad *pad)
{
    gint idx = SINK_INDEX(pad), min = G_MAXINT;
    GST_OBJECT_LOCK(agg);
    for (GList *l = GST_ELEMENT(agg)->sinkpads; l; l = l->next)
        if (l->data == pad || !gst_aggregator_pad_is_eos(GST_AGGREGATOR_PAD(l->data)))
            min = std::min(min, SINK_INDEX(l->data));
    GST_OBJECT_UNLOCK(agg);
    return idx == min;
}

/* one frame at the slowest sink framerate */
static GstClockTime worst_frame(GstAggregator *agg)
{
    GstClockTime worst = 0;
    GST_OBJECT_LOCK(agg);
    for (GList *l = GST_ELEMENT(agg)->sinkpads; l; l = l->next) {
        GstCaps *caps = gst_pad_get_current_caps(GST_PAD(l->data));
        worst = std::max(worst, dxs_caps_frame_duration(caps));
        if (caps)
            gst_caps_unref(caps);
    }
    GST_OBJECT_UNLOCK(agg);
    return worst;
}

/* the pad's own caps may not be stored yet when its CAPS event is handled */
static void update_latency(GstAggregator *agg, GstCaps *new_caps)
{
    GstClockTime dur = std::max(worst_frame(agg), dxs_caps_frame_duration(new_caps));
    GST_DEBUG_OBJECT(agg, "latency set latency=%" GST_TIME_FORMAT, GST_TIME_ARGS(dur));
    gst_aggregator_set_latency(agg, dur, dur);
}

/* output follows the base branch's segment */
static void update_src_segment(GstAggregator *agg, GstEvent *event)
{
    GstPad *src = GST_AGGREGATOR_SRC_PAD(agg);
    GstSegment seg;
    gst_event_copy_segment(event, &seg);
    GST_OBJECT_LOCK(agg);
    GST_AGGREGATOR_PAD(src)->segment = seg;
    GST_OBJECT_UNLOCK(agg);
    /* before the first output the aggregator sends it with the mandatory events */
    GstEvent *sent = gst_pad_get_sticky_event(src, GST_EVENT_SEGMENT, 0);
    if (sent) {
        gst_event_unref(sent);
        GstEvent *ev = gst_event_new_segment(&seg);
        gst_event_set_seqnum(ev, gst_event_get_seqnum(event));
        gst_pad_push_event(src, ev);
    }
}

static gboolean gather_sink_event(GstAggregator *agg, GstAggregatorPad *pad,
                                  GstEvent *event) noexcept
{
    /* every branch carries the same per-stream events: forward them once */
    if (dxs_event_is_wrapped(event)) {
        if (is_base_pad(agg, pad))
            return gst_pad_push_event(GST_AGGREGATOR_SRC_PAD(agg), event);
        gst_event_unref(event);
        return TRUE;
    }
    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_CAPS: {
        gst_pad_mark_reconfigure(GST_AGGREGATOR_SRC_PAD(agg));
        GstCaps *caps;
        gst_event_parse_caps(event, &caps);
        GST_DEBUG_OBJECT(agg, "pad caps pad=%s caps=%" GST_PTR_FORMAT, GST_PAD_NAME(pad), caps);
        update_latency(agg, caps);
        break;
    }
    case GST_EVENT_SEGMENT:
        if (is_base_pad(agg, pad))
            update_src_segment(agg, event);
        break;
    case GST_EVENT_EOS:
        /* the next pad becomes the base: its caps describe the frames from now on */
        GST_DEBUG_OBJECT(agg, "pad eos pad=%s", GST_PAD_NAME(pad));
        gst_pad_mark_reconfigure(GST_AGGREGATOR_SRC_PAD(agg));
        break;
    case GST_EVENT_FLUSH_START:
    case GST_EVENT_FLUSH_STOP:
    case GST_EVENT_STREAM_START:
    case GST_EVENT_TAG:
    case GST_EVENT_GAP:
        break;
    default:
        /* the parent forwards anything else downstream */
        if (!is_base_pad(agg, pad)) {
            gst_event_unref(event);
            return TRUE;
        }
        break;
    }
    return PARENT->sink_event(agg, pad, event);
}

static GstFlowReturn gather_update_src_caps(GstAggregator *agg, GstCaps *downstream,
                                            GstCaps **ret) noexcept
{
    GstCaps *sink_caps = nullptr;
    GST_OBJECT_LOCK(agg);
    std::vector<GstAggregatorPad *> pads = sorted_sinkpads_locked(GST_ELEMENT(agg));
    GST_OBJECT_UNLOCK(agg);
    /* the base pad's caps (lowest index not at EOS); all ended: the first pad that has caps */
    for (size_t i = 0; i < pads.size() && !sink_caps; i++)
        if (!gst_aggregator_pad_is_eos(pads[i]))
            sink_caps = gst_pad_get_current_caps(GST_PAD(pads[i]));
    for (size_t i = 0; i < pads.size() && !sink_caps; i++)
        sink_caps = gst_pad_get_current_caps(GST_PAD(pads[i]));
    unref_pads(pads);

    if (sink_caps) {
        *ret = gst_caps_intersect(sink_caps, downstream);
        gst_caps_unref(sink_caps);
    } else {
        *ret = gst_caps_ref(downstream);
    }
    GST_DEBUG_OBJECT(agg, "src caps caps=%" GST_PTR_FORMAT, *ret);
    return GST_FLOW_OK;
}

static gboolean gather_propose_allocation(GstAggregator *agg, GstAggregatorPad *pad,
                                          GstQuery *decide_query, GstQuery *query) noexcept
{
    (void)agg;
    (void)pad;
    (void)decide_query;
    /* frames are passed on unmapped; every raw consumer here maps through GstVideoMeta */
    for (GType api : {GST_VIDEO_META_API_TYPE, DXS_FRAME_META_API_TYPE})
        if (!gst_query_find_allocation_meta(query, api, nullptr))
            gst_query_add_allocation_meta(query, api, nullptr);
    return TRUE;
}

static GstPadQueryFunction base_pad_query;

/* 1.16 aggregator can miss a serialized query on a later pad while an earlier one is empty; with a
 * tee upstream that empty branch waits on this query: answer ALLOCATION without queueing it */
static gboolean gather_pad_query(GstPad *pad, GstObject *parent, GstQuery *query) noexcept
{
    if (GST_QUERY_TYPE(query) == GST_QUERY_ALLOCATION)
        return gather_propose_allocation(GST_AGGREGATOR(parent), GST_AGGREGATOR_PAD(pad), nullptr,
                                         query);
    return base_pad_query(pad, parent, query);
}

static GstPadChainFunction base_pad_chain;

/* GstAggregatorPad queues whatever arrives: refuse frames before caps, as GstBaseTransform does */
static GstFlowReturn gather_pad_chain(GstPad *pad, GstObject *parent, GstBuffer *buf) noexcept
{
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) {
        GST_WARNING_OBJECT(parent, "buffer refused: caps not negotiated pad=%s pts=%" GST_TIME_FORMAT,
                           GST_PAD_NAME(pad), GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        gst_buffer_unref(buf);
        return GST_FLOW_NOT_NEGOTIATED;
    }
    GstVideoInfo vi;
    if (dxs::frame_check_info(caps, &vi))
        DXS_CHECK_FRAME_SIZE(parent, &GST_DXGATHER(parent)->size_warned, &vi, buf);
    gst_caps_unref(caps);
    return base_pad_chain(pad, parent, buf);
}

static gboolean gather_start(GstAggregator *agg) noexcept
{
    g_atomic_int_set(&GST_DXGATHER(agg)->size_warned, 0);
    return TRUE;
}

static GstAggregatorPad *gather_create_new_pad(GstAggregator *agg, GstPadTemplate *templ,
                                               const gchar *req_name,
                                               const GstCaps *caps) noexcept
{
    GstAggregatorPad *pad = PARENT->create_new_pad(agg, templ, req_name, caps);
    GST_DEBUG_OBJECT(agg, "pad request name=%s result=%s", GST_STR_NULL(req_name),
                     pad ? GST_PAD_NAME(pad) : "refused");
    if (pad) {
        base_pad_query = GST_PAD_QUERYFUNC(pad);
        gst_pad_set_query_function(GST_PAD(pad), GST_DEBUG_FUNCPTR(gather_pad_query));
        base_pad_chain = GST_PAD_CHAINFUNC(pad);
        gst_pad_set_chain_function(GST_PAD(pad), GST_DEBUG_FUNCPTR(gather_pad_chain));
    }
    return pad;
}

static void gather_release_pad(GstElement *element, GstPad *pad) noexcept
{
    GST_DEBUG_OBJECT(element, "pad released name=%s", GST_PAD_NAME(pad));
    GST_ELEMENT_CLASS(gst_dxgather_parent_class)->release_pad(element, pad);
}

static void gst_dxgather_class_init(GstDxGatherClass *klass)
{
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstAggregatorClass *ac = GST_AGGREGATOR_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxgather_debug, "dxgather", 0, "DX-Stream branch result merger");
    gst_element_class_set_static_metadata(ec, "DxGather", "Generic",
        "Gather Multiple Streams (from the Same Source)", "DEEPX");
    gst_element_class_add_static_pad_template_with_gtype(ec, &sink_template,
                                                         GST_TYPE_AGGREGATOR_PAD);
    gst_element_class_add_static_pad_template_with_gtype(ec, &src_template,
                                                         GST_TYPE_AGGREGATOR_PAD);

    ec->release_pad = GST_DEBUG_FUNCPTR(gather_release_pad);
    ac->aggregate = GST_DEBUG_FUNCPTR(gather_aggregate);
    ac->sink_event = GST_DEBUG_FUNCPTR(gather_sink_event);
    ac->update_src_caps = GST_DEBUG_FUNCPTR(gather_update_src_caps);
    ac->propose_allocation = GST_DEBUG_FUNCPTR(gather_propose_allocation);
    ac->create_new_pad = GST_DEBUG_FUNCPTR(gather_create_new_pad);
    ac->start = GST_DEBUG_FUNCPTR(gather_start);
}

static void gst_dxgather_init(GstDxGather *self)
{
    (void)self;
}
