#include "gstdxmsgbroker.h"
#include <glib/gstdio.h>
#ifdef G_OS_WIN32
#define R_OK 4 /* <io.h> access() mode */
#else
#include <unistd.h>
#endif
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include "dxmsgconv/dxs_msg_meta.h"
#include "dxs_broker_ops.h"
#include "dxs_module.h"
#include "dxs_post.h"
#include "dxs_stats.h"
#include "dxs_wrap.h"

GST_DEBUG_CATEGORY_STATIC(dxmsgbroker_debug);
#define GST_CAT_DEFAULT dxmsgbroker_debug

enum { PROP_0, PROP_BROKER_NAME, PROP_CONN_INFO, PROP_CONFIG, PROP_TOPIC, PROP_STATS };

#define EOS_FLUSH_MS 10000
#define FLUSH_SLICE_MS 50
#define DROP_WARN_GAP_US (10 * G_USEC_PER_SEC)
/* stop() waits this long for a stuck send before leaving it to the sender thread */
#define SHUTDOWN_MS 1000

namespace {

enum { S_IN, S_NO_MSG, S_SENT, S_QUEUED, S_FULL, S_FAILED, S_STUCK, S_ABANDONED, S_LOST, S_N };
const char *const stat_names[S_N] = { "messages-in", "skipped-no-message", "sent", "queued",
                                      "dropped-queue-full", "dropped-send-failed", "dropped-stuck",
                                      "abandoned", "delivery-failed" };

using BrokerStats = dxs::Stats<S_N>;

/* log target handed to the module in place of the element, named like it */
struct DxsBrokerLog {
    GstObject parent;
};
struct DxsBrokerLogClass {
    GstObjectClass parent_class;
};
G_DEFINE_TYPE(DxsBrokerLog, dxs_broker_log, GST_TYPE_OBJECT)
static void dxs_broker_log_class_init(DxsBrokerLogClass *) {}
static void dxs_broker_log_init(DxsBrokerLog *) {}

/* Runs send (and the final disconnect) on its own thread so a state change can stop waiting
 * for a stuck send. Shared with that thread: it outlives the element's stop() when the send
 * never returns; disconnect still runs only after send returned. The module logs to `log`, not
 * to the element, so the element can be freed while a send is stuck. */
struct Sender {
    std::mutex m;
    std::condition_variable cv;
    const dxs_broker_ops_t *ops = nullptr;
    dxs_broker_t *h = nullptr;
    GstObject *log = nullptr; /* ref */
    std::shared_ptr<BrokerStats> stats; /* of the run that started this sender */
    GBytes *data = nullptr;
    std::string key;
    bool has_key = false;
    bool pending = false, quit = false;
    bool abandoned = false; /* the element stopped waiting for the send in flight */
    int st = DXS_OK;
    char msg[DXS_MSG_LEN] = "";
    std::thread t;
    ~Sender()
    {
        if (log)
            gst_object_unref(log);
    }
};

static int stat_of(int st)
{
    return st == DXS_OK ? S_SENT : st == DXS_ERR_AGAIN ? S_QUEUED
                                 : st == DXS_ERR_FULL ? S_FULL : S_FAILED;
}

static void sender_run(std::shared_ptr<Sender> s)
{
    std::unique_lock<std::mutex> g(s->m);
    bool late = false; /* an abandoned send returned after stop */
    for (;;) {
        s->cv.wait(g, [&] { return s->data || s->quit; });
        if (!s->data)
            break;
        GBytes *b = s->data;
        std::string key = s->key;
        const bool has_key = s->has_key;
        g.unlock();
        gsize len = 0;
        const void *d = g_bytes_get_data(b, &len);
        char msg[DXS_MSG_LEN] = "";
        int st = s->ops->send(s->h, d, len, has_key ? key.c_str() : nullptr, msg);
        g_bytes_unref(b);
        g.lock();
        s->data = nullptr;
        s->st = st;
        g_strlcpy(s->msg, msg, sizeof(s->msg));
        s->pending = false;
        if (s->abandoned) {
            /* the result is known now: move the message from abandoned to its outcome */
            s->abandoned = false;
            late = s->quit;
            s->stats->sub(S_ABANDONED);
            s->stats->add(stat_of(st));
            GST_WARNING_OBJECT(s->log, "abandoned send returned late%s status=%d reason='%s' "
                               "abandoned=%" G_GUINT64_FORMAT, late ? " after stop" : "", st,
                               msg, s->stats->get(S_ABANDONED));
        }
        s->cv.notify_all();
    }
    g.unlock();
    /* what is still queued now is given up and counted in lost (delivery-failed) */
    if (s->ops->shutdown)
        s->ops->shutdown(s->h, SHUTDOWN_MS);
    if (s->ops->lost)
        s->stats->set(S_LOST, s->ops->lost(s->h));
    s->ops->disconnect(s->h);
    if (late)
        GST_WARNING_OBJECT(s->log, "stuck send returned, disconnected delivery-failed=%"
                           G_GUINT64_FORMAT, s->stats->get(S_LOST));
}

struct Impl {
    const dxs_broker_ops_t *ops = nullptr;
    std::string name; /* loaded module */
    dxs_broker_t *h = nullptr;
    guint64 failures = 0; /* current run of failed sends */
    std::shared_ptr<BrokerStats> stats = std::make_shared<BrokerStats>(stat_names);
    bool drop_warned = false;    /* in the current failure run */
    gint64 drop_warned_at = 0;   /* monotonic us of the last drop WARNING, 0: never */
    /* a state change interrupts the EOS flush and the wait for send */
    std::atomic<bool> abort{ false };
    std::shared_ptr<Sender> sender;
};

static void read_lost(Impl *p)
{
    if (p->h && p->ops->lost)
        p->stats->set(S_LOST, p->ops->lost(p->h));
}

static void wake(Impl *p)
{
    if (auto s = p->sender) {
        std::lock_guard<std::mutex> g(s->m);
        s->cv.notify_all();
    }
}

/* false: a state change interrupted the wait while a send is still in flight */
static bool wait_idle(Impl *p, std::unique_lock<std::mutex> &g)
{
    Sender *s = p->sender.get();
    s->cv.wait(g, [&] { return !s->pending || p->abort; });
    return !s->pending;
}

} // namespace

struct _GstDxMsgBroker {
    GstBaseSink parent;
    gchar *broker_name, *conn_info, *config, *topic;
    Impl *impl;
};

G_DEFINE_TYPE(GstDxMsgBroker, gst_dxmsgbroker, GST_TYPE_BASE_SINK)

#define CAPS_STR "video/x-raw(ANY); " DXS_VIDEORAW_CAPS_STR
static GstStaticPadTemplate sink_template =
    GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(CAPS_STR));

static const char *install_hint(const std::string &name)
{
    if (name == "mqtt")
        return "the DX-Stream package ships dxs-mqtt.so; check that it is installed and that "
               "libmosquitto is (apt install libmosquitto1)";
    if (name == "kafka")
        return "the DX-Stream package ships dxs-kafka.so; check that it is installed and that "
               "librdkafka is (apt install librdkafka1)";
    if (name == "redis")
        return "the DX-Stream package ships dxs-redis-hiredis1.so and dxs-redis.so; check that "
               "they are installed and that hiredis is (apt install libhiredis0.14 or "
               "libhiredis1.1.0)";
    return "supported brokers: mqtt, kafka, redis";
}

static bool broker_load(GstDxMsgBroker *self)
{
    GST_OBJECT_LOCK(self);
    std::string name = self->broker_name ? self->broker_name : "";
    GST_OBJECT_UNLOCK(self);
    if (name.empty()) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS, ("Property 'broker-name' is not set"),
                          ("broker-name refused value='' supported=mqtt,kafka,redis"));
        return false;
    }
    GError *err = nullptr;
    /* the deb has redis for hiredis 1.x and 0.14; whichever loads (1.x missing is normal) */
    std::string mod = name;
    const dxs_module_info_t *info = nullptr;
    if (name == "redis" && (info = dxs_module_load(nullptr, "redis-hiredis1", nullptr)))
        mod = "redis-hiredis1";
    else
        info = dxs_module_load(nullptr, name.c_str(), &err);
    if (!info) {
        const bool known = name == "mqtt" || name == "kafka" || name == "redis";
        if (!known && g_error_matches(err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND))
            DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, GST_RESOURCE_ERROR,
                             GST_RESOURCE_ERROR_SETTINGS,
                             g_strdup_printf("Unknown broker-name '%s'; expected mqtt, kafka "
                                             "or redis", name.c_str()),
                             g_strdup_printf("broker-name refused value=%s reason='%s'",
                                             name.c_str(), err->message));
        else
            DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, err->domain, err->code,
                             g_strdup_printf("Broker '%s' is not available; %s", name.c_str(),
                                             install_hint(name)),
                             g_strdup_printf("broker module load failed broker-name=%s "
                                             "reason='%s'", name.c_str(), err->message));
        g_error_free(err);
        return false;
    }
    if (info->ops_kind != DXS_OPS_BROKER || !info->ops) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS,
                          ("Module '%s' is not a message broker", name.c_str()),
                          ("broker-name refused value=%s ops_kind=%u supported=mqtt,kafka,redis",
                           name.c_str(), info->ops_kind));
        return false;
    }
    self->impl->ops = static_cast<const dxs_broker_ops_t *>(info->ops);
    self->impl->name = name;
    GST_INFO_OBJECT(self, "broker module loaded name=%s module=dxs-%s", name.c_str(), mod.c_str());
    return true;
}

static bool config_readable(GstDxMsgBroker *self, const std::string &path)
{
    if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) {
        GST_ELEMENT_ERROR(self, RESOURCE, NOT_FOUND, ("Broker config file not found"),
                          ("config missing path=%s", path.c_str()));
        return false;
    }
    const char *why = nullptr;
    if (g_file_test(path.c_str(), G_FILE_TEST_IS_DIR))
        why = "is a directory";
    else if (g_access(path.c_str(), R_OK) != 0)
        why = g_strerror(errno);
    if (why) {
        GST_ELEMENT_ERROR(self, RESOURCE, OPEN_READ, ("Cannot read the broker config file"),
                          ("config unreadable path=%s reason=%s", path.c_str(), why));
        return false;
    }
    return true;
}

/* module status -> GStreamer error: bad settings, missing resource, library, else connection */
static void post_connect_error(GstDxMsgBroker *self, int st, const char *msg,
                               const std::string &conn, const std::string &topic,
                               const std::string &config)
{
    GQuark dom = GST_RESOURCE_ERROR;
    gint code = GST_RESOURCE_ERROR_OPEN_WRITE;
    const char *what = "Cannot connect to the broker";
    switch (st) {
    case DXS_ERR_INVALID:
        code = GST_RESOURCE_ERROR_SETTINGS;
        what = "Broker refused the settings";
        break;
    case DXS_ERR_NOT_FOUND:
        code = GST_RESOURCE_ERROR_NOT_FOUND;
        what = "Broker resource not found";
        break;
    case DXS_ERR_NO_MEMORY:
        code = GST_RESOURCE_ERROR_NO_SPACE_LEFT;
        what = "Out of memory while connecting to the broker";
        break;
    case DXS_ERR_FAILED:
        dom = GST_LIBRARY_ERROR;
        code = GST_LIBRARY_ERROR_INIT;
        what = "Broker library failed to start";
        break;
    default:
        break;
    }
    DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, dom, code,
                     g_strdup_printf("%s: %s", what, *msg ? msg : "no reason given"),
                     g_strdup_printf("connect failed broker=%s conn=%s topic=%s config='%s' "
                                     "status=%d", self->impl->name.c_str(), conn.c_str(),
                                     topic.c_str(), config.c_str(), st));
}

static GstStateChangeReturn broker_change_state(GstElement *e, GstStateChange t) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(e);
    if (t == GST_STATE_CHANGE_NULL_TO_READY && !broker_load(self))
        return GST_STATE_CHANGE_FAILURE;
    /* the EOS flush runs under the preroll lock, which PLAYING->PAUSED waits for;
     * PAUSED->READY interrupts it through unlock() */
    if (t == GST_STATE_CHANGE_PLAYING_TO_PAUSED) {
        self->impl->abort = true;
        wake(self->impl);
    } else if (t == GST_STATE_CHANGE_PAUSED_TO_PLAYING) {
        self->impl->abort = false;
    }
    GstStateChangeReturn ret = GST_ELEMENT_CLASS(gst_dxmsgbroker_parent_class)->change_state(e, t);
    if (t == GST_STATE_CHANGE_READY_TO_NULL)
        self->impl->ops = nullptr; /* modules stay loaded (cached) */
    return ret;
}

static gboolean broker_start(GstBaseSink *bs) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(bs);
    Impl *p = self->impl;
    GST_OBJECT_LOCK(self);
    std::string conn = self->conn_info ? self->conn_info : "";
    std::string config = self->config ? self->config : "";
    std::string topic = self->topic ? self->topic : "";
    GST_OBJECT_UNLOCK(self);
    if (conn.empty()) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS, ("Property 'conn-info' is not set; expected host:port"),
                          ("conn-info missing expected=host:port"));
        return FALSE;
    }
    if (topic.empty()) {
        GST_ELEMENT_ERROR(self, RESOURCE, SETTINGS, ("Property 'topic' is not set"),
                          ("topic missing"));
        return FALSE;
    }
    if (!p->ops) {
        GST_ELEMENT_ERROR(self, LIBRARY, INIT, ("Broker module is not loaded"),
                          ("start without a broker module"));
        return FALSE;
    }
    if (!config.empty() && !config_readable(self, config))
        return FALSE;
    GST_DEBUG_OBJECT(self, "connect broker=%s conn=%s topic=%s config='%s'", p->name.c_str(),
                     conn.c_str(), topic.c_str(), config.c_str());
    char msg[DXS_MSG_LEN] = "";
    gint64 t0 = g_get_monotonic_time();
    gchar *name = gst_object_get_name(GST_OBJECT(self));
    GstObject *log = GST_OBJECT(
        gst_object_ref_sink(g_object_new(dxs_broker_log_get_type(), "name", name, nullptr)));
    g_free(name);
    int st = p->ops->connect(conn.c_str(), config.empty() ? nullptr : config.c_str(),
                             topic.c_str(), log, &p->h, msg);
    p->failures = 0;
    {
        /* a new object, so a send left stuck by the previous run counts into that run */
        auto stats = std::make_shared<BrokerStats>(stat_names);
        GST_OBJECT_LOCK(self);
        p->stats = stats;
        GST_OBJECT_UNLOCK(self);
    }
    p->drop_warned = false;
    p->drop_warned_at = 0;
    if ((st == DXS_OK || st == DXS_ERR_AGAIN) && p->h) {
        try {
            auto s = std::make_shared<Sender>();
            s->ops = p->ops;
            s->h = p->h;
            s->log = GST_OBJECT(gst_object_ref(log));
            s->stats = p->stats;
            s->t = std::thread(sender_run, s);
            p->sender = s;
            gst_object_unref(log);
        } catch (...) {
            gst_object_unref(log);
            p->ops->disconnect(p->h);
            p->h = nullptr;
            GST_ELEMENT_ERROR(self, RESOURCE, NO_SPACE_LEFT, ("Cannot start the broker sender thread"),
                              ("sender thread start failed broker=%s", p->name.c_str()));
            return FALSE;
        }
    } else {
        gst_object_unref(log);
    }
    if (st == DXS_ERR_AGAIN && p->h) {
        /* the module keeps connecting; this warning opens the first failure run */
        p->failures = 1;
        GST_ELEMENT_WARNING(self, RESOURCE, OPEN_WRITE,
                            ("Cannot connect to the broker at %s, retrying: %s", conn.c_str(),
                             *msg ? msg : "no reason given"),
                            ("connect pending broker=%s conn=%s topic=%s config='%s' status=%d",
                             p->name.c_str(), conn.c_str(), topic.c_str(), config.c_str(), st));
        return TRUE;
    }
    if (st != DXS_OK) {
        p->h = nullptr;
        post_connect_error(self, st, msg, conn, topic, config);
        return FALSE;
    }
    GST_INFO_OBJECT(self, "connected broker=%s conn=%s topic=%s took=%" G_GINT64_FORMAT "ms",
                    p->name.c_str(), conn.c_str(), topic.c_str(),
                    (g_get_monotonic_time() - t0) / 1000);
    return TRUE;
}

static gboolean broker_stop(GstBaseSink *bs) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(bs);
    Impl *p = self->impl;
    if (auto s = p->sender) {
        std::unique_lock<std::mutex> g(s->m);
        const bool stuck = !s->cv.wait_for(g, std::chrono::milliseconds(SHUTDOWN_MS),
                                           [&] { return !s->pending; });
        read_lost(p);
        GST_DEBUG_OBJECT(self, "disconnect sent=%" G_GUINT64_FORMAT " kept=%" G_GUINT64_FORMAT
                         " dropped=%" G_GUINT64_FORMAT, p->stats->get(S_SENT),
                         p->stats->get(S_QUEUED), p->stats->get(S_FULL) + p->stats->get(S_FAILED));
        s->quit = true;
        s->cv.notify_all();
        g.unlock();
        if (stuck) {
            /* the sender reports the result and disconnects once send returns; only it, the
             * module handle, the message and the log object stay until then */
            GST_WARNING_OBJECT(self, "send still stuck at stop, leaving it: abandoned=%"
                               G_GUINT64_FORMAT " (in flight, result unknown) skipped=%"
                               G_GUINT64_FORMAT " (not sent) waited=%dms",
                               p->stats->get(S_ABANDONED), p->stats->get(S_STUCK), SHUTDOWN_MS);
            p->stats->log(GST_CAT_DEFAULT, G_OBJECT(self), "dxmsgbroker-stats");
            s->t.detach();
        } else {
            /* after the join: delivery-failed includes what the module gave up at stop */
            s->t.join();
            p->stats->log(GST_CAT_DEFAULT, G_OBJECT(self), "dxmsgbroker-stats");
        }
        p->sender.reset();
    }
    p->h = nullptr;
    return TRUE;
}

/* Messages are best effort: a failed send drops the message (AGAIN: the module keeps it for
 * later) and warns once per run of failures, so a broker outage never stops the video pipeline. */
static GstFlowReturn broker_render(GstBaseSink *bs, GstBuffer *buf) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(bs);
    Impl *p = self->impl;
    if (!gst_pad_has_current_caps(GST_BASE_SINK_PAD(bs))) {
        GST_DEBUG_OBJECT(self, "buffer refused: caps not negotiated pts=%" GST_TIME_FORMAT,
                         GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_NOT_NEGOTIATED;
    }
    DxsMsgMeta *m = dxs_buffer_get_msg_meta(buf);
    if (!m || !m->data) {
        p->stats->add(S_NO_MSG);
        GST_LOG_OBJECT(self, "buffer skipped: no message pts=%" GST_TIME_FORMAT,
                       GST_TIME_ARGS(GST_BUFFER_PTS(buf)));
        return GST_FLOW_OK;
    }
    p->stats->add(S_IN);
    gsize len = g_bytes_get_size(m->data);
    char msg[DXS_MSG_LEN] = "";
    gint64 t0 = g_get_monotonic_time();
    Sender *s = p->sender.get();
    std::unique_lock<std::mutex> g(s->m);
    if (!wait_idle(p, g)) {
        const guint64 skipped = p->stats->add(S_STUCK) + 1;
        GST_WARNING_OBJECT(self, "send stuck, message dropped by a state change pts=%"
                           GST_TIME_FORMAT " skipped=%" G_GUINT64_FORMAT,
                           GST_TIME_ARGS(GST_BUFFER_PTS(buf)), skipped);
        return GST_FLOW_OK;
    }
    try {
        s->key = m->key ? m->key : "";
    } catch (...) {
        p->stats->add(S_FAILED);
        GST_WARNING_OBJECT(self, "out of memory, message dropped");
        return GST_FLOW_OK;
    }
    s->has_key = m->key != nullptr;
    s->data = g_bytes_ref(m->data);
    s->pending = true;
    s->cv.notify_all();
    if (!wait_idle(p, g)) {
        s->abandoned = true;
        const guint64 abandoned = p->stats->add(S_ABANDONED) + 1;
        GST_WARNING_OBJECT(self, "send stuck for %" G_GINT64_FORMAT "ms, a state change stops "
                           "waiting; the message in flight is abandoned abandoned=%"
                           G_GUINT64_FORMAT, (g_get_monotonic_time() - t0) / 1000, abandoned);
        return GST_FLOW_OK;
    }
    int st = s->st;
    g_strlcpy(msg, s->msg, sizeof(msg));
    g.unlock();
    read_lost(p);
    GST_TRACE_OBJECT(self, "send call bytes=%" G_GSIZE_FORMAT " status=%d took=%" G_GINT64_FORMAT
                     "us", len, st, g_get_monotonic_time() - t0);
    if (st == DXS_OK) {
        if (p->failures)
            GST_INFO_OBJECT(self, "send recovered failures=%" G_GUINT64_FORMAT, p->failures);
        p->failures = 0;
        p->drop_warned = false;
        p->stats->add(S_SENT);
        GST_LOG_OBJECT(self, "message sent pts=%" GST_TIME_FORMAT " bytes=%" G_GSIZE_FORMAT,
                       GST_TIME_ARGS(GST_BUFFER_PTS(buf)), len);
        return GST_FLOW_OK;
    }
    const bool kept = st == DXS_ERR_AGAIN;
    p->stats->add(kept ? S_QUEUED : st == DXS_ERR_FULL ? S_FULL : S_FAILED);
    /* a run that begins with "kept" warns "cannot reach" once; a drop warns once per run and
     * never within DROP_WARN_GAP_US of the element's last drop warning (repeated outages) */
    const gint64 now = g_get_monotonic_time();
    const bool first = p->failures++ == 0;
    if (kept && first) {
        GST_ELEMENT_WARNING(self, RESOURCE, WRITE,
                            ("Cannot reach the broker, retrying: %s", *msg ? msg : "no reason given"),
                            ("send pending broker=%s status=%d", p->name.c_str(), st));
    } else if (!kept && !p->drop_warned &&
               (!p->drop_warned_at || now - p->drop_warned_at >= DROP_WARN_GAP_US)) {
        p->drop_warned = true;
        p->drop_warned_at = now;
        GST_ELEMENT_WARNING(self, RESOURCE, WRITE,
                            ("Cannot send to the broker, dropping messages until it accepts "
                             "them: %s", *msg ? msg : "no reason given"),
                            ("send failed broker=%s status=%d dropped=%" G_GUINT64_FORMAT,
                             p->name.c_str(), st,
                             p->stats->get(S_FULL) + p->stats->get(S_FAILED)));
    } else {
        GST_LOG_OBJECT(self, "message %s: send failed again failures=%" G_GUINT64_FORMAT
                       " reason=%s", kept ? "kept" : "dropped", p->failures,
                       *msg ? msg : "unknown");
    }
    return GST_FLOW_OK;
}

static gboolean broker_event(GstBaseSink *bs, GstEvent *ev) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(bs);
    Impl *p = self->impl;
    if (GST_EVENT_TYPE(ev) == GST_EVENT_EOS && p->ops && p->ops->flush && p->h) {
        std::unique_lock<std::mutex> g(p->sender->m);
        if (!wait_idle(p, g)) {
            GST_INFO_OBJECT(self, "eos flush skipped: a send is stuck and a state change came");
            return GST_BASE_SINK_CLASS(gst_dxmsgbroker_parent_class)->event(bs, ev);
        }
        g.unlock();
        char msg[DXS_MSG_LEN] = "";
        /* in a failure run the loss was already reported: no wait, no second warning */
        const bool failing = p->failures > 0;
        const int timeout = failing ? 0 : EOS_FLUSH_MS;
        GST_DEBUG_OBJECT(self, "eos flush timeout=%dms", timeout);
        gint64 t0 = g_get_monotonic_time();
        /* in slices so a state change (unlock) does not wait for the whole timeout */
        int st, waited = 0;
        do {
            const int slice = MIN(FLUSH_SLICE_MS, timeout - waited);
            st = p->ops->flush(p->h, slice, msg);
            waited += slice;
        } while (st == DXS_ERR_TIMEOUT && waited < timeout && !p->abort);
        read_lost(p);
        if (st != DXS_OK && p->abort)
            GST_INFO_OBJECT(self, "eos flush interrupted by a state change after %dms status=%d "
                            "reason='%s'", waited, st, msg);
        else if (st != DXS_OK && failing)
            GST_INFO_OBJECT(self, "eos flush failed while the broker is failing status=%d "
                            "reason='%s'", st, msg);
        else if (st != DXS_OK)
            GST_ELEMENT_WARNING(self, RESOURCE, WRITE,
                                ("Queued messages were not all delivered at end of stream: %s",
                                 *msg ? msg : "no reason given"),
                                ("eos flush failed broker=%s status=%d timeout=%dms",
                                 p->name.c_str(), st, timeout));
        else
            GST_DEBUG_OBJECT(self, "eos flush done took=%" G_GINT64_FORMAT "ms",
                             (g_get_monotonic_time() - t0) / 1000);
    }
    return GST_BASE_SINK_CLASS(gst_dxmsgbroker_parent_class)->event(bs, ev);
}

static gboolean broker_unlock(GstBaseSink *bs) noexcept
{
    GST_DXMSGBROKER(bs)->impl->abort = true;
    wake(GST_DXMSGBROKER(bs)->impl);
    return TRUE;
}

static gboolean broker_unlock_stop(GstBaseSink *bs) noexcept
{
    GST_DXMSGBROKER(bs)->impl->abort = false;
    return TRUE;
}

static gchar **str_prop(GstDxMsgBroker *self, guint id)
{
    switch (id) {
    case PROP_BROKER_NAME: return &self->broker_name;
    case PROP_CONN_INFO: return &self->conn_info;
    case PROP_CONFIG: return &self->config;
    case PROP_TOPIC: return &self->topic;
    default: return nullptr;
    }
}

static void broker_set_property(GObject *obj, guint id, const GValue *v, GParamSpec *ps) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(obj);
    gchar **s = str_prop(self, id);
    if (!s) {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GST_OBJECT_LOCK(self);
    g_free(*s);
    *s = g_value_dup_string(v);
    GST_OBJECT_UNLOCK(self);
    const char *val = g_value_get_string(v);
    GST_DEBUG_OBJECT(self, "property set %s='%s'", ps->name, val ? val : "");
}

static void broker_get_property(GObject *obj, guint id, GValue *v, GParamSpec *ps) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(obj);
    if (id == PROP_STATS) {
        GST_OBJECT_LOCK(self);
        auto stats = self->impl->stats;
        GST_OBJECT_UNLOCK(self);
        g_value_take_boxed(v, stats->snapshot("dxmsgbroker-stats"));
        return;
    }
    gchar **s = str_prop(self, id);
    if (!s) {
        G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, ps);
        return;
    }
    GST_OBJECT_LOCK(self);
    g_value_set_string(v, *s);
    GST_OBJECT_UNLOCK(self);
}

static void broker_finalize(GObject *obj) noexcept
{
    GstDxMsgBroker *self = GST_DXMSGBROKER(obj);
    for (guint id = PROP_BROKER_NAME; id <= PROP_TOPIC; id++)
        g_free(*str_prop(self, id));
    delete self->impl;
    G_OBJECT_CLASS(gst_dxmsgbroker_parent_class)->finalize(obj);
}

static void gst_dxmsgbroker_init(GstDxMsgBroker *self)
{
    self->broker_name = g_strdup("mqtt");
    self->impl = new Impl();
    gst_base_sink_set_sync(GST_BASE_SINK(self), FALSE);
    gst_base_sink_set_async_enabled(GST_BASE_SINK(self), FALSE);
}

/* start() connects on NULL->READY, so settings apply only in NULL */
#define PFLAGS static_cast<GParamFlags>(G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS)

static void gst_dxmsgbroker_class_init(GstDxMsgBrokerClass *klass)
{
    GObjectClass *oc = G_OBJECT_CLASS(klass);
    GstElementClass *ec = GST_ELEMENT_CLASS(klass);
    GstBaseSinkClass *bc = GST_BASE_SINK_CLASS(klass);
    GST_DEBUG_CATEGORY_INIT(dxmsgbroker_debug, "dxmsgbroker", 0, "DX-Stream message broker");
    oc->set_property = broker_set_property;
    oc->get_property = broker_get_property;
    oc->finalize = broker_finalize;
    ec->change_state = broker_change_state;
    bc->start = broker_start;
    bc->stop = broker_stop;
    bc->render = broker_render;
    bc->event = broker_event;
    bc->unlock = broker_unlock;
    bc->unlock_stop = broker_unlock_stop;

    g_object_class_install_property(oc, PROP_BROKER_NAME,
        g_param_spec_string("broker-name", "Broker name",
                            "Message broker module (dxs-<name>.so): mqtt, kafka or redis", "mqtt",
                            PFLAGS));
    g_object_class_install_property(oc, PROP_CONN_INFO,
        g_param_spec_string("conn-info", "Connection info", "Broker address host:port. Required",
                            nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_CONFIG,
        g_param_spec_string("config", "Config", "Broker configuration file (optional)", nullptr,
                            PFLAGS));
    g_object_class_install_property(oc, PROP_TOPIC,
        g_param_spec_string("topic", "Topic", "Topic to publish to (Redis: stream key). Required", nullptr, PFLAGS));
    g_object_class_install_property(oc, PROP_STATS, dxs::stats_param_spec());

    gst_element_class_add_static_pad_template(ec, &sink_template);
    gst_element_class_set_static_metadata(ec, "DXMsgBroker", "Sink/Network",
                                          "Publishes dxmsgconv messages to a message broker",
                                          "DEEPX");
}
