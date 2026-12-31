#include "gstdxinputselector.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>
#include <dxstream/dxs_c_api.h>
#include "dxs_frame_check.h"
#include "dxs_stats.h"
#include "dxs_vnpu_memory.h"
#include "dxs_wrap.h"
#include "dxinfer/stream_query.h"

GST_DEBUG_CATEGORY_STATIC(dxinputselector_debug);
#define GST_CAT_DEFAULT dxinputselector_debug

enum { PROP_0, PROP_DROP_PIPELINE_EOS, PROP_STATS };

namespace {

enum { S_IN, S_OUT, S_NO_TS, S_OUT_OF_SEGMENT, S_NOT_NEGOTIATED, S_N };
const char *const stat_names[S_N] = { "buffers-in", "buffers-out", "dropped-no-timestamp",
                                      "dropped-out-of-segment", "refused-not-negotiated" };

struct Impl {
    std::unordered_set<gint> eos_sent; /* stream ids whose wrapped EOS was pushed; OBJECT_LOCK */
    std::vector<gint> pending_eos;     /* released streams whose wrapped EOS is not pushed yet; OBJECT_LOCK */
    /* serialises src pad output so a released stream's EOS follows its buffers and precedes later output */
    std::mutex out_lock;
    /* clip runs under PAD_LOCK where posting is unsafe: warnings are posted from aggregate */
    std::mutex warn_lock;
    std::unordered_set<gint> warned;
    std::vector<std::pair<gint, GstClockTime>> pending_warn;
    gint size_warned = 0;
    /* monotonic time each queued buffer reached its pad (a tee may queue one buffer on two pads) */
    std::mutex arrival_lock;
    std::map<std::pair<GstPad *, GstBuffer *>, GstClockTime> arrival;
    /* drop-pipeline-eos: the src task idles here while all inputs are EOS */
    std::mutex idle_lock;
    std::condition_variable idle_cond;
    bool idle_wake = false;
    bool stopping = false;
    /* each pad's real upstream LATENCY answer; the base class is told every pad is live */
    std::mutex upstream_lock;
    std::map<GstPad *, std::pair<bool, GstClockTime>> upstream; /* live, min */
    dxs::Stats<S_N> stats{ stat_names };
};

} // namespace

struct _GstDxInputSelector {
    GstAggregator parent;
    gboolean drop_pipeline_eos; /* OBJECT_LOCK */
    Impl *impl;
};

static void sel_child_proxy_init(gpointer iface, gpointer data);
G_DEFINE_TYPE_WITH_CODE(GstDxInputSelector, gst_dxinputselector, GST_TYPE_AGGREGATOR,
                        G_IMPLEMENT_INTERFACE(GST_TYPE_CHILD_PROXY, sel_child_proxy_init))

/* sink pad with the user's source-id; read per buffer in clip, so a change applies from the next frame */
G_DECLARE_FINAL_TYPE(GstDxInputSelectorPad, gst_dxinputselector_pad, GST, DXINPUTSELECTOR_PAD, GstAggregatorPad)
struct _GstDxInputSelectorPad {
    GstAggregatorPad parent;
    gchar *source_id; /* OBJECT_LOCK */
};
G_DEFINE_TYPE(GstDxInputSelectorPad, gst_dxinputselector_pad, GST_TYPE_AGGREGATOR_PAD)
enum { PAD_PROP_0, PAD_PROP_SOURCE_ID };

static void sel_pad_set_property(GObject *obj, guint id, const GValue *v, GParamSpec *ps) noexcept
{
    if (id != PAD_PROP_SOURCE_ID) {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GstDxInputSelectorPad *pad = GST_DXINPUTSELECTOR_PAD(obj);
    gchar *id_new = g_value_dup_string(v);
    GST_OBJECT_LOCK(pad);
    std::swap(pad->source_id, id_new);
    GST_OBJECT_UNLOCK(pad);
    g_free(id_new);
    GST_DEBUG_OBJECT(pad, "property set source-id=%s", GST_STR_NULL(g_value_get_string(v)));
}

static void sel_pad_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    if (id != PAD_PROP_SOURCE_ID) {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GST_OBJECT_LOCK(obj);
    g_value_set_string(v, GST_DXINPUTSELECTOR_PAD(obj)->source_id);
    GST_OBJECT_UNLOCK(obj);
}

static void sel_pad_finalize(GObject *obj) noexcept
{
    g_free(GST_DXINPUTSELECTOR_PAD(obj)->source_id);
    G_OBJECT_CLASS(gst_dxinputselector_pad_parent_class)->finalize(obj);
}

static void gst_dxinputselector_pad_class_init(GstDxInputSelectorPadClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    oc->set_property = sel_pad_set_property;
    oc->get_property = sel_pad_get_property;
    oc->finalize = sel_pad_finalize;
    g_object_class_install_property(oc, PAD_PROP_SOURCE_ID,
        g_param_spec_string("source-id", "Source ID",
                            "User ID of this input (e.g. a camera name), stored in each frame's meta "
                            "(dxs_frame_get_source_id); NULL or empty leaves it unset", nullptr,
                            static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                                     GST_PARAM_MUTABLE_PLAYING)));
}

static void gst_dxinputselector_pad_init(GstDxInputSelectorPad *) {}

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink_%u", GST_PAD_SINK, GST_PAD_REQUEST,
    GST_STATIC_CAPS("video/x-raw; video/x-raw(" DXS_VNPU_CAPS_FEATURE ")"));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
    "src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(DXS_VIDEORAW_CAPS_STR));

#define SINK_INDEX(p) dxs_pad_index(GST_PAD(p), "sink_")
#define PARENT GST_AGGREGATOR_CLASS(gst_dxinputselector_parent_class)

static std::vector<GstAggregatorPad *> ref_sinkpads(GstAggregator *agg)
{
    std::vector<GstAggregatorPad *> pads;
    GST_OBJECT_LOCK(agg);
    for (GList *l = GST_ELEMENT(agg)->sinkpads; l; l = l->next)
        pads.push_back(GST_AGGREGATOR_PAD(gst_object_ref(l->data)));
    GST_OBJECT_UNLOCK(agg);
    return pads;
}

static void unref_pads(std::vector<GstAggregatorPad *> &pads)
{
    for (GstAggregatorPad *p : pads)
        gst_object_unref(p);
    pads.clear();
}

static GstClockTime running_time(GstAggregatorPad *pad, GstBuffer *buf)
{
    GST_OBJECT_LOCK(pad);
    GstClockTime rt =
        gst_segment_to_running_time(&pad->segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buf));
    GST_OBJECT_UNLOCK(pad);
    return rt;
}

/* Domain STREAM_START/CAPS/SEGMENT must precede the first wrapped event. Src task only. */
static void ensure_src_caps(GstAggregator *agg)
{
    GstPad *src = GST_AGGREGATOR_SRC_PAD(agg);
    if (gst_pad_has_current_caps(src))
        return;
    GstCaps *tmpl = gst_pad_get_pad_template_caps(src);
    GstCaps *caps = gst_pad_peer_query_caps(src, tmpl);
    gst_caps_unref(tmpl);
    if (!gst_caps_is_empty(caps)) {
        caps = gst_caps_fixate(caps);
        gst_aggregator_set_src_caps(agg, caps);
    }
    gst_caps_unref(caps);
}

/* out_lock held. Every serialized output (src task) drains this first, so a released stream's EOS
 * precedes anything from a pad re-requested with the same index. */
static void push_pending_eos(GstAggregator *agg)
{
    std::vector<gint> pending;
    GST_OBJECT_LOCK(agg);
    pending.swap(GST_DXINPUTSELECTOR(agg)->impl->pending_eos);
    GST_OBJECT_UNLOCK(agg);
    for (gint sid : pending) {
        GST_DEBUG_OBJECT(agg, "released stream eos pushed stream=%d", sid);
        gst_pad_push_event(GST_AGGREGATOR_SRC_PAD(agg), dxs_event_wrap(sid, gst_event_new_eos()));
    }
}

static void push_pending_eos_async(GstElement *element, gpointer) noexcept
{
    std::lock_guard<std::mutex> lk(GST_DXINPUTSELECTOR(element)->impl->out_lock);
    push_pending_eos(GST_AGGREGATOR(element));
}

/* set by release_pad together with queuing the stream's EOS: nothing from the pad may follow it */
static GQuark released_quark;

static bool pad_released(GstAggregator *agg, GstAggregatorPad *pad)
{
    GST_OBJECT_LOCK(agg);
    bool released = g_object_get_qdata(G_OBJECT(pad), released_quark) != nullptr;
    GST_OBJECT_UNLOCK(agg);
    return released;
}

static void push_wrapped(GstAggregator *agg, GstAggregatorPad *pad, gint stream_id, GstEvent *inner)
{
    GST_TRACE_OBJECT(agg, "event wrapped stream=%d type=%s", stream_id, GST_EVENT_TYPE_NAME(inner));
    const bool serialized = GST_EVENT_IS_SERIALIZED(inner);
    const bool eos = GST_EVENT_TYPE(inner) == GST_EVENT_EOS;
    GstEvent *wrapped = dxs_event_wrap(stream_id, inner);
    /* non-serialized events arrive on the upstream thread, outside the src task */
    if (!serialized) {
        gst_pad_push_event(GST_AGGREGATOR_SRC_PAD(agg), wrapped);
        return;
    }
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(agg);
    std::lock_guard<std::mutex> lk(self->impl->out_lock);
    ensure_src_caps(agg);
    push_pending_eos(agg);
    /* checked after the drain: a release from here on queues its EOS behind this event */
    GST_OBJECT_LOCK(agg);
    const bool released = g_object_get_qdata(G_OBJECT(pad), released_quark) != nullptr;
    const bool skip = released || (eos && !self->impl->eos_sent.insert(stream_id).second);
    GST_OBJECT_UNLOCK(agg);
    if (eos)
        GST_DEBUG_OBJECT(self, "stream eos stream=%d forwarded=%d", stream_id, !skip);
    if (skip) {
        gst_event_unref(wrapped);
        return;
    }
    gst_pad_push_event(GST_AGGREGATOR_SRC_PAD(agg), wrapped);
}

static void idle_wake(Impl *impl, bool stopping = false)
{
    std::lock_guard<std::mutex> lk(impl->idle_lock);
    impl->idle_wake = true;
    impl->stopping = impl->stopping || stopping;
    impl->idle_cond.notify_all();
}

/* GstAggregator calls aggregate again at once while all pads are EOS: wait for a pad, flush or stop
 * to change that. The timeout bounds a wake that raced with the base class stopping the task. */
static void idle_wait(Impl *impl)
{
    std::unique_lock<std::mutex> lk(impl->idle_lock);
    if (!impl->idle_wake && !impl->stopping)
        impl->idle_cond.wait_for(lk, std::chrono::milliseconds(100));
    impl->idle_wake = false;
}

static GstClockTime now_running_time(GstElement *element)
{
    GstClock *clock = gst_element_get_clock(element);
    if (!clock)
        return GST_CLOCK_TIME_NONE;
    GstClockTime now = gst_clock_get_time(clock);
    gst_object_unref(clock);
    GstClockTime base = gst_element_get_base_time(element);
    return now >= base ? now - base : 0;
}

/* an entry left by a buffer that was never queued is overwritten when its address comes back */
static void arrival_set(Impl *impl, GstPad *pad, GstBuffer *buf, GstClockTime t)
{
    std::lock_guard<std::mutex> lk(impl->arrival_lock);
    impl->arrival[std::make_pair(pad, buf)] = t;
}

static GstClockTime arrival_get(Impl *impl, GstPad *pad, GstBuffer *buf, bool erase)
{
    std::lock_guard<std::mutex> lk(impl->arrival_lock);
    auto it = impl->arrival.find(std::make_pair(pad, buf));
    if (it == impl->arrival.end())
        return GST_CLOCK_TIME_NONE;
    GstClockTime t = it->second;
    if (erase)
        impl->arrival.erase(it);
    return t;
}

static void arrival_clear(Impl *impl, GstPad *pad)
{
    std::lock_guard<std::mutex> lk(impl->arrival_lock);
    if (!pad) {
        impl->arrival.clear();
        return;
    }
    auto first = impl->arrival.lower_bound(std::make_pair(pad, static_cast<GstBuffer *>(nullptr)));
    auto last = first;
    while (last != impl->arrival.end() && last->first.first == pad)
        ++last;
    impl->arrival.erase(first, last);
}

/* arrival clock: independent of the pipeline clock, which only exists from PLAYING */
static GstClockTime mono_now()
{
    return gst_util_get_timestamp();
}

/* Wait for non-live inputs. 0: every input waits `latency`. 10 * GST_MSECOND would keep files in
 * running-time order by default at the cost of up to 10 ms per frame while an input is silent. */
static constexpr GstClockTime NONLIVE_MIN_WAIT = 0;

static GstClockTime wait_limit(GstClockTime latency, bool live)
{
    return live ? latency : std::max(latency, NONLIVE_MIN_WAIT);
}

static GstClockTime latency_property(GstAggregator *agg)
{
    GstClockTime v = 0;
    g_object_get(agg, "latency", &v, NULL);
    return v;
}

static bool upstream_live(Impl *impl, GstPad *pad)
{
    std::lock_guard<std::mutex> lk(impl->upstream_lock);
    auto it = impl->upstream.find(pad);
    return it != impl->upstream.end() && it->second.first;
}

static bool any_upstream_live(Impl *impl)
{
    std::lock_guard<std::mutex> lk(impl->upstream_lock);
    for (auto &u : impl->upstream)
        if (u.second.first)
            return true;
    return false;
}

/* the largest min, as the base class LATENCY fold takes it */
static GstClockTime upstream_min(Impl *impl)
{
    std::lock_guard<std::mutex> lk(impl->upstream_lock);
    GstClockTime m = 0;
    for (auto &u : impl->upstream)
        m = std::max(m, u.second.second);
    return m;
}

/* GstAggregator skips a silent pad only when upstream is live. Ask upstream ourselves, keep the real
 * answer for the downstream reply and tell the base class "live" even for files or a failed query,
 * so a silent input never stalls the others, on every GStreamer version. */
static GstPadProbeReturn upstream_latency_probe(GstPad *pad, GstPadProbeInfo *info, gpointer) noexcept
{
    GstQuery *q = GST_PAD_PROBE_INFO_QUERY(info);
    if (GST_QUERY_TYPE(q) != GST_QUERY_LATENCY)
        return GST_PAD_PROBE_OK;
    GstPad *peer = gst_pad_get_peer(pad);
    if (!peer)
        return GST_PAD_PROBE_OK;
    const gboolean ok = gst_pad_query(peer, q);
    gst_object_unref(peer);
    gboolean live = FALSE;
    GstClockTime min = 0, max = GST_CLOCK_TIME_NONE;
    if (ok)
        gst_query_parse_latency(q, &live, &min, &max);
    if (!live) {
        min = 0;
        max = GST_CLOCK_TIME_NONE;
    }
    GstObject *parent = gst_pad_get_parent(pad);
    if (!parent)
        return GST_PAD_PROBE_OK;
    {
        Impl *impl = GST_DXINPUTSELECTOR(parent)->impl;
        std::lock_guard<std::mutex> lk(impl->upstream_lock);
        impl->upstream[pad] = std::make_pair(live != FALSE, min);
    }
    GST_DEBUG_OBJECT(parent, "upstream latency pad=%s answered=%d live=%d min=%" GST_TIME_FORMAT,
                     GST_PAD_NAME(pad), ok, live, GST_TIME_ARGS(min));
    gst_object_unref(parent);
    gst_query_set_latency(q, TRUE, min, max);
    return GST_PAD_PROBE_HANDLED;
}

static GstBuffer *sel_clip(GstAggregator *agg, GstAggregatorPad *pad, GstBuffer *buf) noexcept
{
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(agg);
    gint sid = SINK_INDEX(pad);
    if (!GST_CLOCK_TIME_IS_VALID(running_time(pad, buf))) {
        /* outside the segment (e.g. before an accurate seek target) is normal clipping: drop it quietly */
        const bool no_ts = !GST_BUFFER_PTS_IS_VALID(buf);
        self->impl->stats.add(no_ts ? S_NO_TS : S_OUT_OF_SEGMENT);
        if (no_ts) {
            std::lock_guard<std::mutex> lk(self->impl->warn_lock);
            if (self->impl->warned.insert(sid).second)
                self->impl->pending_warn.emplace_back(sid, GST_BUFFER_PTS(buf));
        }
        GST_LOG_OBJECT(self, "buffer dropped: no running time stream=%d pts=%" GST_TIME_FORMAT,
                       sid, GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        arrival_get(self->impl, GST_PAD(pad), buf, true);
        gst_buffer_unref(buf);
        return nullptr;
    }
    gchar *source_id = nullptr;
    GST_OBJECT_LOCK(pad);
    if (GST_DXINPUTSELECTOR_PAD(pad)->source_id && *GST_DXINPUTSELECTOR_PAD(pad)->source_id)
        source_id = g_strdup(GST_DXINPUTSELECTOR_PAD(pad)->source_id);
    GST_OBJECT_UNLOCK(pad);
    /* the sink pad number always wins over an upstream stream_id (DEC-09 4, 2026-12-23) */
    const dxs_frame_t *have = dxs_buffer_get_frame_meta(buf);
    if (!have || have->stream_id != static_cast<uint32_t>(sid) || source_id) {
        GstBuffer *orig = buf;
        buf = gst_buffer_make_writable(buf);
        dxs_frame_t *frame = dxs_buffer_get_or_add_frame_meta(buf);
        frame->stream_id = static_cast<uint32_t>(sid);
        if (source_id)
            dxs_frame_set_source_id(frame, source_id);
        if (buf != orig) {
            GstClockTime t = arrival_get(self->impl, GST_PAD(pad), orig, true);
            if (GST_CLOCK_TIME_IS_VALID(t))
                arrival_set(self->impl, GST_PAD(pad), buf, t);
        }
    }
    g_free(source_id);
    return buf;
}

static void post_pending_warnings(GstDxInputSelector *self)
{
    std::vector<std::pair<gint, GstClockTime>> pending;
    {
        std::lock_guard<std::mutex> lk(self->impl->warn_lock);
        pending.swap(self->impl->pending_warn);
    }
    for (auto &w : pending)
        GST_ELEMENT_WARNING(self, STREAM, FAILED, ("Dropping buffers without a valid timestamp"),
                            ("stream %d: buffer without PTS", w.first));
}

static gboolean sel_sink_event(GstAggregator *agg, GstAggregatorPad *pad,
                               GstEvent *event) noexcept
{
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(agg);
    gint sid = SINK_INDEX(pad);
    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_FLUSH_START:
        idle_wake(self->impl);
        break;
    case GST_EVENT_FLUSH_STOP:
        idle_wake(self->impl);
        GST_DEBUG_OBJECT(self, "flush stop stream=%d", sid);
        GST_OBJECT_LOCK(agg);
        self->impl->eos_sent.erase(sid);
        GST_OBJECT_UNLOCK(agg);
        arrival_clear(self->impl, GST_PAD(pad));
        break;
    case GST_EVENT_EOS:
        /* serialized: all of this pad's buffers were aggregated already */
        push_wrapped(agg, pad, sid, gst_event_ref(event));
        break;
    case GST_EVENT_STREAM_GROUP_DONE:
        gst_event_unref(event);
        return TRUE;
    case GST_EVENT_CAPS: {
        push_wrapped(agg, pad, sid, gst_event_ref(event));
        GstCaps *caps;
        gst_event_parse_caps(event, &caps);
        GST_DEBUG_OBJECT(self, "stream caps stream=%d caps=%" GST_PTR_FORMAT, sid, caps);
        break;
    }
    case GST_EVENT_STREAM_START:
        /* a stream that starts again on this pad gets its own EOS; push_wrapped first drains the
         * EOS still queued for a released pad with this index */
        GST_OBJECT_LOCK(agg);
        self->impl->eos_sent.erase(sid);
        GST_OBJECT_UNLOCK(agg);
        push_wrapped(agg, pad, sid, gst_event_ref(event));
        break;
    case GST_EVENT_SEGMENT:
    case GST_EVENT_TAG:
        push_wrapped(agg, pad, sid, gst_event_ref(event));
        break;
    default:
        /* the parent would forward it raw (or turn GAP into a buffer): only the wrapped copy goes */
        push_wrapped(agg, pad, sid, event);
        return TRUE;
    }
    return PARENT->sink_event(agg, pad, event);
}

static GstClockTime sel_get_next_time(GstAggregator *agg) noexcept
{
    Impl *impl = GST_DXINPUTSELECTOR(agg)->impl;
    std::vector<GstAggregatorPad *> pads = ref_sinkpads(agg);
    GstClockTime next = GST_CLOCK_TIME_NONE;
    const GstClockTime now_rt = now_running_time(GST_ELEMENT(agg)), now = mono_now();
    const GstClockTime latency = latency_property(agg);
    /* the base class waits until next + upstream min + latency (its own, not gst_aggregator_get_latency():
     * that takes SRC_LOCK, held here) */
    const GstClockTimeDiff base_wait = static_cast<GstClockTimeDiff>(upstream_min(impl) + latency);
    for (GstAggregatorPad *pad : pads) {
        GstBuffer *buf = gst_aggregator_pad_peek_buffer(pad);
        if (!buf)
            continue;
        GstClockTime rt = running_time(pad, buf);
        /* wake when the head has waited its limit since it arrived, even if its running time is later.
         * A file's running time is not on the clock (stale after a restart), so only its arrival counts */
        GstClockTime arrived = arrival_get(impl, GST_PAD(pad), buf, false);
        if (GST_CLOCK_TIME_IS_VALID(arrived) && GST_CLOCK_TIME_IS_VALID(now_rt)) {
            const bool live = upstream_live(impl, GST_PAD(pad));
            const GstClockTime limit = wait_limit(latency, live);
            GstClockTimeDiff at = static_cast<GstClockTimeDiff>(now_rt) -
                                  static_cast<GstClockTimeDiff>(now - arrived) +
                                  static_cast<GstClockTimeDiff>(limit) - base_wait;
            GstClockTime wake = at > 0 ? static_cast<GstClockTime>(at) : 0;
            if (!live || !GST_CLOCK_TIME_IS_VALID(rt) || wake < rt)
                rt = wake;
        }
        if (GST_CLOCK_TIME_IS_VALID(rt) && (!GST_CLOCK_TIME_IS_VALID(next) || rt < next))
            next = rt;
        gst_buffer_unref(buf);
    }
    unref_pads(pads);
    return next;
}

/* out_lock held. The outer segment is the routed pad's (rate, start/stop, base after a seek), so
 * downstream gets the same running time; a new SEGMENT only when it differs. Position: the frame's. */
static void sync_src_segment(GstAggregator *agg, GstAggregatorPad *pad, GstBuffer *buf)
{
    GstSegment seg;
    GST_OBJECT_LOCK(pad);
    gst_segment_copy_into(&pad->segment, &seg);
    GST_OBJECT_UNLOCK(pad);
    if (seg.format != GST_FORMAT_TIME)
        return;
    GstPad *srcpad = GST_AGGREGATOR_SRC_PAD(agg);
    GstEvent *sticky = gst_pad_get_sticky_event(srcpad, GST_EVENT_SEGMENT, 0);
    GST_OBJECT_LOCK(agg);
    GstSegment *src = &GST_AGGREGATOR_PAD(srcpad)->segment;
    seg.position = src->position;
    seg.duration = src->duration;
    const bool same = gst_segment_is_equal(src, &seg);
    if (GST_BUFFER_PTS_IS_VALID(buf))
        seg.position = GST_BUFFER_PTS(buf);
    *src = seg;
    GST_OBJECT_UNLOCK(agg);
    /* without a sticky SEGMENT (start, after a flush) the base class sends this one */
    if (!same && sticky) {
        GST_DEBUG_OBJECT(agg, "output segment stream=%d segment=%" GST_SEGMENT_FORMAT, SINK_INDEX(pad), &seg);
        gst_pad_push_event(srcpad, gst_event_new_segment(&seg));
    }
    if (sticky)
        gst_event_unref(sticky);
}

static GstFlowReturn sel_aggregate(GstAggregator *agg, gboolean timeout) noexcept
{
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(agg);
    std::unique_lock<std::mutex> out(self->impl->out_lock);
    push_pending_eos(agg);
    std::vector<GstAggregatorPad *> pads = ref_sinkpads(agg);
    GstAggregatorPad *min_pad = nullptr, *late_live = nullptr, *file_pad = nullptr;
    GstClockTime min_rt = GST_CLOCK_TIME_NONE, live_arrival = GST_CLOCK_TIME_NONE;
    GstClockTime file_rt = GST_CLOCK_TIME_NONE, file_arrival = GST_CLOCK_TIME_NONE;
    bool all_eos = true, missing = false, late_file = false;
    const GstClockTime latency = latency_property(agg), now = mono_now();

    for (GstAggregatorPad *pad : pads) {
        /* after the drain above, so a released pad's buffers cannot follow its queued EOS */
        if (pad_released(agg, pad))
            continue;
        GstBuffer *buf = gst_aggregator_pad_peek_buffer(pad);
        if (!buf) {
            if (!gst_aggregator_pad_is_eos(pad)) {
                all_eos = false;
                missing = true;
            }
            continue;
        }
        all_eos = false;
        GstClockTime rt = running_time(pad, buf);
        GstClockTime arrived = arrival_get(self->impl, GST_PAD(pad), buf, false);
        gst_buffer_unref(buf);
        const bool live = upstream_live(self->impl, GST_PAD(pad));
        const bool late = GST_CLOCK_TIME_IS_VALID(arrived) && arrived + wait_limit(latency, live) <= now;
        if (!min_pad || rt < min_rt) {
            min_rt = rt;
            min_pad = pad;
        }
        if (live) {
            if (late && (!late_live || arrived < live_arrival)) {
                live_arrival = arrived;
                late_live = pad;
            }
            continue;
        }
        if (!file_pad || rt < file_rt) {
            file_rt = rt;
            file_pad = pad;
        }
        if (late && (!late_file || arrived < file_arrival)) {
            file_arrival = arrived;
            late_file = true;
        }
    }
    post_pending_warnings(self);

    GST_OBJECT_LOCK(agg);
    const bool drop_eos = self->drop_pipeline_eos;
    GST_OBJECT_UNLOCK(agg);
    GstFlowReturn ret = GST_AGGREGATOR_FLOW_NEED_DATA;
    /* Every input has a frame: running-time order. An input is silent: a frame that waited its limit
     * since it arrived goes. Cameras by arrival (one whose clock runs ahead is not starved), files by
     * running time, and between the two whichever arrived first. */
    if (missing && (late_live || late_file)) {
        const bool live = late_live && (!late_file || live_arrival <= file_arrival);
        min_pad = live ? late_live : file_pad;
        missing = false;
        GST_LOG_OBJECT(self, "waited head routed pad=%s live=%d arrived=%" GST_TIME_FORMAT " now=%" GST_TIME_FORMAT,
                       GST_PAD_NAME(min_pad), live, GST_TIME_ARGS(live ? live_arrival : file_arrival),
                       GST_TIME_ARGS(now));
    }
    if (all_eos && drop_eos) {
        GST_TRACE_OBJECT(self, "all inputs eos: pipeline eos dropped");
        out.unlock();
        idle_wait(self->impl);
    } else if (all_eos) {
        /* a release after the drain above queued its EOS: it precedes the pipeline EOS */
        push_pending_eos(agg);
        ret = GST_FLOW_EOS;
    } else if (min_pad && (!missing || timeout)) {
        /* on timeout (live) a silent pad is skipped */
        GstBuffer *buf = gst_aggregator_pad_pop_buffer(min_pad);
        if (buf) {
            arrival_get(self->impl, GST_PAD(min_pad), buf, true);
            GST_LOG_OBJECT(self, "buffer routed stream=%d pts=%" GST_TIME_FORMAT " pad=%s timeout=%d",
                           SINK_INDEX(min_pad), GST_TIME_ARGS(GST_BUFFER_PTS(buf)),
                           GST_PAD_NAME(min_pad), timeout);
            self->impl->stats.add(S_OUT);
            sync_src_segment(agg, min_pad, buf);
            ret = gst_aggregator_finish_buffer(agg, buf);
        }
    } else if (min_pad) {
        GST_TRACE_OBJECT(self, "waiting for silent pads next=%s running_time=%" GST_TIME_FORMAT,
                         GST_PAD_NAME(min_pad), GST_TIME_ARGS(min_rt));
    }
    unref_pads(pads);
    return ret;
}

/* the base class answers live (every pad said so): tell downstream whether any input really is */
static gboolean sel_src_query(GstAggregator *agg, GstQuery *q) noexcept
{
    gboolean ret = PARENT->src_query(agg, q);
    if (ret && GST_QUERY_TYPE(q) == GST_QUERY_LATENCY && !any_upstream_live(GST_DXINPUTSELECTOR(agg)->impl)) {
        gboolean live;
        GstClockTime min, max;
        gst_query_parse_latency(q, &live, &min, &max);
        gst_query_set_latency(q, FALSE, min, max);
    }
    return ret;
}

static gboolean sel_reset(GstAggregator *agg) noexcept
{
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(agg);
    GST_DEBUG_OBJECT(self, "reset");
    GST_OBJECT_LOCK(agg);
    self->impl->eos_sent.clear();
    self->impl->pending_eos.clear();
    GST_OBJECT_UNLOCK(agg);
    std::lock_guard<std::mutex> lk(self->impl->warn_lock);
    self->impl->warned.clear();
    self->impl->pending_warn.clear();
    g_atomic_int_set(&self->impl->size_warned, 0);
    arrival_clear(self->impl, nullptr);
    std::lock_guard<std::mutex> idle(self->impl->idle_lock);
    self->impl->idle_wake = false;
    self->impl->stopping = false;
    return TRUE;
}

static void sel_release_pad(GstElement *element, GstPad *pad) noexcept
{
    GstDxInputSelector *self = GST_DXINPUTSELECTOR(element);
    GstAggregator *agg = GST_AGGREGATOR(element);
    gint sid = SINK_INDEX(pad);
    /* end the stream downstream like funnel does; nothing to end before negotiation. Queued before the
     * pad goes away, so a sink_N re-requested at once or the pipeline EOS can only follow it. */
    GST_OBJECT_LOCK(self);
    const bool negotiated = gst_pad_has_current_caps(GST_AGGREGATOR_SRC_PAD(agg));
    g_object_set_qdata(G_OBJECT(pad), released_quark, GINT_TO_POINTER(1));
    bool need_eos = self->impl->eos_sent.erase(sid) == 0 && negotiated;
    if (need_eos)
        self->impl->pending_eos.push_back(sid);
    GST_OBJECT_UNLOCK(self);
    gst_child_proxy_child_removed(GST_CHILD_PROXY(element), G_OBJECT(pad), GST_OBJECT_NAME(pad));
    GST_ELEMENT_CLASS(gst_dxinputselector_parent_class)->release_pad(element, pad);

    {
        std::lock_guard<std::mutex> lk(self->impl->warn_lock);
        self->impl->warned.erase(sid);
    }
    arrival_clear(self->impl, pad);
    {
        std::lock_guard<std::mutex> lk(self->impl->upstream_lock);
        self->impl->upstream.erase(pad);
    }
    idle_wake(self->impl);
    GST_DEBUG_OBJECT(self, "pad released stream=%d eos_queued=%d", sid, need_eos);
    /* downstream may be blocked: the application thread calling release must not wait for it */
    if (need_eos)
        gst_element_call_async(element, push_pending_eos_async, nullptr, nullptr);
}

static gboolean sel_src_event(GstAggregator *agg, GstEvent *event) noexcept
{
    if (!dxs_event_is_wrapped_upstream(event))
        return PARENT->src_event(agg, event);

    gint sid = -1;
    GstEvent *inner = dxs_event_unwrap(event, &sid);
    GstPad *target = nullptr;
    if (inner && sid >= 0) {
        GST_OBJECT_LOCK(agg);
        for (GList *l = GST_ELEMENT(agg)->sinkpads; l && !target; l = l->next)
            if (SINK_INDEX(l->data) == sid)
                target = static_cast<GstPad *>(gst_object_ref(l->data));
        GST_OBJECT_UNLOCK(agg);
    }
    if (!target) {
        GST_DEBUG_OBJECT(agg, "upstream event dropped: no pad for stream=%d type=%s", sid,
                         inner ? GST_EVENT_TYPE_NAME(inner) : "malformed");
        if (inner)
            gst_event_unref(inner);
        return FALSE;
    }
    GST_TRACE_OBJECT(agg, "event unwrapped stream=%d type=%s pad=%s", sid, GST_EVENT_TYPE_NAME(inner),
                     GST_PAD_NAME(target));
    gboolean ret = gst_pad_push_event(target, inner);
    gst_object_unref(target);
    return ret;
}

static gboolean sel_propose_allocation(GstAggregator *agg, GstAggregatorPad *pad,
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

/* device frames are only offered upstream when the element after us takes them; unlinked, the
 * answer is not known yet, so linking with device caps is allowed */
static gboolean downstream_takes_device(GstAggregator *agg)
{
    if (!gst_pad_is_linked(agg->srcpad))
        return TRUE;
    GstCaps *peer = gst_pad_peer_query_caps(agg->srcpad, nullptr);
    gboolean ok = dxs_vnpu_caps_any_feature(peer);
    if (peer)
        gst_caps_unref(peer);
    return ok;
}

/* Our src caps hide the per-pad video caps, so each pad's caps go downstream in a
 * "dxs-stream-caps" query tagged with the pad's stream id (the id stamped on its buffers);
 * dxinfer narrows them to what its preprocessors take for that stream. New ref, or NULL when no
 * element answered. */
static GstCaps *stream_caps(GstAggregator *agg, GstPad *pad, GstCaps *caps)
{
    GstQuery *q = dxs_stream_caps_query_new(SINK_INDEX(pad), caps);
    GstCaps *out = nullptr;
    if (gst_pad_peer_query(agg->srcpad, q)) {
        gint sid;
        dxs_stream_caps_query_parse(q, &sid, &out);
    }
    gst_query_unref(q);
    return out;
}

/* 1.16 aggregator can miss a serialized query on a later pad while an earlier one is empty: answer
 * ALLOCATION without queueing it, so an upstream shared by two pads (tee) cannot deadlock */
static gboolean sel_pad_query(GstPad *pad, GstObject *parent, GstQuery *query) noexcept
{
    GstAggregator *agg = GST_AGGREGATOR(parent);
    switch (GST_QUERY_TYPE(query)) {
    case GST_QUERY_ALLOCATION:
        return sel_propose_allocation(agg, GST_AGGREGATOR_PAD(pad), nullptr, query);
    case GST_QUERY_ACCEPT_CAPS: {
        GstCaps *caps;
        gst_query_parse_accept_caps(query, &caps);
        GstCaps *taken = stream_caps(agg, pad, caps);
        const gboolean refused = taken ? gst_caps_is_empty(taken) : FALSE;
        if (taken)
            gst_caps_unref(taken);
        if (refused || (dxs_vnpu_caps_any_feature(caps) && !downstream_takes_device(agg))) {
            gst_query_set_accept_caps_result(query, FALSE);
            return TRUE;
        }
        return base_pad_query(pad, parent, query);
    }
    case GST_QUERY_CAPS: {
        if (!base_pad_query(pad, parent, query))
            return FALSE;
        GstCaps *caps;
        gst_query_parse_caps_result(query, &caps);
        if (GstCaps *taken = stream_caps(agg, pad, caps)) {
            gst_query_set_caps_result(query, taken);
            gst_caps_unref(taken);
            gst_query_parse_caps_result(query, &caps);
        }
        if (dxs_vnpu_caps_any_feature(caps) && !downstream_takes_device(agg)) {
            caps = dxs_vnpu_caps_strip(gst_caps_ref(caps));
            gst_query_set_caps_result(query, caps);
            gst_caps_unref(caps);
        }
        return TRUE;
    }
    default:
        return base_pad_query(pad, parent, query);
    }
}

static GstPadChainFunction base_pad_chain;

/* GstAggregatorPad queues whatever arrives: refuse frames before caps, as GstBaseTransform does */
static GstFlowReturn sel_pad_chain(GstPad *pad, GstObject *parent, GstBuffer *buf) noexcept
{
    GstCaps *caps = gst_pad_get_current_caps(pad);
    if (!caps) {
        GST_DXINPUTSELECTOR(parent)->impl->stats.add(S_NOT_NEGOTIATED);
        GST_WARNING_OBJECT(parent, "buffer refused: caps not negotiated pad=%s pts=%" GST_TIME_FORMAT,
                           GST_PAD_NAME(pad), GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        gst_buffer_unref(buf);
        return GST_FLOW_NOT_NEGOTIATED;
    }
    GstVideoInfo vi;
    if (dxs::frame_check_info(caps, &vi))
        DXS_CHECK_FRAME_SIZE(parent, &GST_DXINPUTSELECTOR(parent)->impl->size_warned, &vi, buf);
    gst_caps_unref(caps);
    GST_DXINPUTSELECTOR(parent)->impl->stats.add(S_IN);
    arrival_set(GST_DXINPUTSELECTOR(parent)->impl, pad, buf, mono_now());
    return base_pad_chain(pad, parent, buf);
}

static GstAggregatorPad *sel_create_new_pad(GstAggregator *agg, GstPadTemplate *templ,
                                            const gchar *req_name, const GstCaps *caps) noexcept
{
    GstAggregatorPad *pad = PARENT->create_new_pad(agg, templ, req_name, caps);
    GST_DEBUG_OBJECT(agg, "pad request name=%s result=%s", GST_STR_NULL(req_name),
                     pad ? GST_PAD_NAME(pad) : "refused");
    if (pad) {
        base_pad_query = GST_PAD_QUERYFUNC(pad);
        gst_pad_set_query_function(GST_PAD(pad), GST_DEBUG_FUNCPTR(sel_pad_query));
        base_pad_chain = GST_PAD_CHAINFUNC(pad);
        gst_pad_set_chain_function(GST_PAD(pad), GST_DEBUG_FUNCPTR(sel_pad_chain));
        gst_pad_add_probe(GST_PAD(pad),
                          static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_QUERY_UPSTREAM | GST_PAD_PROBE_TYPE_PUSH),
                          upstream_latency_probe, nullptr, nullptr);
    }
    return pad;
}

/* the base class adds the pad after create_new_pad: an idle src task must rescan only now */
static void sel_pad_added(GstElement *element, GstPad *pad) noexcept
{
    if (GST_ELEMENT_CLASS(gst_dxinputselector_parent_class)->pad_added)
        GST_ELEMENT_CLASS(gst_dxinputselector_parent_class)->pad_added(element, pad);
    if (GST_PAD_IS_SINK(pad)) {
        idle_wake(GST_DXINPUTSELECTOR(element)->impl);
        gst_child_proxy_child_added(GST_CHILD_PROXY(element), G_OBJECT(pad), GST_OBJECT_NAME(pad));
    }
}

/* child proxy over the sink pads, so pipeline strings can set "sel.sink_0::source-id=cam1" */
static GObject *sel_child_by_name(GstChildProxy *proxy, const gchar *name) noexcept
{
    GstPad *pad = gst_element_get_static_pad(GST_ELEMENT(proxy), name);
    if (pad && !GST_PAD_IS_SINK(pad)) {
        gst_object_unref(pad);
        return nullptr;
    }
    return G_OBJECT(pad);
}

static GObject *sel_child_by_index(GstChildProxy *proxy, guint index) noexcept
{
    GST_OBJECT_LOCK(proxy);
    gpointer pad = g_list_nth_data(GST_ELEMENT(proxy)->sinkpads, index);
    if (pad)
        gst_object_ref(pad);
    GST_OBJECT_UNLOCK(proxy);
    return G_OBJECT(pad);
}

static guint sel_children_count(GstChildProxy *proxy) noexcept
{
    GST_OBJECT_LOCK(proxy);
    guint n = GST_ELEMENT(proxy)->numsinkpads;
    GST_OBJECT_UNLOCK(proxy);
    return n;
}

static void sel_child_proxy_init(gpointer iface, gpointer)
{
    GstChildProxyInterface *ci = static_cast<GstChildProxyInterface *>(iface);
    ci->get_child_by_name = sel_child_by_name;
    ci->get_child_by_index = sel_child_by_index;
    ci->get_children_count = sel_children_count;
}

static void sel_set_property(GObject *obj, guint id, const GValue *v, GParamSpec *ps) noexcept
{
    if (id == PROP_DROP_PIPELINE_EOS) {
        GST_OBJECT_LOCK(obj);
        GST_DXINPUTSELECTOR(obj)->drop_pipeline_eos = g_value_get_boolean(v);
        GST_OBJECT_UNLOCK(obj);
        idle_wake(GST_DXINPUTSELECTOR(obj)->impl);
        GST_DEBUG_OBJECT(obj, "property set drop-pipeline-eos=%d", g_value_get_boolean(v));
    } else {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static void sel_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    if (id == PROP_DROP_PIPELINE_EOS) {
        GST_OBJECT_LOCK(obj);
        g_value_set_boolean(v, GST_DXINPUTSELECTOR(obj)->drop_pipeline_eos);
        GST_OBJECT_UNLOCK(obj);
    } else if (id == PROP_STATS) {
        g_value_take_boxed(v, GST_DXINPUTSELECTOR(obj)->impl->stats.snapshot("dxinputselector-stats"));
    } else {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static GstStateChangeReturn sel_change_state(GstElement *element, GstStateChange t) noexcept
{
    /* the base class stops the src task while deactivating pads: do not idle through it */
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY)
        idle_wake(GST_DXINPUTSELECTOR(element)->impl, true);
    /* The pipeline hands out its clock only at PAUSED->PLAYING; without one GstAggregator cannot time
     * out, so preroll would wait for every input. The pipeline replaces this clock when it plays. */
    if (t == GST_STATE_CHANGE_READY_TO_PAUSED) {
        GST_DXINPUTSELECTOR(element)->impl->stats.reset();
        GstClock *clock = gst_element_get_clock(element);
        if (clock) {
            gst_object_unref(clock);
        } else {
            clock = gst_system_clock_obtain();
            gst_element_set_clock(element, clock);
            gst_element_set_base_time(element, gst_clock_get_time(clock));
            gst_object_unref(clock);
            GST_DEBUG_OBJECT(element, "system clock set for preroll");
        }
    }
    GstStateChangeReturn ret = GST_ELEMENT_CLASS(gst_dxinputselector_parent_class)->change_state(element, t);
    /* GStreamer 1.26+ GstAggregator waits on the clock only in PLAYING (upstream df46cfcb). Its
     * PAUSED->PLAYING step only lifts that block (no-op before 1.26), so run it to time out in PAUSED too */
    if (ret != GST_STATE_CHANGE_FAILURE &&
        (t == GST_STATE_CHANGE_READY_TO_PAUSED || t == GST_STATE_CHANGE_PLAYING_TO_PAUSED))
        GST_ELEMENT_CLASS(gst_dxinputselector_parent_class)->change_state(element, GST_STATE_CHANGE_PAUSED_TO_PLAYING);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY)
        GST_DXINPUTSELECTOR(element)->impl->stats.log(GST_CAT_DEFAULT, G_OBJECT(element),
                                                      "dxinputselector-stats");
    return ret;
}

static void sel_finalize(GObject *obj) noexcept
{
    delete GST_DXINPUTSELECTOR(obj)->impl;
    G_OBJECT_CLASS(gst_dxinputselector_parent_class)->finalize(obj);
}

static void gst_dxinputselector_class_init(GstDxInputSelectorClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstAggregatorClass *ac = GST_AGGREGATOR_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxinputselector_debug, "dxinputselector", 0, "DX-Stream N-to-1 stream multiplexer");
    released_quark = g_quark_from_static_string("dxinputselector-released");
    oc->set_property = sel_set_property;
    oc->get_property = sel_get_property;
    oc->finalize = sel_finalize;
    g_object_class_install_property(oc, PROP_DROP_PIPELINE_EOS,
        g_param_spec_boolean("drop-pipeline-eos", "Drop Pipeline EOS",
                             "Do not push EOS downstream when all inputs reached EOS, so inputs can "
                             "be added later (each stream still gets its wrapped EOS)", FALSE,
                             static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
                                                      GST_PARAM_MUTABLE_PLAYING)));
    g_object_class_install_property(oc, PROP_STATS, dxs::stats_param_spec());

    gst_element_class_set_static_metadata(ec, "DXInputSelector", "Generic",
        "Input Selection from Multi Channel Streams (N:1)", "DEEPX");
    gst_element_class_add_static_pad_template_with_gtype(ec, &sink_template,
                                                         gst_dxinputselector_pad_get_type());
    gst_element_class_add_static_pad_template_with_gtype(ec, &src_template,
                                                         GST_TYPE_AGGREGATOR_PAD);
    ec->release_pad = GST_DEBUG_FUNCPTR(sel_release_pad);
    ec->pad_added = GST_DEBUG_FUNCPTR(sel_pad_added);
    ec->change_state = GST_DEBUG_FUNCPTR(sel_change_state);

    ac->aggregate = GST_DEBUG_FUNCPTR(sel_aggregate);
    ac->clip = GST_DEBUG_FUNCPTR(sel_clip);
    ac->sink_event = GST_DEBUG_FUNCPTR(sel_sink_event);
    ac->src_event = GST_DEBUG_FUNCPTR(sel_src_event);
    ac->get_next_time = GST_DEBUG_FUNCPTR(sel_get_next_time);
    ac->propose_allocation = GST_DEBUG_FUNCPTR(sel_propose_allocation);
    ac->create_new_pad = GST_DEBUG_FUNCPTR(sel_create_new_pad);
    ac->src_query = GST_DEBUG_FUNCPTR(sel_src_query);
    ac->start = GST_DEBUG_FUNCPTR(sel_reset);
    ac->stop = GST_DEBUG_FUNCPTR(sel_reset);
}

static void gst_dxinputselector_init(GstDxInputSelector *self)
{
    self->impl = new Impl();
}
