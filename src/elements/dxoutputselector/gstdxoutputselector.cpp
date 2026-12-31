#include "gstdxoutputselector.h"
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <vector>
#include <gst/base/gstflowcombiner.h>
#include <dxstream/dxs_c_api.h>
#include "dxs_frame_check.h"
#include "dxs_wrap.h"

GST_DEBUG_CATEGORY_STATIC(dxoutputselector_debug);
#define GST_CAT_DEFAULT dxoutputselector_debug

namespace {

enum { STICKY_START, STICKY_CAPS, STICKY_SEGMENT, N_STICKY };

struct Stream {
    GstPad *pad = nullptr;              /* src_<sid>, owned ref */
    GstEvent *sticky[N_STICKY] = {};    /* replayed to a pad requested later */
    bool eos = false;

    void set_sticky(int i, GstEvent *ev) { gst_event_replace(&sticky[i], ev); }
    void clear() {
        for (auto &e : sticky)
            gst_event_replace(&e, nullptr);
        eos = false;
    }
    bool empty() const { return !pad && !sticky[STICKY_START] && !sticky[STICKY_CAPS] &&
                                !sticky[STICKY_SEGMENT]; }
};

struct Impl {
    std::mutex lock;                 /* guards everything below except raw */
    std::map<guint, Stream> streams;
    GstEvent *pending_start = nullptr; /* plain STREAM_START, held until CAPS tells the mode */
    GstEvent *plain[N_STICKY] = {};    /* raw mode: sticky events every src pad gets, now and when requested */
    GstFlowCombiner *flow = gst_flow_combiner_new(); /* holds the src pads */
    std::set<guint> warned_sids;       /* streams without a src pad already reported */
    std::atomic<bool> raw{false};      /* sink caps are plain video/x-raw (no dxinputselector upstream) */
    GstVideoInfo check_info;           /* sink caps, streaming thread; valid when has_check_info */
    bool has_check_info = false;
    gint size_warned = 0;              /* atomic, cleared on a full reset */

    ~Impl() {
        gst_flow_combiner_free(flow);
        for (auto &kv : streams) {
            kv.second.clear();
            if (kv.second.pad)
                gst_object_unref(kv.second.pad);
        }
        gst_event_replace(&pending_start, nullptr);
        for (auto &e : plain)
            gst_event_replace(&e, nullptr);
    }
};

} // namespace

struct _GstDxOutputSelector {
    GstElement parent;
    GstPad *sinkpad;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxOutputSelector, gst_dxoutputselector, GST_TYPE_ELEMENT)

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
    "sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(DXS_VIDEORAW_CAPS_STR "; video/x-raw"));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE(
    "src_%u", GST_PAD_SRC, GST_PAD_REQUEST, GST_STATIC_CAPS("video/x-raw"));

#define SRC_INDEX(p) dxs_pad_index(GST_PAD(p), "src_")
/* not OBJECT_LOCK: storing sticky CAPS notifies and takes the element lock */
#define LOCK(self) (self)->impl->lock.lock()
#define UNLOCK(self) (self)->impl->lock.unlock()

/* Pushes ev to src_<sid> after recording it for late pads. Takes ownership. */
static gboolean route_event(GstDxOutputSelector *self, guint sid, GstEvent *ev)
{
    GstPad *pad = nullptr;
    LOCK(self);
    Stream &s = self->impl->streams[sid];
    switch (GST_EVENT_TYPE(ev)) {
    case GST_EVENT_STREAM_START:
        s.clear();
        s.set_sticky(STICKY_START, ev);
        break;
    case GST_EVENT_CAPS:
        s.set_sticky(STICKY_CAPS, ev);
        break;
    case GST_EVENT_SEGMENT:
        s.set_sticky(STICKY_SEGMENT, ev);
        break;
    case GST_EVENT_EOS:
        s.eos = true;
        break;
    default:
        break;
    }
    if (s.pad)
        pad = GST_PAD(gst_object_ref(s.pad));
    UNLOCK(self);

    if (!pad) {
        GST_DEBUG_OBJECT(self, "event dropped: no src pad stream=%u type=%s", sid,
                         GST_EVENT_TYPE_NAME(ev));
        gst_event_unref(ev);
        return TRUE;
    }
    GST_TRACE_OBJECT(self, "event routed stream=%u type=%s pad=%s", sid, GST_EVENT_TYPE_NAME(ev),
                     GST_PAD_NAME(pad));
    gboolean ret = gst_pad_push_event(pad, ev);
    gst_object_unref(pad);
    return ret;
}

/* src pad's stream-start from the plain one: src_0 keeps it, src_<n> gets stream-id upstream/src_<n> with the
 * same group, flags and seqnum. Returns a new reference. */
static GstEvent *pad_stream_start(GstEvent *plain, GstPad *pad)
{
    if (SRC_INDEX(pad) == 0)
        return gst_event_ref(plain);
    const gchar *up = nullptr;
    gst_event_parse_stream_start(plain, &up);
    gchar *id = g_strdup_printf("%s/%s", up, GST_PAD_NAME(pad));
    GstEvent *ev = gst_event_new_stream_start(id);
    g_free(id);
    guint group;
    if (gst_event_parse_group_id(plain, &group))
        gst_event_set_group_id(ev, group);
    GstStreamFlags flags;
    gst_event_parse_stream_flags(plain, &flags);
    gst_event_set_stream_flags(ev, flags);
    gst_event_set_seqnum(ev, gst_event_get_seqnum(plain));
    return ev;
}

/* Raw mode: pushes a plain sticky event to every src pad and keeps it for pads requested later.
 * Takes ownership. TRUE when no pad or any pad accepts it. */
static gboolean broadcast_plain(GstDxOutputSelector *self, int i, GstEvent *ev)
{
    std::vector<GstPad *> pads;
    LOCK(self);
    if (i == STICKY_START)
        for (auto &e : self->impl->plain)
            gst_event_replace(&e, nullptr);
    gst_event_replace(&self->impl->plain[i], ev);
    for (auto &kv : self->impl->streams) {
        if (!kv.second.pad)
            continue;
        if (i == STICKY_START)
            kv.second.eos = false;
        pads.push_back(GST_PAD(gst_object_ref(kv.second.pad)));
    }
    UNLOCK(self);
    gboolean ret = pads.empty();
    for (GstPad *p : pads) {
        GST_TRACE_OBJECT(self, "event routed type=%s pad=%s", GST_EVENT_TYPE_NAME(ev), GST_PAD_NAME(p));
        ret |= gst_pad_push_event(p, i == STICKY_START ? pad_stream_start(ev, p) : gst_event_ref(ev));
        gst_object_unref(p);
    }
    gst_event_unref(ev);
    return ret;
}

static std::vector<GstPad *> ref_pads(GstDxOutputSelector *self)
{
    std::vector<GstPad *> pads;
    LOCK(self);
    for (auto &kv : self->impl->streams)
        if (kv.second.pad)
            pads.push_back(GST_PAD(gst_object_ref(kv.second.pad)));
    UNLOCK(self);
    return pads;
}

static gboolean broadcast_event(GstDxOutputSelector *self, GstEvent *ev)
{
    std::vector<GstPad *> pads = ref_pads(self);
    gboolean ret = pads.empty();
    for (GstPad *p : pads) {
        ret |= gst_pad_push_event(p, gst_event_ref(ev));
        gst_object_unref(p);
    }
    gst_event_unref(ev);
    return ret;
}

/* EOS: end every src pad that has not seen EOS, so downstream never waits on it. Takes ownership. */
static void finish_all(GstDxOutputSelector *self, GstEvent *eos)
{
    std::vector<GstPad *> pads;
    LOCK(self);
    for (auto &kv : self->impl->streams) {
        if (kv.second.pad && !kv.second.eos) {
            kv.second.eos = true;
            pads.push_back(GST_PAD(gst_object_ref(kv.second.pad)));
        }
    }
    UNLOCK(self);
    for (GstPad *p : pads) {
        GstEvent *ss = gst_pad_get_sticky_event(p, GST_EVENT_STREAM_START, 0);
        if (ss) {
            gst_event_unref(ss);
        } else {
            gchar *id = gst_pad_create_stream_id(p, GST_ELEMENT(self), GST_PAD_NAME(p));
            gst_pad_push_event(p, gst_event_new_stream_start(id));
            g_free(id);
        }
        GST_DEBUG_OBJECT(self, "stream ended at eos pad=%s", GST_PAD_NAME(p));
        gst_pad_push_event(p, gst_event_ref(eos));
        gst_object_unref(p);
    }
    gst_event_unref(eos);
}

static void reset_streams(GstDxOutputSelector *self, bool keep_start_caps)
{
    LOCK(self);
    for (auto it = self->impl->streams.begin(); it != self->impl->streams.end();) {
        Stream &s = it->second;
        if (keep_start_caps) {
            s.set_sticky(STICKY_SEGMENT, nullptr);
            s.eos = false;
        } else {
            s.clear();
        }
        it = s.empty() ? self->impl->streams.erase(it) : std::next(it);
    }
    gst_event_replace(&self->impl->plain[STICKY_SEGMENT], nullptr);
    if (!keep_start_caps) {
        gst_event_replace(&self->impl->plain[STICKY_START], nullptr);
        gst_event_replace(&self->impl->plain[STICKY_CAPS], nullptr);
        gst_event_replace(&self->impl->pending_start, nullptr);
        self->impl->warned_sids.clear();
        g_atomic_int_set(&self->impl->size_warned, 0);
    }
    gst_flow_combiner_reset(self->impl->flow);
    UNLOCK(self);
}

static gboolean sel_sink_event(GstPad *pad, GstObject *parent, GstEvent *ev) noexcept
{
    (void)pad;
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(parent);
    Impl *impl = self->impl;

    if (dxs_event_is_wrapped(ev)) {
        gint sid = -1;
        GstEvent *inner = dxs_event_unwrap(ev, &sid);
        if (!inner) {
            GST_WARNING_OBJECT(self, "wrapped event refused: malformed");
            return FALSE;
        }
        if (sid < 0) {
            GST_WARNING_OBJECT(self, "wrapped event dropped: invalid stream id stream=%d type=%s", sid,
                               GST_EVENT_TYPE_NAME(inner));
            gst_event_unref(inner);
            return TRUE;
        }
        return route_event(self, static_cast<guint>(sid), inner);
    }

    switch (GST_EVENT_TYPE(ev)) {
    case GST_EVENT_STREAM_START:
        /* the media type is known only at CAPS: hold it until then */
        LOCK(self);
        gst_event_replace(&impl->pending_start, ev);
        UNLOCK(self);
        gst_event_unref(ev);
        return TRUE;
    case GST_EVENT_CAPS: {
        GstCaps *caps;
        gst_event_parse_caps(ev, &caps);
        bool raw = !dxs_caps_is_videoraw(caps);
        impl->raw = raw;
        impl->has_check_info = dxs::frame_check_info(caps, &impl->check_info);
        GST_DEBUG_OBJECT(self, "sink caps mode=%s caps=%" GST_PTR_FORMAT, raw ? "raw" : "domain", caps);
        LOCK(self);
        GstEvent *start = impl->pending_start;
        impl->pending_start = nullptr;
        UNLOCK(self);
        if (!raw) {
            if (start)
                gst_event_unref(start);
            gst_event_unref(ev);
            return TRUE;
        }
        if (start)
            broadcast_plain(self, STICKY_START, start);
        return broadcast_plain(self, STICKY_CAPS, ev);
    }
    case GST_EVENT_SEGMENT:
        if (impl->raw)
            return broadcast_plain(self, STICKY_SEGMENT, ev);
        gst_event_unref(ev);
        return TRUE;
    case GST_EVENT_EOS:
        GST_DEBUG_OBJECT(self, "eos mode=%s", impl->raw ? "raw" : "domain");
        finish_all(self, ev);
        return TRUE;
    case GST_EVENT_FLUSH_STOP:
        GST_DEBUG_OBJECT(self, "flush stop");
        reset_streams(self, true);
        return broadcast_event(self, ev);
    default:
        return broadcast_event(self, ev);
    }
}

static GstPad *pad_for(GstDxOutputSelector *self, guint sid)
{
    GstPad *pad = nullptr;
    LOCK(self);
    auto it = self->impl->streams.find(sid);
    if (it != self->impl->streams.end() && it->second.pad)
        pad = GST_PAD(gst_object_ref(it->second.pad));
    UNLOCK(self);
    return pad;
}

static GstFlowReturn sel_chain(GstPad *pad, GstObject *parent, GstBuffer *buf) noexcept
{
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(parent);
    if (!gst_pad_has_current_caps(pad)) {
        GST_WARNING_OBJECT(self, "buffer refused: caps not negotiated pts=%" GST_TIME_FORMAT,
                           GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        gst_buffer_unref(buf);
        return GST_FLOW_NOT_NEGOTIATED;
    }
    if (self->impl->has_check_info)
        DXS_CHECK_FRAME_SIZE(self, &self->impl->size_warned, &self->impl->check_info, buf);
    const dxs_frame_t *f = dxs_buffer_get_frame_meta(buf);
    guint sid = f ? f->stream_id : 0;

    if (sid > static_cast<guint>(G_MAXINT)) {
        GST_WARNING_OBJECT(self, "buffer dropped: stream id out of range stream=%u", sid);
        gst_buffer_unref(buf);
        return GST_FLOW_OK;
    }
    GstPad *target = pad_for(self, sid);
    if (!target) {
        LOCK(self);
        bool first = self->impl->warned_sids.insert(sid).second;
        UNLOCK(self);
        if (first)
            GST_WARNING_OBJECT(self, "buffers dropped: no src pad stream=%u", sid);
        else
            GST_LOG_OBJECT(self, "buffer dropped: no src pad stream=%u pts=%" GST_TIME_FORMAT, sid,
                           GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        gst_buffer_unref(buf);
        return GST_FLOW_OK;
    }
    GST_LOG_OBJECT(self, "buffer routed stream=%u pts=%" GST_TIME_FORMAT " pad=%s", sid,
                   GST_TIME_ARGS(GST_BUFFER_PTS(buf)), GST_PAD_NAME(target));
    GstFlowReturn ret = gst_pad_push(target, buf);
    LOCK(self);
    auto it = self->impl->streams.find(sid);
    if (it != self->impl->streams.end() && it->second.pad == target) {
        /* one unlinked or finished branch must not stop the other streams */
        ret = gst_flow_combiner_update_pad_flow(self->impl->flow, target, ret);
    } else if (ret == GST_FLOW_FLUSHING || ret == GST_FLOW_NOT_LINKED || ret == GST_FLOW_EOS) {
        ret = GST_FLOW_OK; /* the pad was released during the push */
    }
    UNLOCK(self);
    if (ret != GST_FLOW_OK)
        GST_DEBUG_OBJECT(self, "push failed stream=%u flow=%s", sid, gst_flow_get_name(ret));
    gst_object_unref(target);
    return ret;
}

static gboolean sel_src_event(GstPad *pad, GstObject *parent, GstEvent *ev) noexcept
{
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(parent);
    switch (GST_EVENT_TYPE(ev)) {
    case GST_EVENT_QOS:
    case GST_EVENT_RECONFIGURE:
        if (!self->impl->raw) {
            GST_TRACE_OBJECT(self, "upstream event wrapped stream=%d type=%s", SRC_INDEX(pad),
                             GST_EVENT_TYPE_NAME(ev));
            ev = dxs_event_wrap_upstream(SRC_INDEX(pad), ev);
        }
        break;
    default:
        break;
    }
    return gst_pad_push_event(self->sinkpad, ev);
}

static gboolean sel_src_query(GstPad *pad, GstObject *parent, GstQuery *query) noexcept
{
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(parent);
    switch (GST_QUERY_TYPE(query)) {
    case GST_QUERY_CAPS:
    case GST_QUERY_ACCEPT_CAPS:
    case GST_QUERY_ALLOCATION:
        return gst_pad_query_default(pad, parent, query);
    default:
        return gst_pad_peer_query(self->sinkpad, query);
    }
}

static GstStaticCaps domain_caps = GST_STATIC_CAPS(DXS_VIDEORAW_CAPS_STR);

/* domain caps, or plain video/x-raw that src_0's peer accepts (raw mode) */
static GstCaps *sink_caps(GstDxOutputSelector *self, GstCaps *filter)
{
    GstCaps *raw = gst_caps_new_empty_simple("video/x-raw");
    GstPad *src0 = pad_for(self, 0);
    if (src0) {
        GstCaps *peer = gst_pad_peer_query_caps(src0, raw);
        gst_caps_unref(raw);
        raw = peer;
        gst_object_unref(src0);
    }
    GstCaps *caps = gst_caps_merge(gst_static_caps_get(&domain_caps), raw);
    if (filter) {
        GstCaps *f = gst_caps_intersect_full(filter, caps, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(caps);
        caps = f;
    }
    return caps;
}

static gboolean sel_sink_query(GstPad *pad, GstObject *parent, GstQuery *query) noexcept
{
    (void)pad;
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(parent);
    switch (GST_QUERY_TYPE(query)) {
    case GST_QUERY_CAPS: {
        GstCaps *filter;
        gst_query_parse_caps(query, &filter);
        GstCaps *caps = sink_caps(self, filter);
        gst_query_set_caps_result(query, caps);
        gst_caps_unref(caps);
        return TRUE;
    }
    case GST_QUERY_ACCEPT_CAPS: {
        GstCaps *caps;
        gst_query_parse_accept_caps(query, &caps);
        GstCaps *allowed = sink_caps(self, nullptr);
        gst_query_set_accept_caps_result(query, gst_caps_is_subset(caps, allowed));
        gst_caps_unref(allowed);
        return TRUE;
    }
    case GST_QUERY_ALLOCATION: {
        /* only plain video/x-raw matches what a src peer accepts */
        GstCaps *caps = nullptr;
        gst_query_parse_allocation(query, &caps, nullptr);
        if (caps && !dxs_caps_is_videoraw(caps)) {
            GstPad *target = pad_for(self, 0);
            if (target) {
                gst_pad_peer_query(target, query);
                gst_object_unref(target);
            }
        }
        gst_query_add_allocation_meta(query, DXS_FRAME_META_API_TYPE, nullptr);
        return TRUE;
    }
    default: {
        gboolean ret = FALSE;
        for (GstPad *p : ref_pads(self)) {
            if (!ret && gst_pad_is_linked(p))
                ret = gst_pad_peer_query(p, query);
            gst_object_unref(p);
        }
        return ret;
    }
    }
}

static GstPad *sel_request_pad(GstElement *element, GstPadTemplate *templ, const gchar *req_name,
                               const GstCaps *caps) noexcept
{
    (void)caps;
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(element);
    auto &streams = self->impl->streams;

    LOCK(self);
    gint64 idx;
    if (req_name) {
        idx = dxs_name_index(req_name, "src_");
    } else {
        idx = 0;
        for (auto it = streams.find(0); it != streams.end() && it->first == idx; ++it)
            if (it->second.pad)
                idx++;
            else
                break;
    }
    auto it = idx >= 0 ? streams.find(static_cast<guint>(idx)) : streams.end();
    bool taken = it != streams.end() && it->second.pad;
    UNLOCK(self);
    if (idx < 0 || taken) {
        GST_WARNING_OBJECT(self, "pad request refused: invalid or duplicate name name=%s",
                           GST_STR_NULL(req_name));
        return nullptr;
    }

    gchar *name = g_strdup_printf("src_%" G_GINT64_FORMAT, idx);
    GstPad *pad = gst_pad_new_from_template(templ, name);
    g_free(name);
    gst_pad_set_event_function(pad, GST_DEBUG_FUNCPTR(sel_src_event));
    gst_pad_set_query_function(pad, GST_DEBUG_FUNCPTR(sel_src_query));
    gst_pad_use_fixed_caps(pad);
    if (!gst_element_add_pad(element, pad))
        return nullptr;

    /* under the lock so a concurrent route_event cannot be overtaken by an older replay */
    LOCK(self);
    Stream &s = streams[static_cast<guint>(idx)];
    if (self->impl->raw) {
        for (int i = 0; i < N_STICKY; i++) {
            GstEvent *ev = self->impl->plain[i];
            if (!ev)
                continue;
            if (i == STICKY_START) {
                ev = pad_stream_start(ev, pad);
                gst_pad_store_sticky_event(pad, ev);
                gst_event_unref(ev);
            } else {
                gst_pad_store_sticky_event(pad, ev);
            }
        }
    } else {
        for (GstEvent *ev : s.sticky)
            if (ev)
                gst_pad_store_sticky_event(pad, ev);
    }
    s.pad = GST_PAD(gst_object_ref(pad));
    s.eos = false; /* EOS is not replayed: a late pad gets it at domain EOS */
    gst_flow_combiner_add_pad(self->impl->flow, pad);
    self->impl->warned_sids.erase(static_cast<guint>(idx));
    UNLOCK(self);
    GST_DEBUG_OBJECT(self, "pad requested name=%s stream=%" G_GINT64_FORMAT, GST_PAD_NAME(pad), idx);
    return pad;
}

static void sel_release_pad(GstElement *element, GstPad *pad) noexcept
{
    GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(element);
    gint idx = SRC_INDEX(pad);
    LOCK(self);
    auto it = self->impl->streams.find(static_cast<guint>(idx));
    if (idx >= 0 && it != self->impl->streams.end() && it->second.pad == pad) {
        gst_flow_combiner_remove_pad(self->impl->flow, pad);
        gst_object_unref(it->second.pad);
        it->second.pad = nullptr;
        if (it->second.empty())
            self->impl->streams.erase(it);
    }
    UNLOCK(self);
    GST_DEBUG_OBJECT(self, "pad released name=%s stream=%d", GST_PAD_NAME(pad), idx);
    gst_pad_set_active(pad, FALSE);
    gst_element_remove_pad(element, pad);
}

static GstStateChangeReturn sel_change_state(GstElement *element, GstStateChange t) noexcept
{
    GstStateChangeReturn ret =
        GST_ELEMENT_CLASS(gst_dxoutputselector_parent_class)->change_state(element, t);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
        GstDxOutputSelector *self = GST_DXOUTPUTSELECTOR(element);
        GST_DEBUG_OBJECT(self, "streams reset");
        reset_streams(self, false);
        self->impl->raw = false;
    }
    return ret;
}

static void sel_finalize(GObject *obj) noexcept
{
    delete GST_DXOUTPUTSELECTOR(obj)->impl;
    G_OBJECT_CLASS(gst_dxoutputselector_parent_class)->finalize(obj);
}

static void gst_dxoutputselector_class_init(GstDxOutputSelectorClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);

    GST_DEBUG_CATEGORY_INIT(dxoutputselector_debug, "dxoutputselector", 0, "DX-Stream 1-to-N stream demultiplexer");
    oc->finalize = sel_finalize;
    gst_element_class_set_static_metadata(ec, "DXOutputSelector", "Generic",
        "Routing N output stream from Input N Logical stream (1:N)", "DEEPX");
    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_add_static_pad_template(ec, &src_template);
    ec->request_new_pad = GST_DEBUG_FUNCPTR(sel_request_pad);
    ec->release_pad = GST_DEBUG_FUNCPTR(sel_release_pad);
    ec->change_state = GST_DEBUG_FUNCPTR(sel_change_state);
}

static void gst_dxoutputselector_init(GstDxOutputSelector *self)
{
    self->impl = new Impl();
    self->sinkpad = gst_pad_new_from_static_template(&sink_template, "sink");
    gst_pad_set_chain_function(self->sinkpad, GST_DEBUG_FUNCPTR(sel_chain));
    gst_pad_set_event_function(self->sinkpad, GST_DEBUG_FUNCPTR(sel_sink_event));
    gst_pad_set_query_function(self->sinkpad, GST_DEBUG_FUNCPTR(sel_sink_query));
    gst_element_add_pad(GST_ELEMENT(self), self->sinkpad);
}
