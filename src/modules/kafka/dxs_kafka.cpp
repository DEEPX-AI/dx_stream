#include <gmodule.h>
#include <gst/gst.h>
#include <librdkafka/rdkafka.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include "dxs_broker_ops.h"
#include "dxs_kafka_err.h"
#include "dxs_kv_config.h"
#include "dxs_module.h"

GST_DEBUG_CATEGORY_STATIC(dxs_kafka_debug);
#define GST_CAT_DEFAULT dxs_kafka_debug

struct dxs_broker {
    rd_kafka_t *rk = nullptr;
    GstObject *log = nullptr;
    std::atomic<bool> up{ false }; /* connect returned */
    std::string topic;
    std::atomic<int> errors{ 0 };
    /* an outage lasts until a message queued after it is delivered, so one outage is one
     * failed-send run for the element however often librdkafka reports it */
    std::atomic<bool> down{ false };
    std::atomic<bool> down_transient{ false }; /* the broker may take later messages */
    std::atomic<uintptr_t> queued{ 0 };  /* id of the last message queued (its opaque) */
    std::atomic<uintptr_t> down_at{ 0 }; /* `queued` when the outage was last reported */
    std::atomic<unsigned> failed{ 0 };   /* delivery reports with an error */
    std::atomic<uint64_t> lost{ 0 };     /* failed reports of messages send did not drop */
    /* at the last send: flush (called in slices) reports only failures send did not */
    unsigned failed_at_send = 0;
    bool told_at_send = false;
    bool full = false;                   /* queue cap hit; warned once until a message fits */
    std::mutex lock;
    std::string last_error;
    std::string refused; /* first non-transient error before connect returned */
    std::unordered_set<uintptr_t> dropped; /* ids send reported lost, until their report */
};

static void mark_down(dxs_broker *h, const std::string &why, bool transient)
{
    std::lock_guard<std::mutex> g(h->lock);
    h->down_at = h->queued.load();
    h->down_transient = transient;
    h->down = true;
    h->last_error = why;
}

static void dr_msg_cb(rd_kafka_t *, const rd_kafka_message_t *m, void *opaque)
{
    auto *h = static_cast<dxs_broker *>(opaque);
    bool was_dropped;
    {
        std::lock_guard<std::mutex> g(h->lock);
        was_dropped = h->dropped.erase(reinterpret_cast<uintptr_t>(m->_private)) > 0;
    }
    if (!m->err) {
        GST_TRACE_OBJECT(h->log, "delivered bytes=%zu offset=%" G_GINT64_FORMAT, m->len,
                         static_cast<gint64>(m->offset));
        if (h->down && reinterpret_cast<uintptr_t>(m->_private) > h->down_at) {
            GST_DEBUG_OBJECT(h->log, "delivering again");
            h->down = false;
        }
    } else {
        GST_DEBUG_OBJECT(h->log, "delivery failed: %s bytes=%zu", rd_kafka_err2str(m->err),
                         m->len);
        h->failed++;
        if (!was_dropped)
            h->lost++;
        mark_down(h, std::string("delivery failed: ") + rd_kafka_err2str(m->err),
                  dxs_kafka_err_transient(m->err));
    }
}

static void error_cb(rd_kafka_t *, int err, const char *reason, void *opaque)
{
    auto *h = static_cast<dxs_broker *>(opaque);
    const char *name = rd_kafka_err2name(static_cast<rd_kafka_resp_err_t>(err));
    if (h->up)
        GST_WARNING_OBJECT(h->log, "broker error: %s: %s", name, reason ? reason : "");
    else
        GST_DEBUG_OBJECT(h->log, "broker error while connecting: %s: %s", name,
                         reason ? reason : "");
    h->errors++;
    std::string why = std::string(name) + ": " + (reason ? reason : "");
    /* librdkafka may report the broker's TLS alert as _TRANSPORT (a race in its handshake read) */
    const bool transient =
        dxs_kafka_err_transient(err) && why.find("SSL alert number") == std::string::npos;
    if (!h->up && !transient) {
        std::lock_guard<std::mutex> g(h->lock);
        if (h->refused.empty())
            h->refused = why;
    }
    mark_down(h, why, transient);
}

static void kafka_disconnect(dxs_broker_t *h) noexcept
{
    if (!h)
        return;
    GST_DEBUG_OBJECT(h->log, "disconnect queued=%d", h->rk ? rd_kafka_outq_len(h->rk) : 0);
    if (h->rk) {
        /* EOS already flushed; this is shutdown without EOS */
        rd_kafka_flush(h->rk, 1000);
        rd_kafka_destroy(h->rk);
    }
    delete h;
}

/* stop: what librdkafka still holds after timeout_ms is purged; its failed delivery reports
 * (served by the second flush) count it in lost */
static void kafka_shutdown(dxs_broker_t *h, int timeout_ms) noexcept
{
    if (!h->rk || rd_kafka_flush(h->rk, timeout_ms) == RD_KAFKA_RESP_ERR_NO_ERROR)
        return;
    GST_DEBUG_OBJECT(h->log, "shutdown purges queued=%d", rd_kafka_outq_len(h->rk));
    rd_kafka_purge(h->rk, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT);
    rd_kafka_flush(h->rk, 500);
}

static int fail(dxs_broker_t *h, int st, char *msg, const std::string &what)
{
    std::snprintf(msg, DXS_MSG_LEN, "kafka: %s", what.c_str());
    kafka_disconnect(h);
    return st;
}

/* where allow_plaintext_auth lives: "" is the top of the file, before any [section],
 * so the line reads the same as in broker_mqtt.cfg and [kafka] stays librdkafka-only */
static const char OWN_SECTION[] = "";

static bool parse_bool(const std::string &v, bool &out)
{
    if (v == "1" || v == "true" || v == "yes")
        out = true;
    else if (v == "0" || v == "false" || v == "no")
        out = false;
    else
        return false;
    return true;
}

static bool valid_conn_info(const char *ci)
{
    const char *colon = ci ? std::strrchr(ci, ':') : nullptr;
    if (!colon || colon == ci)
        return false;
    char *end = nullptr;
    long p = std::strtol(colon + 1, &end, 10);
    return end != colon + 1 && !*end && p > 0 && p <= 65535;
}

#ifdef _WIN32
/* non-blocking TCP connect to host:port, to tell a silent broker from a slow refusal */
static SOCKET tcp_probe_start(const char *conn_info)
{
    std::string host(conn_info);
    const size_t colon = host.rfind(':');
    const std::string port = host.substr(colon + 1);
    host.resize(colon);
    if (host.size() > 1 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    addrinfo hints{}, *ai = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &ai) != 0)
        return INVALID_SOCKET;
    SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    u_long nb = 1;
    if (s != INVALID_SOCKET &&
        (ioctlsocket(s, FIONBIO, &nb) != 0 ||
         (connect(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) != 0 &&
          WSAGetLastError() != WSAEWOULDBLOCK))) {
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(ai);
    return s;
}

/* 1 connected, 0 still connecting, -1 failed */
static int tcp_probe(SOCKET s)
{
    if (s == INVALID_SOCKET)
        return 0;
    fd_set w, e;
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    timeval tv{ 0, 0 };
    const int n = select(0, nullptr, &w, &e, &tv);
    if (n < 0 || FD_ISSET(s, &e))
        return -1;
    return n > 0 ? 1 : 0;
}
#endif

static int kafka_connect(const char *conn_info, const char *config_path, const char *topic,
                         GstObject *log, dxs_broker_t **out, char msg[DXS_MSG_LEN]) noexcept
{
    try {
        if (!valid_conn_info(conn_info))
            return fail(nullptr, DXS_ERR_INVALID, msg,
                        std::string("invalid conn-info '") + (conn_info ? conn_info : "") +
                            "', expected host:port");
        rd_kafka_conf_t *conf = rd_kafka_conf_new();
        char errstr[512];
        std::string err;
        /* FR-053 outage defaults: keep at most 50 MB queued with no time limit (like MQTT),
         * retry the broker every <= 2 s; the config file may override all three */
        rd_kafka_conf_set(conf, "queue.buffering.max.kbytes", "51200", nullptr, 0);
        rd_kafka_conf_set(conf, "message.timeout.ms", "0", nullptr, 0);
        rd_kafka_conf_set(conf, "reconnect.backoff.max.ms", "2000", nullptr, 0);
        bool allow_plain = false, sasl = false;
        std::string proto = "plaintext", mech = "GSSAPI"; /* librdkafka defaults */
        if (config_path && *config_path) {
            dxs::kv_config_read(config_path, [&](const std::string &section,
                                                 const std::string &k, const std::string &v,
                                                 std::string &why) {
                if (section == OWN_SECTION && k == "allow_plaintext_auth") {
                    if (!parse_bool(v, allow_plain))
                        why = "bad allow_plaintext_auth '" + v + "' (expected true/false)";
                } else if (k == "allow_plaintext_auth") {
                    why = "allow_plaintext_auth goes at the top of the file, before [kafka]";
                } else if (section != "kafka") {
                    why = "key '" + k + "' outside [kafka]";
                } else if (rd_kafka_conf_set(conf, k.c_str(), v.c_str(), errstr, sizeof errstr) !=
                           RD_KAFKA_CONF_OK) {
                    why = "config " + k + ": " + errstr;
                } else if (k == "security.protocol") {
                    proto = v;
                    for (auto &ch : proto)
                        ch = g_ascii_tolower(ch);
                } else if (k.compare(0, 5, "sasl.") == 0) {
                    sasl = true;
                    if (k == "sasl.mechanism" || k == "sasl.mechanisms") {
                        mech = v;
                        for (auto &ch : mech)
                            ch = g_ascii_toupper(ch);
                    }
                }
                return why.empty();
            }, err);
        }
        /* SCRAM and GSSAPI never send the secret itself; PLAIN and OAUTHBEARER do */
        if (err.empty() && proto == "sasl_plaintext" && !allow_plain &&
            (mech == "PLAIN" || mech == "OAUTHBEARER"))
            /* the path goes last: msg is cut at DXS_MSG_LEN, the hint must survive */
            err = "sasl.mechanism " + mech +
                  " with security.protocol = sasl_plaintext sends the secret in plain text; set "
                  "allow_plaintext_auth = true (before [kafka]) or use sasl_ssl (" +
                  std::string(config_path) + ")";
        if (err.empty() && sasl && proto == "plaintext")
            GST_WARNING_OBJECT(log, "sasl keys ignored: security.protocol=plaintext does not "
                               "use SASL, set security.protocol=sasl_ssl to log in config=%s",
                               config_path);
        if (err.empty() && rd_kafka_conf_set(conf, "bootstrap.servers", conn_info, errstr,
                                             sizeof errstr) != RD_KAFKA_CONF_OK)
            err = std::string("bootstrap.servers: ") + errstr;
        if (!err.empty()) {
            rd_kafka_conf_destroy(conf);
            return fail(nullptr, DXS_ERR_INVALID, msg, err);
        }
        GST_DEBUG_OBJECT(log, "connect conn=%s topic=%s config=%s", conn_info, topic ? topic : "",
                         config_path ? config_path : "");
        auto *h = new dxs_broker;
        h->log = log;
        h->topic = topic ? topic : "";
        rd_kafka_conf_set_dr_msg_cb(conf, dr_msg_cb);
        rd_kafka_conf_set_error_cb(conf, error_cb);
        rd_kafka_conf_set_opaque(conf, h);
        h->rk = rd_kafka_new(RD_KAFKA_PRODUCER, conf, errstr, sizeof errstr);
        if (!h->rk) {
            rd_kafka_conf_destroy(conf);
            return fail(h, DXS_ERR_FAILED, msg, std::string("create producer: ") + errstr);
        }
#ifdef _WIN32
        /* librdkafka (rd_kafka_new) has started Winsock. Plaintext only: a TLS or SASL refusal
         * comes after the TCP connect */
        const SOCKET probe =
            proto == "plaintext" && !sasl ? tcp_probe_start(conn_info) : INVALID_SOCKET;
#endif
        /* serves error_cb; refused connections show up within this window (v1) */
        rd_kafka_poll(h->rk, 1000);
#ifdef _WIN32
        /* a refused connect takes about 2 s to fail on Windows: wait for the error or a broker
         * answer, 5 s in all (FR-054: one state change within 10 s). Once our own plaintext TCP
         * connect is through, no refusal can come, so go on as on Linux (ISSUES L-12) */
        for (gint64 end = g_get_monotonic_time() + 4 * G_USEC_PER_SEC; !h->errors;) {
            const rd_kafka_metadata_t *md = nullptr;
            if (rd_kafka_metadata(h->rk, 0, nullptr, &md, 100) == RD_KAFKA_RESP_ERR_NO_ERROR) {
                rd_kafka_metadata_destroy(md);
                break;
            }
            if (tcp_probe(probe) > 0) {
                GST_DEBUG_OBJECT(log, "tcp connect to %s done, not waiting for an answer",
                                 conn_info);
                break;
            }
            rd_kafka_poll(h->rk, 100);
            if (g_get_monotonic_time() >= end) {
                GST_WARNING_OBJECT(log, "no answer from %s within 5 s, assuming connected",
                                   conn_info);
                break;
            }
        }
        if (probe != INVALID_SOCKET)
            closesocket(probe);
#endif
        h->up = true;
        std::string refused;
        {
            std::lock_guard<std::mutex> g(h->lock);
            refused = h->refused;
        }
        if (!refused.empty())
            return fail(h, DXS_ERR_INVALID, msg,
                        std::string("connect to ") + conn_info + ": " + refused);
        *out = h;
        if (h->errors > 0) {
            /* librdkafka keeps reconnecting; `down` holds until a later message is delivered */
            std::string e;
            {
                std::lock_guard<std::mutex> g(h->lock);
                e = h->last_error;
            }
            std::snprintf(msg, DXS_MSG_LEN, "kafka: connect to %s: %s", conn_info, e.c_str());
            GST_DEBUG_OBJECT(log, "connect pending conn=%s reason='%s'", conn_info, msg);
            return DXS_ERR_AGAIN;
        }
        h->down = false;
        GST_DEBUG_OBJECT(log, "connected conn=%s", conn_info);
        return DXS_OK;
    } catch (...) {
        std::snprintf(msg, DXS_MSG_LEN, "kafka: out of memory");
        return DXS_ERR_NO_MEMORY;
    }
}

static std::string copy_error(dxs_broker_t *h)
{
    std::lock_guard<std::mutex> g(h->lock);
    return h->last_error;
}

static int kafka_send(dxs_broker_t *h, const void *data, size_t len, const char *key,
                      char msg[DXS_MSG_LEN]) noexcept
{
    /* reports are served here, before producev, so none of them is about this message */
    rd_kafka_poll(h->rk, 0);
    uintptr_t id = h->queued + 1;
    rd_kafka_resp_err_t err = rd_kafka_producev(
        h->rk, RD_KAFKA_V_TOPIC(h->topic.c_str()), RD_KAFKA_V_MSGFLAGS(RD_KAFKA_MSG_F_COPY),
        RD_KAFKA_V_VALUE(const_cast<void *>(data), len),
        RD_KAFKA_V_KEY(key, key ? std::strlen(key) : 0),
        RD_KAFKA_V_OPAQUE(reinterpret_cast<void *>(id)), RD_KAFKA_V_END);
    if (!err)
        h->queued = id;
    if (err == RD_KAFKA_RESP_ERR__QUEUE_FULL && !h->full)
        GST_WARNING_OBJECT(h->log, "queue full (queue.buffering.max.kbytes/messages), "
                                   "dropping new messages until it drains");
    h->full = err == RD_KAFKA_RESP_ERR__QUEUE_FULL;
    h->failed_at_send = h->failed;
    h->told_at_send = h->down;
    if (err) {
        std::snprintf(msg, DXS_MSG_LEN, "kafka: produce: %s", rd_kafka_err2str(err));
        return err == RD_KAFKA_RESP_ERR__QUEUE_FULL ? DXS_ERR_FULL : DXS_ERR_FAILED;
    }
    GST_TRACE_OBJECT(h->log, "produce bytes=%zu topic=%s queued=%d", len, h->topic.c_str(),
                     rd_kafka_outq_len(h->rk));
    /* producev only queues; the callbacks tell whether the broker takes them. While it is
     * unreachable the message stays queued and librdkafka delivers it on reconnect; after a
     * permanent refusal (authorization, unknown topic, too large) it would fail the same way. */
    if (h->down) {
        const bool kept = h->down_transient;
        try {
            std::snprintf(msg, DXS_MSG_LEN, "kafka: %s", copy_error(h).c_str());
        } catch (...) {
            std::snprintf(msg, DXS_MSG_LEN, "kafka: delivery failed");
        }
        if (!kept) {
            try {
                std::lock_guard<std::mutex> g(h->lock);
                h->dropped.insert(id);
            } catch (...) {
                /* its failed report may then count in lost too */
            }
        }
        return kept ? DXS_ERR_AGAIN : DXS_ERR_DEVICE;
    }
    return DXS_OK;
}

static int kafka_flush(dxs_broker_t *h, int timeout_ms, char msg[DXS_MSG_LEN]) noexcept
{
    /* callbacks run only in poll and flush, so these are what the last send saw */
    bool told = h->told_at_send;
    unsigned before = h->failed_at_send;
    rd_kafka_flush(h->rk, timeout_ms);
    int left = rd_kafka_outq_len(h->rk);
    unsigned lost = h->failed - before;
    GST_DEBUG_OBJECT(h->log, "flush timeout=%dms left=%d failed=%u", timeout_ms, left, lost);
    if (left > 0) {
        std::snprintf(msg, DXS_MSG_LEN, "kafka: %d messages undelivered", left);
        return DXS_ERR_TIMEOUT;
    }
    if (lost && !told) {
        try {
            std::snprintf(msg, DXS_MSG_LEN, "kafka: %u messages not delivered: %s", lost,
                          copy_error(h).c_str());
        } catch (...) {
            std::snprintf(msg, DXS_MSG_LEN, "kafka: %u messages not delivered", lost);
        }
        return DXS_ERR_DEVICE;
    }
    return DXS_OK;
}

static uint64_t kafka_lost(dxs_broker_t *h) noexcept
{
    return h->lost;
}

static const dxs_broker_ops_t ops = { kafka_connect, kafka_send, kafka_disconnect, kafka_flush,
                                      kafka_lost, kafka_shutdown };
static const dxs_module_info_t info = { DXS_MODULE_ABI, "kafka", DXS_OPS_BROKER, &ops, nullptr, nullptr };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_kafka_debug, "dxs-kafka", 0, "DX-Stream Kafka broker module");
        return true;
    }();
    (void)init;
    return &info;
}
