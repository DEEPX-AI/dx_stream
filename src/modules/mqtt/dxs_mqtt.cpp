#include <gmodule.h>
#include <gst/gst.h>
#include <mosquitto.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#ifdef _WIN32
#include <winsock2.h>
#endif
#include "dxs_broker_ops.h"
#include "dxs_kv_config.h"
#include "dxs_module.h"

GST_DEBUG_CATEGORY_STATIC(dxs_mqtt_debug);
#define GST_CAT_DEFAULT dxs_mqtt_debug

namespace {

enum { CONNECTING, CONNECTED, FAILED };
enum { RESOLVING = -1000 }; /* start_connect: the connect call has not returned yet */

struct Config {
    std::string username, password, client_id;
    bool tls_enable = false, tls_insecure = false, allow_plaintext_auth = false;
    std::string tls_cafile, tls_capath, tls_certfile, tls_keyfile;
    long timeout_ms = 5000;
    long keepalive = 60;
    long queue_kbytes = 51200; /* same key and default as Kafka (FR-053) */
};

bool parse_bool(const std::string &k, const std::string &v, bool &out, std::string &err)
{
    if (v == "1" || v == "true" || v == "yes")
        out = true;
    else if (v == "0" || v == "false" || v == "no")
        out = false;
    else
        err = "bad " + k + " '" + v + "' (expected true/false)";
    return err.empty();
}

bool parse_positive(const std::string &k, const std::string &v, long &out, std::string &err)
{
    char *end = nullptr;
    long t = std::strtol(v.c_str(), &end, 10);
    if (v.empty() || *end || t <= 0)
        err = "bad " + k + " '" + v + "'";
    else
        out = t;
    return err.empty();
}

const char *opt(const std::string &s)
{
    return s.empty() ? nullptr : s.c_str();
}

bool parse_conn_info(const char *ci, std::string &host, int &port)
{
    const char *colon = std::strrchr(ci, ':');
    if (!colon || colon == ci)
        return false;
    char *end = nullptr;
    long p = std::strtol(colon + 1, &end, 10);
    if (end == colon + 1 || *end || p <= 0 || p > 65535)
        return false;
    host.assign(ci, colon);
    port = static_cast<int>(p);
    return true;
}

bool read_config(const char *path, Config &c, std::string &err)
{
    bool ok = dxs::kv_config_read(path, [&](const std::string &, const std::string &k,
                                            const std::string &v, std::string &why) {
        if (k == "username")
            c.username = v;
        else if (k == "password")
            c.password = v;
        else if (k == "client-id")
            c.client_id = v;
        else if (k == "tls_enable")
            parse_bool(k, v, c.tls_enable, why);
        else if (k == "tls_insecure")
            parse_bool(k, v, c.tls_insecure, why);
        else if (k == "allow_plaintext_auth")
            parse_bool(k, v, c.allow_plaintext_auth, why);
        else if (k == "queue.buffering.max.kbytes")
            parse_positive(k, v, c.queue_kbytes, why);
        else if (k == "tls_cafile")
            c.tls_cafile = v;
        else if (k == "tls_capath")
            c.tls_capath = v;
        else if (k == "tls_certfile")
            c.tls_certfile = v;
        else if (k == "tls_keyfile")
            c.tls_keyfile = v;
        else if (k == "connection_timeout")
            parse_positive(k, v, c.timeout_ms, why);
        else if (k == "keepalive")
            parse_positive(k, v, c.keepalive, why);
        else
            why = "unknown key '" + k + "'";
        return why.empty();
    }, err);
    if (ok && c.username.empty() != c.password.empty())
        err = "username and password must be set together";
    else if (ok && !c.username.empty() && !c.tls_enable && !c.allow_plaintext_auth)
        err = std::string(path) + ": username/password without tls_enable would be sent in "
              "plain text; set tls_enable = true, or allow_plaintext_auth = true to allow it";
    return err.empty();
}

} // namespace

struct dxs_broker {
    /* the handle, the connect thread (start_connect) and disconnect each hold one */
    std::atomic<int> refs{ 1 };
    mosquitto *mosq = nullptr;
    GstObject *log = nullptr; /* ref */
    std::string topic, host;
    int port = 0, keepalive = 60;
    std::atomic<int> state{ CONNECTING };
    std::atomic<int> conn_rc{ 0 };
    /* the TLS handshake failed before CONNACK; mosquitto's network thread then exits */
    std::atomic<bool> tls_failed{ false };
    std::atomic<bool> lost{ false }; /* Windows: network thread left after a lost connection */
    bool looping = false; /* mosquitto's network thread runs and reconnects */
    bool tcp_pending = false; /* Windows: our socket connect is still in progress */
    bool tls = false;
    std::atomic<bool> connected_once{ false };
    /* libmosquitto retries only after a first connection, and never after a failed TLS
     * handshake: this thread does */
    std::thread retry;
    std::mutex lock;
    std::condition_variable wake;
    bool stop = false;
    /* lock: a connect call (it may block in getaddrinfo) runs on its own detached thread */
    bool resolving = false, res_done = false;
    int res_rc = 0, res_errno = 0;
    /* messages kept while not connected, sent in order once connected */
    std::mutex qlock;
    std::deque<std::string> q;
    /* sizes of the QoS 0 publishes libmosquitto has not written yet, in order (on_publish) */
    std::deque<size_t> inflight;
    size_t q_bytes = 0, inflight_bytes = 0, q_max = 0; /* q_max caps q + inflight */
    bool q_full = false; /* warned once until a message fits */
    bool gave_up = false; /* shutdown left messages: the broker does not take them */
    std::atomic<uint64_t> undelivered{ 0 }; /* taken by send, then given up: lost() */
};

static void unref(dxs_broker *h)
{
    if (--h->refs)
        return;
    if (h->mosq)
        mosquitto_destroy(h->mosq);
    if (h->log)
        gst_object_unref(h->log);
    delete h;
}

/* qlock held: publishes libmosquitto will not write any more are given up */
static size_t give_up_inflight(dxs_broker *h)
{
    const size_t n = h->inflight.size();
    h->undelivered += n;
    h->inflight.clear();
    h->inflight_bytes = 0;
    return n;
}

/* qlock held. false: still not sendable, the rest stays queued */
static bool drain(dxs_broker *h)
{
    while (!h->q.empty()) {
        const std::string &m = h->q.front();
        if (mosquitto_publish(h->mosq, nullptr, h->topic.c_str(), static_cast<int>(m.size()),
                              m.data(), 0, false) != MOSQ_ERR_SUCCESS)
            return false;
        h->inflight.push_back(m.size());
        h->inflight_bytes += m.size();
        h->q_bytes -= m.size();
        h->q.pop_front();
        if (h->q.empty())
            GST_DEBUG_OBJECT(h->log, "queue drained");
    }
    return true;
}

static void on_connect(mosquitto *, void *obj, int rc)
{
    auto *h = static_cast<dxs_broker *>(obj);
    GST_DEBUG_OBJECT(h->log, "connack received rc=%d reason='%s'", rc, mosquitto_connack_string(rc));
    h->conn_rc = rc;
    h->state = rc == 0 ? CONNECTED : FAILED;
    if (rc == 0) {
        h->connected_once = true;
        std::lock_guard<std::mutex> g(h->qlock);
        if (!h->q.empty())
            GST_DEBUG_OBJECT(h->log, "sending %zu kept messages", h->q.size());
        try {
            drain(h);
        } catch (...) {
            /* out of memory: the rest stays queued for the next send or flush */
        }
    }
}

/* libmosquitto wrote a publish (QoS 0: in order, one call each) */
static void on_publish(mosquitto *, void *obj, int)
{
    auto *h = static_cast<dxs_broker *>(obj);
    std::lock_guard<std::mutex> g(h->qlock);
    if (h->inflight.empty())
        return;
    h->inflight_bytes -= h->inflight.front();
    h->inflight.pop_front();
}

static void on_disconnect(mosquitto *m, void *obj, int rc)
{
    const int err = errno;
    auto *h = static_cast<dxs_broker *>(obj);
    int s = CONNECTED;
    /* loop_start reconnects automatically */
    if (h->state.compare_exchange_strong(s, CONNECTING)) {
        size_t gone;
        {
            /* the reconnect drops the publishes libmosquitto has not written */
            std::lock_guard<std::mutex> g(h->qlock);
            gone = give_up_inflight(h);
        }
        if (rc != 0)
            GST_WARNING_OBJECT(h->log, "connection lost: %s, reconnecting (%zu messages not "
                               "sent are lost)", mosquitto_strerror(rc), gone);
#ifdef _WIN32
        /* the network thread's own reconnect is a blocking connect that mosquitto_loop_stop
         * cannot interrupt (about 2 s if refused): let the thread end, retry_connect takes
         * over with its non-blocking connect (ISSUES L-13) */
        mosquitto_disconnect(m);
        h->lost = true;
#else
        (void)m;
#endif
        return;
    }
    if (rc == MOSQ_ERR_TLS || (rc == MOSQ_ERR_ERRNO && err == EPROTO)) {
        GST_DEBUG_OBJECT(h->log, "tls handshake failed rc=%d errno=%d", rc, err);
        h->tls_failed = true;
        h->state = FAILED;
    }
}

/* libmosquitto 2.0.11 (Ubuntu 22.04) reports a refused TLS handshake only through its log,
 * without a disconnect callback */
static void on_log(mosquitto *, void *obj, int level, const char *m)
{
    auto *h = static_cast<dxs_broker *>(obj);
    if (level == MOSQ_LOG_ERR && h->state != CONNECTED && g_str_has_prefix(m, "OpenSSL Error")) {
        GST_DEBUG_OBJECT(h->log, "tls handshake failed: %s", m);
        h->tls_failed = true;
        h->state = FAILED;
    }
}

/* CONNACK server unavailable (v3 3, v5 0x88) or busy (v5 0x89) passes; other refusals
 * (credentials, client id, protocol) are settings errors */
static bool connack_transient(int rc)
{
    return rc == 3 || rc == 0x88 || rc == 0x89;
}

static const char *mosq_reason(int rc, int err)
{
    return rc == MOSQ_ERR_ERRNO ? g_strerror(err) : mosquitto_strerror(rc);
}

/* lock held via g. Runs the connect (first) or reconnect on a detached thread, because its
 * getaddrinfo may block for long and disconnect must not wait for it; the thread holds a ref, a
 * late return only records its result. Returns the call's result, or RESOLVING if it has not
 * returned within ms or stop was set (a later call collects it). */
static int start_connect(dxs_broker *h, std::unique_lock<std::mutex> &g, bool first, long ms,
                         int &err)
{
    if (!h->resolving && !h->res_done) {
        h->resolving = true;
        h->refs++;
        try {
            std::thread([h, first] {
                const int rc = first ? mosquitto_connect_async(h->mosq, h->host.c_str(), h->port,
                                                               h->keepalive)
                                     : mosquitto_reconnect_async(h->mosq);
                const int e = errno;
                {
                    std::lock_guard<std::mutex> l(h->lock);
                    h->resolving = false;
                    h->res_done = true;
                    h->res_rc = rc;
                    h->res_errno = e;
                }
                h->wake.notify_all();
                unref(h);
            }).detach();
        } catch (const std::system_error &) {
            h->resolving = false;
            h->refs--;
            err = 0;
            return MOSQ_ERR_NOMEM;
        }
    }
    h->wake.wait_for(g, std::chrono::milliseconds(ms), [h] { return h->res_done || h->stop; });
    if (!h->res_done)
        return RESOLVING;
    h->res_done = false;
    err = h->res_errno;
    return h->res_rc;
}

/* 1 connected, 0 still connecting, -1 failed. Windows select() reports a failed non-blocking
 * connect only in exceptfds, which libmosquitto's network thread does not watch: it would miss
 * a refused connect until the keepalive ends and could not be stopped meanwhile. So on Windows
 * the network thread starts only once the TCP connect is done. */
static int tcp_wait(mosquitto *m, long ms)
{
#ifdef _WIN32
    const int fd = mosquitto_socket(m);
    if (fd < 0)
        return -1;
    const SOCKET s = static_cast<SOCKET>(fd);
    fd_set w, e;
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    timeval tv{ static_cast<long>(ms / 1000), static_cast<long>(ms % 1000 * 1000) };
    const int n = select(0, nullptr, &w, &e, &tv);
    if (n < 0 || FD_ISSET(s, &e))
        return -1;
    return n > 0 ? 1 : 0;
#else
    (void)m;
    (void)ms;
    return 1;
#endif
}

static void retry_connect(dxs_broker *h)
{
    std::unique_lock<std::mutex> g(h->lock);
    unsigned tls_fails = 0, stalled = 0;
    while (!h->wake.wait_for(g, std::chrono::seconds(1), [h] { return h->stop; })) {
        /* libmosquitto 2.0.11 stalls silently on a TLS connect to a closed port */
        const bool stuck = h->looping && h->tls && !h->connected_once && h->state != CONNECTED;
        stalled = stuck ? stalled + 1 : 0;
        if (h->looping && !h->tls_failed && !h->lost && stalled < 3)
            continue;
        stalled = 0;
        if (h->looping && h->lost.exchange(false)) {
            g.unlock();
            mosquitto_loop_stop(h->mosq, false);
            g.lock();
            h->looping = false;
            GST_DEBUG_OBJECT(h->log, "connect retry: network thread ended after the loss");
        } else if (h->looping) {
            g.unlock();
            mosquitto_loop_stop(h->mosq, true);
            g.lock();
            h->looping = false;
            h->tls_failed = false;
            if (!tls_fails++)
                GST_WARNING_OBJECT(h->log, "connect failed: TLS handshake refused, retrying");
            else
                GST_LOG_OBJECT(h->log, "connect retry: TLS handshake refused count=%u",
                               tls_fails);
            continue;
        }
        int rc = MOSQ_ERR_SUCCESS, err = 0;
        if (!h->tcp_pending && (rc = start_connect(h, g, false, 1000, err)) == RESOLVING)
            continue;
        g.unlock();
        const char *why = rc == MOSQ_ERR_SUCCESS ? "" : mosq_reason(rc, err);
        const int tcp = rc == MOSQ_ERR_SUCCESS ? tcp_wait(h->mosq, 500) : -1;
        h->tcp_pending = tcp == 0;
        if (tcp > 0)
            rc = mosquitto_loop_start(h->mosq);
        g.lock();
        if (tcp > 0 && rc == MOSQ_ERR_SUCCESS) {
            GST_DEBUG_OBJECT(h->log, "connect retry: socket open, network thread started");
            h->looping = true;
            continue;
        }
        if (tcp == 0)
            continue;
        GST_LOG_OBJECT(h->log, "connect retry failed: %s",
                       *why ? why : tcp < 0 ? "connection refused" : mosquitto_strerror(rc));
    }
}

static void mqtt_disconnect(dxs_broker_t *h) noexcept
{
    if (!h)
        return;
    GST_DEBUG_OBJECT(h->log, "disconnect state=%d", h->state.load());
    if (h->retry.joinable()) {
        {
            std::lock_guard<std::mutex> g(h->lock);
            h->stop = true;
        }
        h->wake.notify_all();
        h->retry.join();
    }
    bool gave_up;
    {
        std::lock_guard<std::mutex> g(h->qlock);
        if (!h->q.empty())
            GST_DEBUG_OBJECT(h->log, "disconnect discards %zu kept messages", h->q.size());
        gave_up = h->gave_up;
    }
    bool resolving;
    {
        std::lock_guard<std::mutex> g(h->lock);
        h->stop = true;
        resolving = h->resolving;
    }
    if (resolving) {
        /* the connect thread still uses mosq; the last unref destroys it */
        GST_DEBUG_OBJECT(h->log, "disconnect leaves the pending host name lookup");
    } else if (h->mosq) {
        /* connected: the network thread sends queued publishes, then exits on DISCONNECT;
         * otherwise it may sit in a blocking reconnect, or the broker does not read (shutdown
         * gave up), so stop it forcibly */
        bool connected = h->state == CONNECTED && !gave_up;
        mosquitto_disconnect(h->mosq);
        if (h->looping)
            mosquitto_loop_stop(h->mosq, !connected);
    }
    unref(h);
}

/* stop: while connected waits up to timeout_ms for the kept and in-flight messages, then gives
 * them up (lost) */
static void mqtt_shutdown(dxs_broker_t *h, int timeout_ms) noexcept
{
    size_t left = 0;
    for (int waited = 0;; waited += 10) {
        {
            std::lock_guard<std::mutex> g(h->qlock);
            if (h->state == CONNECTED) {
                try {
                    drain(h);
                } catch (...) {
                }
            }
            left = h->q.size() + h->inflight.size();
            if (!left)
                return;
            if (waited >= timeout_ms || h->state != CONNECTED) {
                h->gave_up = true;
                h->undelivered += h->q.size();
                h->q.clear();
                h->q_bytes = 0;
                give_up_inflight(h);
                break;
            }
        }
        g_usleep(10000);
    }
    GST_DEBUG_OBJECT(h->log, "shutdown gives up %zu messages not sent", left);
}

static uint64_t mqtt_lost(dxs_broker_t *h) noexcept
{
    return h->undelivered;
}

static int fail(dxs_broker_t *h, int st, char *msg, const std::string &what)
{
    std::snprintf(msg, DXS_MSG_LEN, "mqtt: %s", what.c_str());
    mqtt_disconnect(h);
    return st;
}

/* connect AGAIN: *out = h with the retry thread running */
static int pending(dxs_broker_t *h, dxs_broker_t **out, char *msg)
{
    try {
        h->retry = std::thread(retry_connect, h);
    } catch (const std::system_error &e) {
        return fail(h, DXS_ERR_FAILED, msg, std::string("retry thread: ") + e.what());
    }
    GST_DEBUG_OBJECT(h->log, "connect pending reason='%s'", msg);
    *out = h;
    return DXS_ERR_AGAIN;
}

static int mqtt_connect(const char *conn_info, const char *config_path, const char *topic,
                        GstObject *log, dxs_broker_t **out, char msg[DXS_MSG_LEN]) noexcept
{
    try {
        static std::once_flag init;
        std::call_once(init, [] { mosquitto_lib_init(); });
        std::string host;
        int port = 0;
        if (!conn_info || !parse_conn_info(conn_info, host, port))
            return fail(nullptr, DXS_ERR_INVALID, msg,
                        std::string("invalid conn-info '") + (conn_info ? conn_info : "") +
                            "', expected host:port");
        Config c;
        std::string err;
        if (config_path && *config_path && !read_config(config_path, c, err))
            return fail(nullptr, DXS_ERR_INVALID, msg, err);

        GST_DEBUG_OBJECT(log, "connect conn=%s topic=%s tls=%d user=%d timeout=%ldms keepalive=%lds",
                         conn_info, topic ? topic : "", c.tls_enable, !c.username.empty(),
                         c.timeout_ms, c.keepalive);
        auto *h = new dxs_broker;
        h->log = log ? GST_OBJECT(gst_object_ref(log)) : nullptr;
        h->topic = topic ? topic : "";
        h->host = host;
        h->port = port;
        h->keepalive = static_cast<int>(c.keepalive);
        h->q_max = static_cast<size_t>(c.queue_kbytes) * 1024;
        /* libmosquitto 2.0 does not free its mutexes for a client without an id: 9 handles
         * per client on Windows (NFR-002). A random id like the broker would assign. */
        if (c.client_id.empty()) {
            char id[20];
            std::snprintf(id, sizeof id, "dxs%08x%08x", g_random_int(), g_random_int());
            c.client_id = id;
        }
        h->mosq = mosquitto_new(c.client_id.c_str(), true, h);
        if (!h->mosq)
            return fail(h, DXS_ERR_NO_MEMORY, msg, "mosquitto_new failed");
        int rc;
        if (c.tls_enable) {
            h->tls = true;
            rc = mosquitto_tls_set(h->mosq, opt(c.tls_cafile), opt(c.tls_capath),
                                   opt(c.tls_certfile), opt(c.tls_keyfile), nullptr);
            if (rc == MOSQ_ERR_SUCCESS && c.tls_insecure)
                rc = mosquitto_tls_insecure_set(h->mosq, true);
            if (rc != MOSQ_ERR_SUCCESS)
                return fail(h, DXS_ERR_INVALID, msg,
                            std::string("TLS setup: ") + mosquitto_strerror(rc));
        }
        if (!c.username.empty()) {
            rc = mosquitto_username_pw_set(h->mosq, c.username.c_str(), c.password.c_str());
            if (rc != MOSQ_ERR_SUCCESS)
                return fail(h, DXS_ERR_INVALID, msg,
                            std::string("username/password: ") + mosquitto_strerror(rc));
        }
        mosquitto_connect_callback_set(h->mosq, on_connect);
        mosquitto_disconnect_callback_set(h->mosq, on_disconnect);
        mosquitto_log_callback_set(h->mosq, on_log);
        mosquitto_publish_callback_set(h->mosq, on_publish);
        const gint64 t0 = g_get_monotonic_time();
        int cerr = 0;
        {
            std::unique_lock<std::mutex> g(h->lock);
            rc = start_connect(h, g, true, c.timeout_ms, cerr);
        }
        const std::string where = std::string("connect to ") + conn_info + ": ";
        if (rc == RESOLVING) {
            std::snprintf(msg, DXS_MSG_LEN, "mqtt: %shost name not resolved within %ld ms",
                          where.c_str(), c.timeout_ms);
            return pending(h, out, msg);
        }
        /* libmosquitto 2 reports a refused TLS socket as MOSQ_ERR_TLS + EPROTO; a bad CA file
         * gives another errno */
        if (rc == MOSQ_ERR_ERRNO || rc == MOSQ_ERR_EAI ||
            (rc == MOSQ_ERR_TLS && cerr == EPROTO)) {
            /* broker down or name not resolvable yet: keep trying in the background */
            std::snprintf(msg, DXS_MSG_LEN, "mqtt: %s%s", where.c_str(), mosq_reason(rc, cerr));
            return pending(h, out, msg);
        }
        if (rc != MOSQ_ERR_SUCCESS)
            return fail(h, rc == MOSQ_ERR_NOMEM ? DXS_ERR_NO_MEMORY : DXS_ERR_INVALID, msg,
                        where + mosq_reason(rc, cerr));
        const int tcp = tcp_wait(h->mosq, c.timeout_ms);
        if (tcp <= 0) {
            h->tcp_pending = tcp == 0;
            if (tcp < 0)
                std::snprintf(msg, DXS_MSG_LEN, "mqtt: %sconnection refused", where.c_str());
            else
                std::snprintf(msg, DXS_MSG_LEN, "mqtt: %sno answer within %ld ms", where.c_str(),
                              c.timeout_ms);
            return pending(h, out, msg);
        }
        rc = mosquitto_loop_start(h->mosq);
        if (rc != MOSQ_ERR_SUCCESS)
            return fail(h, DXS_ERR_FAILED, msg,
                        std::string("loop start: ") + mosquitto_strerror(rc));
        h->looping = true;
        for (long waited = static_cast<long>((g_get_monotonic_time() - t0) / 1000);
             h->state == CONNECTING && waited < c.timeout_ms; waited += 10)
            g_usleep(10000);
        if (h->tls_failed)
            return fail(h, DXS_ERR_INVALID, msg, where + "TLS handshake failed");
        if (h->state == FAILED && !connack_transient(h->conn_rc))
            return fail(h, DXS_ERR_INVALID, msg, where + mosquitto_connack_string(h->conn_rc));
        if (h->state == FAILED) {
            /* the network thread reconnects after a refused CONNACK */
            std::snprintf(msg, DXS_MSG_LEN, "mqtt: %s%s", where.c_str(),
                          mosquitto_connack_string(h->conn_rc));
            return pending(h, out, msg);
        }
        if (h->state != CONNECTED) {
            std::snprintf(msg, DXS_MSG_LEN, "mqtt: %sno answer within %ld ms", where.c_str(),
                          c.timeout_ms);
            return pending(h, out, msg);
        }
#ifdef _WIN32
        /* reconnects after a lost connection, see on_disconnect */
        try {
            h->retry = std::thread(retry_connect, h);
        } catch (const std::system_error &e) {
            return fail(h, DXS_ERR_FAILED, msg, std::string("retry thread: ") + e.what());
        }
#endif
        *out = h;
        GST_DEBUG_OBJECT(log, "connected conn=%s", conn_info);
        return DXS_OK;
    } catch (...) {
        std::snprintf(msg, DXS_MSG_LEN, "mqtt: out of memory");
        return DXS_ERR_NO_MEMORY;
    }
}

static int mqtt_send(dxs_broker_t *h, const void *data, size_t len, const char *,
                     char msg[DXS_MSG_LEN]) noexcept
{
    if (len > INT32_MAX) {
        std::snprintf(msg, DXS_MSG_LEN, "mqtt: message too large (%zu bytes)", len);
        return DXS_ERR_INVALID;
    }
    try {
        std::lock_guard<std::mutex> g(h->qlock);
        const bool connected = h->state == CONNECTED;
        if (connected && drain(h) && h->q_bytes + h->inflight_bytes + len <= h->q_max) {
            int rc = mosquitto_publish(h->mosq, nullptr, h->topic.c_str(), static_cast<int>(len),
                                       data, 0, false);
            if (rc == MOSQ_ERR_SUCCESS) {
                h->inflight.push_back(len);
                h->inflight_bytes += len;
                h->q_full = false;
                GST_TRACE_OBJECT(h->log, "publish bytes=%zu topic=%s", len, h->topic.c_str());
                return DXS_OK;
            }
            if (rc != MOSQ_ERR_NO_CONN && rc != MOSQ_ERR_CONN_LOST) {
                std::snprintf(msg, DXS_MSG_LEN, "mqtt: publish: %s", mosquitto_strerror(rc));
                return DXS_ERR_FAILED;
            }
        }
        if (h->q_bytes + h->inflight_bytes + len > h->q_max) {
            if (!h->q_full)
                GST_WARNING_OBJECT(h->log, "queue full (queue.buffering.max.kbytes), dropping "
                                           "new messages until it drains");
            h->q_full = true;
            std::snprintf(msg, DXS_MSG_LEN, "mqtt: %sthe queue is full (%zu messages, %zu bytes "
                          "not sent yet)", connected ? "" : "not connected and ",
                          h->q.size() + h->inflight.size(), h->q_bytes + h->inflight_bytes);
            return DXS_ERR_FULL;
        }
        h->q.emplace_back(static_cast<const char *>(data), len);
        h->q_bytes += len;
        h->q_full = false;
    } catch (...) {
        std::snprintf(msg, DXS_MSG_LEN, "mqtt: out of memory");
        return DXS_ERR_NO_MEMORY;
    }
    std::snprintf(msg, DXS_MSG_LEN, "mqtt: not connected, message kept");
    return DXS_ERR_AGAIN;
}

/* waits until the kept messages are handed to libmosquitto */
static int mqtt_flush(dxs_broker_t *h, int timeout_ms, char msg[DXS_MSG_LEN]) noexcept
{
    size_t left = 0;
    for (int waited = 0;; waited += 10) {
        {
            std::lock_guard<std::mutex> g(h->qlock);
            if (h->state == CONNECTED)
                drain(h);
            left = h->q.size();
        }
        if (!left)
            return DXS_OK;
        if (waited >= timeout_ms)
            break;
        g_usleep(10000);
    }
    std::snprintf(msg, DXS_MSG_LEN, "mqtt: %zu messages not sent", left);
    return DXS_ERR_TIMEOUT;
}

static const dxs_broker_ops_t ops = { mqtt_connect, mqtt_send, mqtt_disconnect, mqtt_flush,
                                      mqtt_lost, mqtt_shutdown };
static const dxs_module_info_t info = { DXS_MODULE_ABI, "mqtt", DXS_OPS_BROKER, &ops, nullptr, nullptr };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_mqtt_debug, "dxs-mqtt", 0, "DX-Stream MQTT broker module");
        return true;
    }();
    (void)init;
    return &info;
}
