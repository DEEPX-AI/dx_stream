#include "gstdxmsgconv.h"
#include <gmodule.h>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_map>
#include <dxstream/dxs_c_api.h>
#include <dxstream/dxs_msgconv.h>
#include "builtin_conv.h"
#include "dxs_frame_check.h"
#include "dxs_stats.h"
#include "dxs_msg_meta.h"
#include "dxs_streams.h"
#include "dxs_wrap.h"
#include "jpeg.h"

GST_DEBUG_CATEGORY_STATIC(dxmsgconv_debug);
#define GST_CAT_DEFAULT dxmsgconv_debug

enum { PROP_0, PROP_CONFIG, PROP_LIBRARY, PROP_INTERVAL, PROP_INCLUDE_FRAME, PROP_STATS };

namespace {

enum { S_IN, S_CONVERTED, S_NO_META, S_INTERVAL, S_FAILED, S_JPEG_FAILED, S_N };
const char *const stat_names[S_N] = { "frames-in", "converted", "skipped-no-meta",
                                      "skipped-interval", "convert-failed",
                                      "frame-encode-failed" };

struct Impl {
    GModule *mod = nullptr;
    const dxs_msgconv_t *conv = nullptr;
    dxs_msgconv_t table{}; /* a .so's table in this host's layout */
    void *ctx = nullptr;
    dxs::StreamInfo streams;
    bool plain = true; /* video/x-raw: one stream whatever the Meta stream_id */
    std::unordered_map<guint, guint64> seqs;
    bool failing = false;
    bool jpeg_warned = false;
    GstVideoInfo check_info; /* set_caps; valid when has_check_info */
    bool has_check_info = false;
    gint size_warned = 0;    /* atomic */
    dxs::Stats<S_N> stats{ stat_names };
};

} // namespace

struct _GstDxMsgConv {
    GstBaseTransform parent;
    gchar *config, *library;
    gint interval;
    gint include_frame;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxMsgConv, gst_dxmsgconv, GST_TYPE_BASE_TRANSFORM)

#define CAPS_STR "video/x-raw(ANY); " DXS_VIDEORAW_CAPS_STR
static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));
static GstStaticPadTemplate src_template =
    GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));

static void msgconv_close(GstDxMsgConv *self)
{
    Impl *p = self->impl;
    if (p->conv && p->ctx)
        p->conv->destroy(p->ctx);
    p->ctx = nullptr;
    p->conv = nullptr;
    if (p->mod)
        g_module_close(p->mod);
    p->mod = nullptr;
}

static bool open_failed(GstDxMsgConv *self)
{
    msgconv_close(self);
    return false;
}

static bool msgconv_open(GstDxMsgConv *self)
{
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    std::string config = self->config ? self->config : "";
    std::string library = self->library ? self->library : "";
    GST_OBJECT_UNLOCK(self);

    gchar *cfg_text = nullptr;
    if (!config.empty()) {
        GError *err = nullptr;
        if (!g_file_get_contents(config.c_str(), &cfg_text, nullptr, &err)) {
            if (g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT))
                GST_ELEMENT_ERROR(self, RESOURCE, NOT_FOUND, ("Converter config file not found"),
                                  ("config-file-path missing path=%s", config.c_str()));
            else
                GST_ELEMENT_ERROR(self, RESOURCE, OPEN_READ,
                                  ("Cannot read the converter config file"),
                                  ("config-file-path unreadable path=%s reason=%s", config.c_str(),
                                   err->message));
            g_error_free(err);
            return open_failed(self);
        }
        GST_DEBUG_OBJECT(self, "config read path=%s", config.c_str());
    }
    std::string cfg = cfg_text ? cfg_text : "{}";
    g_free(cfg_text);

    if (library.empty()) {
        p->conv = dxs_builtin_msgconv();
    } else {
        const char *lib = library.c_str();
        p->mod = g_module_open(lib, G_MODULE_BIND_LOCAL);
        if (!p->mod) {
            if (!g_file_test(lib, G_FILE_TEST_EXISTS))
                GST_ELEMENT_ERROR(self, RESOURCE, NOT_FOUND, ("Converter library not found"),
                                  ("library-file-path missing path=%s", lib));
            else
                GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Cannot load the converter library"),
                                  ("library-file-path refused path=%s reason=%s", lib,
                                   g_module_error()));
            return open_failed(self);
        }
        gpointer sym = nullptr;
        if (!g_module_symbol(p->mod, "dxs_msgconv_entry", &sym) || !sym) {
            GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Converter library has no dxs_msgconv_entry"),
                              ("entry missing path=%s: rebuild it against dxs_msgconv.h", lib));
            return open_failed(self);
        }
        const dxs_msgconv_t *c = reinterpret_cast<dxs_msgconv_entry_fn>(sym)();
        /* 4.0.0 layout; fields are only appended after last_error */
        constexpr size_t min = offsetof(dxs_msgconv_t, last_error) + sizeof(void *);
        if (!c || c->struct_size < min || c->struct_size > sizeof(dxs_msgconv_t)) {
            GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Converter library is not compatible"),
                              ("invalid dxs_msgconv_t path=%s struct_size=%zu expected=%zu "
                               "(oldest accepted %zu): rebuild it against dxs_msgconv.h", lib,
                               c ? static_cast<size_t>(c->struct_size) : 0,
                               sizeof(dxs_msgconv_t), min));
            return open_failed(self);
        }
        p->table = dxs_msgconv_t{};
        std::memcpy(&p->table, c, c->struct_size);
        p->table.struct_size = sizeof p->table;
        c = &p->table;
        if (!c->create || !c->process || !c->destroy || !c->last_error) {
            GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Converter library is not compatible"),
                              ("dxs_msgconv_t has NULL callbacks path=%s", lib));
            return open_failed(self);
        }
        p->conv = c;
    }

    void *ctx = nullptr;
    try {
        if (p->conv->create(cfg.c_str(), &ctx) != 0) {
            const char *e = ctx ? p->conv->last_error(ctx) : nullptr;
            GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Message converter could not be created"),
                              ("converter create failed reason=%s", e && *e ? e : "unknown"));
            if (ctx)
                p->conv->destroy(ctx);
            return open_failed(self);
        }
    } catch (...) {
        GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Message converter could not be created"),
                          ("converter create failed reason=exception"));
        return open_failed(self);
    }
    p->ctx = ctx;
    p->seqs.clear();
    p->failing = false;
    p->jpeg_warned = false;
    g_atomic_int_set(&p->size_warned, 0);
    GST_INFO_OBJECT(self, "converter opened library=%s config=%s",
                    library.empty() ? "built-in" : library.c_str(),
                    config.empty() ? "none" : config.c_str());
    return true;
}

static GstStateChangeReturn msgconv_change_state(GstElement *e, GstStateChange t) noexcept
{
    GstDxMsgConv *self = GST_DXMSGCONV(e);
    if (t == GST_STATE_CHANGE_NULL_TO_READY && !msgconv_open(self))
        return GST_STATE_CHANGE_FAILURE;
    if (t == GST_STATE_CHANGE_READY_TO_PAUSED)
        self->impl->stats.reset();
    GstStateChangeReturn ret = GST_ELEMENT_CLASS(gst_dxmsgconv_parent_class)->change_state(e, t);
    if (t == GST_STATE_CHANGE_PAUSED_TO_READY) {
        self->impl->stats.log(GST_CAT_DEFAULT, G_OBJECT(self), "dxmsgconv-stats");
        GST_DEBUG_OBJECT(self, "streams reset");
        self->impl->streams.clear();
        self->impl->seqs.clear();
    }
    if (t == GST_STATE_CHANGE_READY_TO_NULL ||
        (t == GST_STATE_CHANGE_NULL_TO_READY && ret == GST_STATE_CHANGE_FAILURE))
        msgconv_close(self);
    return ret;
}

static gboolean msgconv_sink_event(GstBaseTransform *bt, GstEvent *ev) noexcept
{
    bool oom = false;
    if (!GST_DXMSGCONV(bt)->impl->streams.on_event(ev, &oom) && oom) {
        GST_ELEMENT_ERROR(bt, RESOURCE, NO_SPACE_LEFT, ("Out of memory"),
                          ("cannot store the stream video info"));
        gst_event_unref(ev);
        return FALSE;
    }
    if (dxs_event_is_wrapped(ev)) {
        /* a stream that starts again or ends numbers its messages from 1 */
        gint sid = -1;
        GstEvent *inner = dxs_event_unwrap(gst_event_ref(ev), &sid);
        if (inner && sid >= 0 &&
            (GST_EVENT_TYPE(inner) == GST_EVENT_STREAM_START || GST_EVENT_TYPE(inner) == GST_EVENT_EOS) &&
            GST_DXMSGCONV(bt)->impl->seqs.erase(static_cast<guint>(sid)))
            GST_DEBUG_OBJECT(bt, "seq reset event=%s stream=%d", GST_EVENT_TYPE_NAME(inner), sid);
        if (inner)
            gst_event_unref(inner);
    }
    return GST_BASE_TRANSFORM_CLASS(gst_dxmsgconv_parent_class)->sink_event(bt, ev);
}

static gboolean msgconv_set_caps(GstBaseTransform *bt, GstCaps *incaps, GstCaps *) noexcept
{
    Impl *p = GST_DXMSGCONV(bt)->impl;
    p->plain = !dxs_caps_is_videoraw(incaps);
    p->has_check_info = dxs::frame_check_info(incaps, &p->check_info);
    GST_DEBUG_OBJECT(bt, "caps set plain=%d size_check=%d caps=%" GST_PTR_FORMAT, p->plain,
                     p->has_check_info, incaps);
    return TRUE;
}

/* Reference timestamp as Unix ns: x-ntp (RTCP sender report) first, else x-unix. */
static guint64 ref_ts_unix_ns(GstBuffer *buf)
{
    static GstStaticCaps ntp = GST_STATIC_CAPS("timestamp/x-ntp");
    static GstStaticCaps unix_ = GST_STATIC_CAPS("timestamp/x-unix");
    const guint64 ntp_to_unix = G_GUINT64_CONSTANT(2208988800) * GST_SECOND;
    GstReferenceTimestampMeta *m =
        gst_buffer_get_reference_timestamp_meta(buf, gst_static_caps_get(&ntp));
    if (m && GST_CLOCK_TIME_IS_VALID(m->timestamp) && m->timestamp >= ntp_to_unix)
        return m->timestamp - ntp_to_unix;
    m = gst_buffer_get_reference_timestamp_meta(buf, gst_static_caps_get(&unix_));
    return m ? m->timestamp : GST_CLOCK_TIME_NONE;
}

static GstFlowReturn msgconv_transform_ip(GstBaseTransform *bt, GstBuffer *buf) noexcept
{
    GstDxMsgConv *self = GST_DXMSGCONV(bt);
    Impl *p = self->impl;
    if (p->has_check_info)
        DXS_CHECK_FRAME_SIZE(self, &p->size_warned, &p->check_info, buf);
    p->stats.add(S_IN);
    dxs_frame_t *frame = dxs_buffer_get_frame_meta(buf);
    if (!frame || !p->conv) {
        p->stats.add(S_NO_META);
        GST_LOG_OBJECT(self, "frame not converted: no frame meta pts=%" GST_TIME_FORMAT,
                       GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_OK;
    }
    guint sid = frame->stream_id;
    guint64 seq = ++p->seqs[sid];
    if (seq % static_cast<guint64>(g_atomic_int_get(&self->interval)) != 0) {
        p->stats.add(S_INTERVAL);
        GST_LOG_OBJECT(self, "frame skipped: message interval stream=%u seq=%" G_GUINT64_FORMAT
                       " pts=%" GST_TIME_FORMAT, sid, seq, GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_OK;
    }

    const GstVideoInfo *info = p->streams.get(p->plain ? 0 : sid);
    gchar *b64 = nullptr;
    if (g_atomic_int_get(&self->include_frame)) {
        GError *err = nullptr;
        b64 = info ? dxs_jpeg_encode_b64(buf, info, &err) : nullptr;
        const char *why = err ? err->message : info ? "empty result" : "caps unknown";
        if (!b64)
            p->stats.add(S_JPEG_FAILED);
        if (!b64 && !p->jpeg_warned) {
            GST_ELEMENT_WARNING(self, STREAM, ENCODE,
                                ("Cannot encode the frame as JPEG; messages are sent without it"),
                                ("jpeg encode failed stream=%u reason=%s", sid, why));
            p->jpeg_warned = true;
        } else if (!b64) {
            GST_LOG_OBJECT(self, "jpeg encode failed stream=%u reason=%s", sid, why);
        } else {
            GST_TRACE_OBJECT(self, "jpeg encoded stream=%u base64_bytes=%zu", sid, strlen(b64));
        }
        g_clear_error(&err);
    }
    dxs_msg_input_t in = {};
    in.struct_size = sizeof in;
    in.stream_id = sid;
    in.seq_id = seq;
    in.width = info ? GST_VIDEO_INFO_WIDTH(info) : 0;
    in.height = info ? GST_VIDEO_INFO_HEIGHT(info) : 0;
    in.frame = frame;
    in.frame_jpeg_b64 = b64;
    in.pts = GST_BUFFER_PTS(buf);
    in.ref_ts_ns = ref_ts_unix_ns(buf);
    in.source_id = dxs_frame_get_source_id(frame);
    GST_TRACE_OBJECT(self, "converter input stream=%u seq=%" G_GUINT64_FORMAT
                     " size=%dx%d objects=%u jpeg=%d", sid, seq, in.width, in.height,
                     dxs_frame_get_num_objects(frame), b64 != nullptr);
    const char *out = nullptr;
    size_t len = 0;
    int rc;
    try {
        rc = p->conv->process(p->ctx, &in, &out, &len);
    } catch (...) {
        g_free(b64);
        p->stats.add(S_FAILED);
        GST_ELEMENT_ERROR(self, LIBRARY, FAILED, ("Message converter failed"),
                          ("converter process threw an exception stream=%u seq=%" G_GUINT64_FORMAT,
                           sid, seq));
        return GST_FLOW_ERROR;
    }
    g_free(b64);
    if (rc != 0 || !out) {
        p->stats.add(S_FAILED);
        const char *e = p->conv->last_error(p->ctx);
        /* one bus warning per run of failures */
        if (!p->failing)
            GST_ELEMENT_WARNING(self, STREAM, ENCODE, ("Message converter failed: %s", e && *e ? e : "unknown"),
                                ("converter process failed stream=%u seq=%" G_GUINT64_FORMAT
                                 " ret=%d", sid, seq, rc));
        else
            GST_LOG_OBJECT(self, "converter process failed stream=%u seq=%" G_GUINT64_FORMAT
                           " ret=%d reason=%s", sid, seq, rc, e && *e ? e : "unknown");
        p->failing = true;
        return GST_FLOW_OK;
    }
    if (p->failing)
        GST_DEBUG_OBJECT(self, "converter recovered stream=%u seq=%" G_GUINT64_FORMAT, sid, seq);
    p->failing = false;
    GST_LOG_OBJECT(self, "frame converted stream=%u seq=%" G_GUINT64_FORMAT " pts=%" GST_TIME_FORMAT
                   " objects=%u bytes=%zu", sid, seq, GST_TIME_ARGS(GST_BUFFER_PTS(buf)),
                   dxs_frame_get_num_objects(frame), len);
    GBytes *bytes = g_bytes_new(out, len);
    gchar *key = in.source_id ? g_strdup(in.source_id) : g_strdup_printf("%u", sid);
    dxs_buffer_add_msg_meta(buf, bytes, key);
    p->stats.add(S_CONVERTED);
    g_bytes_unref(bytes);
    return GST_FLOW_OK;
}

static void msgconv_set_property(GObject *obj, guint id, const GValue *v, GParamSpec *ps) noexcept
{
    GstDxMsgConv *self = GST_DXMSGCONV(obj);
    switch (id) {
    case PROP_CONFIG:
        GST_OBJECT_LOCK(self);
        g_free(self->config);
        self->config = g_value_dup_string(v);
        GST_OBJECT_UNLOCK(self);
        break;
    case PROP_LIBRARY:
        GST_OBJECT_LOCK(self);
        g_free(self->library);
        self->library = g_value_dup_string(v);
        GST_OBJECT_UNLOCK(self);
        break;
    case PROP_INTERVAL: g_atomic_int_set(&self->interval, g_value_get_int(v)); break;
    case PROP_INCLUDE_FRAME: g_atomic_int_set(&self->include_frame, g_value_get_boolean(v)); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps); return;
    }
    if (gst_debug_category_get_threshold(dxmsgconv_debug) >= GST_LEVEL_DEBUG) {
        gchar *val = g_strdup_value_contents(v);
        GST_DEBUG_OBJECT(self, "property set %s=%s", ps->name, val);
        g_free(val);
    }
}

static void msgconv_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    GstDxMsgConv *self = GST_DXMSGCONV(obj);
    switch (id) {
    case PROP_CONFIG:
        GST_OBJECT_LOCK(self);
        g_value_set_string(v, self->config);
        GST_OBJECT_UNLOCK(self);
        break;
    case PROP_LIBRARY:
        GST_OBJECT_LOCK(self);
        g_value_set_string(v, self->library);
        GST_OBJECT_UNLOCK(self);
        break;
    case PROP_INTERVAL: g_value_set_int(v, g_atomic_int_get(&self->interval)); break;
    case PROP_INCLUDE_FRAME:
        g_value_set_boolean(v, g_atomic_int_get(&self->include_frame));
        break;
    case PROP_STATS: g_value_take_boxed(v, self->impl->stats.snapshot("dxmsgconv-stats")); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
    }
}

static void msgconv_finalize(GObject *obj) noexcept
{
    GstDxMsgConv *self = GST_DXMSGCONV(obj);
    msgconv_close(self);
    g_free(self->config);
    g_free(self->library);
    delete self->impl;
    G_OBJECT_CLASS(gst_dxmsgconv_parent_class)->finalize(obj);
}

static void gst_dxmsgconv_init(GstDxMsgConv *self)
{
    self->interval = 1;
    self->impl = new Impl();
    gst_base_transform_set_in_place(GST_BASE_TRANSFORM(self), TRUE);
    gst_base_transform_set_passthrough(GST_BASE_TRANSFORM(self), FALSE);
}

#define PFLAGS static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)
#define PFLAGS_PLAYING static_cast<GParamFlags>(PFLAGS | GST_PARAM_MUTABLE_PLAYING)

static void gst_dxmsgconv_class_init(GstDxMsgConvClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstBaseTransformClass *bc = GST_BASE_TRANSFORM_CLASS(klass);
    GST_DEBUG_CATEGORY_INIT(dxmsgconv_debug, "dxmsgconv", 0, "DX-Stream message converter");
    oc->set_property = msgconv_set_property;
    oc->get_property = msgconv_get_property;
    oc->finalize = msgconv_finalize;
    ec->change_state = msgconv_change_state;
    bc->sink_event = msgconv_sink_event;
    bc->set_caps = msgconv_set_caps;
    bc->transform_ip = msgconv_transform_ip;

    g_object_class_install_property(oc, PROP_CONFIG,
        g_param_spec_string("config-file-path", "Config file path",
                            "File passed verbatim to the converter's create() "
                            "(ignored by the built-in converter); read at NULL->READY",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_LIBRARY,
        g_param_spec_string("library-file-path", "Library file path",
                            "Custom converter .so built against dxs_msgconv.h "
                            "(unset: built-in JSON); loaded at NULL->READY",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_INTERVAL,
        g_param_spec_int("message-interval", "Message interval",
                         "Convert every Nth frame of each stream", 1, 10000, 1, PFLAGS_PLAYING));
    g_object_class_install_property(oc, PROP_INCLUDE_FRAME,
        g_param_spec_boolean("include-frame", "Include frame",
                             "Pass the frame as base64 JPEG to the converter", FALSE,
                             PFLAGS_PLAYING));
    g_object_class_install_property(oc, PROP_STATS, dxs::stats_param_spec());

    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_add_static_pad_template(ec, &src_template);
    gst_element_class_set_static_metadata(ec, "DXMsgConv", "Filter/Metadata",
                                          "Converts frame metadata into messages", "DEEPX");
}
