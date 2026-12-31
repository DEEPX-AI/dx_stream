#include <gmodule.h>
#include <gst/gst.h>
#include <hiredis.h> /* hiredis.pc adds <prefix>/include/hiredis (0.14 and 1.x) */
#include <sys/socket.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include "dxs_broker_ops.h"
#include "dxs_kv_config.h"
#include "dxs_module.h"

GST_DEBUG_CATEGORY_STATIC(dxs_redis_debug);
#define GST_CAT_DEFAULT dxs_redis_debug

namespace {

struct Config {
    std::string host, username, password;
    int port = 0;
    long db = 0;
    long maxlen = 0; /* 0: no trim */
    bool allow_plaintext_auth = false;
    long connect_ms = 2000, command_ms = 2000, reconnect_ms = 1000;
    long queue_kbytes = 51200; /* same key and default as Kafka/MQTT (FR-053) */
};

/* a connect or reply error the server may get over (down, loading, failing over) */
bool transient_reply(const char *s)
{
    for (const char *p : { "LOADING", "BUSY", "MASTERDOWN", "TRYAGAIN", "CLUSTERDOWN" })
        if (g_str_has_prefix(s, p))
            return true;
    return false;
}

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

bool parse_long(const std::string &k, const std::string &v, long lo, long hi, long &out,
                std::string &err)
{
    char *end = nullptr;
    long t = std::strtol(v.c_str(), &end, 10);
    if (v.empty() || *end || t < lo || t > hi)
        err = "bad " + k + " '" + v + "' (expected " + std::to_string(lo) + ".." +
              std::to_string(hi) + ")";
    else
        out = t;
    return err.empty();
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
    if (!dxs::kv_config_read(path, [&](const std::string &, const std::string &k,
                                       const std::string &v, std::string &why) {
        /* connect + one handshake command at most 8 s: start stays within FR-054 10 s */
        if (k == "maxlen")
            parse_long(k, v, 0, LONG_MAX, c.maxlen, why);
        else if (k == "db")
            parse_long(k, v, 0, INT32_MAX, c.db, why);
        else if (k == "username")
            c.username = v;
        else if (k == "password")
            c.password = v;
        else if (k == "allow_plaintext_auth")
            parse_bool(k, v, c.allow_plaintext_auth, why);
        else if (k == "connection_timeout")
            parse_long(k, v, 1, 4000, c.connect_ms, why);
        else if (k == "command_timeout")
            parse_long(k, v, 1, 4000, c.command_ms, why);
        else if (k == "reconnect_interval")
            parse_long(k, v, 1, 60000, c.reconnect_ms, why);
        else if (k == "queue.buffering.max.kbytes")
            parse_long(k, v, 1, LONG_MAX / 1024, c.queue_kbytes, why);
        else
            why = "unknown key '" + k + "'";
        return why.empty();
    }, err))
        return false;
    if (!c.username.empty() && c.password.empty())
        err = std::string(path) + ": username needs password";
    /* no TLS (DEC-11): AUTH always crosses the network in plain text (FR-075) */
    else if (!c.password.empty() && !c.allow_plaintext_auth)
        err = std::string(path) + ": Redis AUTH is sent in plain text (no TLS); set "
              "allow_plaintext_auth = true to allow it on a trusted network";
    return err.empty();
}

timeval tv_ms(long ms)
{
    return timeval{ static_cast<time_t>(ms / 1000), static_cast<suseconds_t>(ms % 1000 * 1000) };
}

enum Open { OPENED, RETRY, REFUSED };

} // namespace

struct dxs_broker {
    Config cfg;
    GstObject *log = nullptr;
    std::string stream;
    std::thread worker;
    std::mutex m;
    std::condition_variable cv;
    /* worker-owned; set and freed under m so disconnect can shut its socket down */
    redisContext *c = nullptr;
    bool connected = false, stop = false;
    std::string last_error;
    /* front is in flight; sent in order, kept across reconnects */
    std::deque<std::string> q;
    size_t q_bytes = 0, q_max = 0;
    bool q_full = false; /* warned once until a message fits */
    unsigned failed = 0, failed_told = 0; /* XADD refused by the server, reported */
};

/* m not held. Connects and runs AUTH, SELECT and a TYPE check of the stream key. */
static Open redis_open(dxs_broker *h, std::string &why)
{
    const Config &cfg = h->cfg;
    redisContext *c = redisConnectWithTimeout(cfg.host.c_str(), cfg.port, tv_ms(cfg.connect_ms));
    if (!c) {
        why = "out of memory";
        return RETRY;
    }
    if (c->err) {
        why = c->errstr;
        redisFree(c);
        return RETRY;
    }
    {
        std::lock_guard<std::mutex> g(h->m);
        if (h->stop) {
            redisFree(c);
            why = "stopped";
            return RETRY;
        }
        h->c = c;
    }
    redisSetTimeout(c, tv_ms(cfg.command_ms));
    Open st = OPENED;
    auto cmd = [&](const char *what, std::vector<std::string> args) -> redisReply * {
        std::vector<const char *> argv;
        std::vector<size_t> lens;
        for (auto &a : args) {
            argv.push_back(a.data());
            lens.push_back(a.size());
        }
        auto *r = static_cast<redisReply *>(
            redisCommandArgv(c, static_cast<int>(argv.size()), argv.data(), lens.data()));
        if (!r) {
            why = std::string(what) + ": " + c->errstr;
            st = RETRY;
        } else if (r->type == REDIS_REPLY_ERROR) {
            why = std::string(what) + ": " + r->str;
            st = transient_reply(r->str) ? RETRY : REFUSED;
            freeReplyObject(r);
            r = nullptr;
        }
        return r;
    };
    redisReply *r = nullptr;
    if (!cfg.password.empty()) {
        r = cfg.username.empty() ? cmd("AUTH", { "AUTH", cfg.password })
                                 : cmd("AUTH", { "AUTH", cfg.username, cfg.password });
        freeReplyObject(r);
    }
    if (st == OPENED && cfg.db) {
        r = cmd("SELECT", { "SELECT", std::to_string(cfg.db) });
        freeReplyObject(r);
    }
    if (st == OPENED) {
        r = cmd("TYPE", { "TYPE", h->stream });
        if (r && r->type == REDIS_REPLY_STATUS && std::strcmp(r->str, "stream") &&
            std::strcmp(r->str, "none")) {
            why = "key '" + h->stream + "' holds a " + r->str + ", not a stream";
            st = REFUSED;
        }
        freeReplyObject(r);
    }
    if (st == OPENED)
        return OPENED;
    if (g_str_has_prefix(why.c_str(), "TYPE: NOAUTH"))
        why = "the server requires a password (NOAUTH); set password in the config";
    std::lock_guard<std::mutex> g(h->m);
    redisFree(h->c);
    h->c = nullptr;
    return st;
}

static void redis_run(dxs_broker *h)
{
    std::unique_lock<std::mutex> g(h->m);
    bool backoff = !h->connected, warned = !h->connected;
    const auto interval = std::chrono::milliseconds(h->cfg.reconnect_ms);
    while (!h->stop) {
        if (!h->connected) {
            if (backoff && h->cv.wait_for(g, interval, [h] { return h->stop; }))
                break;
            g.unlock();
            std::string why;
            Open st = redis_open(h, why);
            g.lock();
            if (st == OPENED) {
                h->connected = true;
                backoff = warned = false;
                GST_INFO_OBJECT(h->log, "connected, %zu kept messages to send", h->q.size());
                continue;
            }
            backoff = true;
            h->last_error = why;
            if (!warned)
                GST_WARNING_OBJECT(h->log, "connect failed: %s, retrying", why.c_str());
            else
                GST_LOG_OBJECT(h->log, "connect retry failed: %s", why.c_str());
            warned = true;
            continue;
        }
        h->cv.wait(g, [h] { return h->stop || !h->q.empty(); });
        if (h->stop)
            break;
        /* only this thread pops; push_back keeps the reference valid */
        const std::string &msg = h->q.front();
        std::string mx = std::to_string(h->cfg.maxlen);
        std::vector<const char *> argv{ "XADD", h->stream.c_str() };
        std::vector<size_t> lens{ 4, h->stream.size() };
        if (h->cfg.maxlen) {
            argv.insert(argv.end(), { "MAXLEN", "~", mx.c_str() });
            lens.insert(lens.end(), { 6, 1, mx.size() });
        }
        argv.insert(argv.end(), { "*", "data", msg.data() });
        lens.insert(lens.end(), { 1, 4, msg.size() });
        redisContext *c = h->c;
        g.unlock();
        auto *r = static_cast<redisReply *>(
            redisCommandArgv(c, static_cast<int>(argv.size()), argv.data(), lens.data()));
        g.lock();
        if (!r) {
            /* the message stays at the front: at least once, a duplicate is possible */
            h->last_error = std::string("connection lost: ") + c->errstr;
            redisFree(h->c);
            h->c = nullptr;
            h->connected = false;
            backoff = false;
            if (!h->stop) {
                GST_WARNING_OBJECT(h->log, "send failed, reconnecting: %s", h->last_error.c_str());
                warned = true;
            }
            continue;
        }
        if (r->type == REDIS_REPLY_ERROR && transient_reply(r->str)) {
            h->last_error = std::string("XADD: ") + r->str;
            GST_LOG_OBJECT(h->log, "send retry later: %s", h->last_error.c_str());
            freeReplyObject(r);
            h->cv.wait_for(g, interval, [h] { return h->stop; });
            continue;
        }
        if (r->type == REDIS_REPLY_ERROR) {
            h->failed++;
            h->last_error = std::string("XADD refused: ") + r->str;
            GST_DEBUG_OBJECT(h->log, "send refused bytes=%zu reason='%s'", msg.size(), h->last_error.c_str());
        } else {
            GST_TRACE_OBJECT(h->log, "xadd bytes=%zu id=%s", msg.size(),
                             r->type == REDIS_REPLY_STRING ? r->str : "?");
        }
        freeReplyObject(r);
        h->q_bytes -= msg.size();
        h->q.pop_front();
        h->cv.notify_all();
    }
}

/* m held. true: queue empty within timeout_ms */
static bool drain_wait(dxs_broker *h, std::unique_lock<std::mutex> &g, int timeout_ms)
{
    return h->cv.wait_for(g, std::chrono::milliseconds(timeout_ms),
                          [h] { return h->q.empty() || h->stop; }) &&
           h->q.empty();
}

static void redis_disconnect(dxs_broker_t *h) noexcept
{
    if (!h)
        return;
    std::unique_lock<std::mutex> g(h->m);
    GST_DEBUG_OBJECT(h->log, "disconnect connected=%d queued=%zu", h->connected, h->q.size());
    /* EOS already flushed; this is shutdown without EOS */
    if (h->connected && h->worker.joinable())
        drain_wait(h, g, 1000);
    if (!h->q.empty())
        GST_DEBUG_OBJECT(h->log, "disconnect discards %zu kept messages", h->q.size());
    h->stop = true;
    /* a command stuck on a silent server returns now instead of after command_timeout */
    if (h->c && h->c->fd >= 0)
        shutdown(h->c->fd, SHUT_RDWR);
    h->cv.notify_all();
    g.unlock();
    if (h->worker.joinable())
        h->worker.join();
    if (h->c)
        redisFree(h->c);
    delete h;
}

static int fail(dxs_broker_t *h, int st, char *msg, const std::string &what)
{
    std::snprintf(msg, DXS_MSG_LEN, "redis: %s", what.c_str());
    redis_disconnect(h);
    return st;
}

static int redis_connect(const char *conn_info, const char *config_path, const char *topic,
                         GstObject *log, dxs_broker_t **out, char msg[DXS_MSG_LEN]) noexcept
{
    try {
        Config c;
        if (!conn_info || !parse_conn_info(conn_info, c.host, c.port))
            return fail(nullptr, DXS_ERR_INVALID, msg,
                        std::string("invalid conn-info '") + (conn_info ? conn_info : "") +
                            "', expected host:port");
        std::string err;
        if (config_path && *config_path && !read_config(config_path, c, err))
            return fail(nullptr, DXS_ERR_INVALID, msg, err);
        GST_DEBUG_OBJECT(log, "connect conn=%s stream=%s db=%ld maxlen=%ld user=%d auth=%d "
                         "timeout=%ldms", conn_info, topic ? topic : "", c.db, c.maxlen,
                         !c.username.empty(), !c.password.empty(), c.connect_ms);
        auto *h = new dxs_broker;
        h->cfg = c;
        h->log = log;
        h->stream = topic ? topic : "";
        h->q_max = static_cast<size_t>(c.queue_kbytes) * 1024;
        const std::string where = std::string("connect to ") + conn_info + ": ";
        std::string why;
        Open st = redis_open(h, why);
        if (st == REFUSED)
            return fail(h, DXS_ERR_INVALID, msg, where + why);
        h->connected = st == OPENED;
        try {
            h->worker = std::thread(redis_run, h);
        } catch (const std::system_error &e) {
            return fail(h, DXS_ERR_FAILED, msg, std::string("worker thread: ") + e.what());
        }
        *out = h;
        if (st == RETRY) {
            h->last_error = why;
            std::snprintf(msg, DXS_MSG_LEN, "redis: %s%s", where.c_str(), why.c_str());
            GST_DEBUG_OBJECT(log, "connect pending reason='%s'", msg);
            return DXS_ERR_AGAIN;
        }
        GST_DEBUG_OBJECT(log, "connected conn=%s", conn_info);
        return DXS_OK;
    } catch (...) {
        std::snprintf(msg, DXS_MSG_LEN, "redis: out of memory");
        return DXS_ERR_NO_MEMORY;
    }
}

/* queues for the worker; never waits for the server */
static int redis_send(dxs_broker_t *h, const void *data, size_t len, const char *,
                      char msg[DXS_MSG_LEN]) noexcept
{
    try {
        std::lock_guard<std::mutex> g(h->m);
        if (h->q_bytes + len > h->q_max) {
            if (!h->q_full)
                GST_WARNING_OBJECT(h->log, "queue full (queue.buffering.max.kbytes), dropping "
                                           "new messages until it drains");
            h->q_full = true;
            std::snprintf(msg, DXS_MSG_LEN, "redis: %s and the queue is full (%zu messages, "
                          "%zu bytes)", h->connected ? "sending slowly" : "not connected",
                          h->q.size(), h->q_bytes);
            return DXS_ERR_FULL;
        }
        h->q.emplace_back(static_cast<const char *>(data), len);
        h->q_bytes += len;
        h->q_full = false;
        h->cv.notify_all();
        if (h->failed != h->failed_told) {
            h->failed_told = h->failed;
            std::snprintf(msg, DXS_MSG_LEN, "redis: %s", h->last_error.c_str());
            return DXS_ERR_DEVICE;
        }
        if (!h->connected) {
            std::snprintf(msg, DXS_MSG_LEN, "redis: not connected, message kept: %s",
                          h->last_error.c_str());
            return DXS_ERR_AGAIN;
        }
    } catch (...) {
        std::snprintf(msg, DXS_MSG_LEN, "redis: out of memory");
        return DXS_ERR_NO_MEMORY;
    }
    GST_TRACE_OBJECT(h->log, "queued bytes=%zu stream=%s", len, h->stream.c_str());
    return DXS_OK;
}

static int redis_flush(dxs_broker_t *h, int timeout_ms, char msg[DXS_MSG_LEN]) noexcept
{
    std::unique_lock<std::mutex> g(h->m);
    if (!drain_wait(h, g, timeout_ms)) {
        std::snprintf(msg, DXS_MSG_LEN, "redis: %zu messages not sent", h->q.size());
        return DXS_ERR_TIMEOUT;
    }
    if (h->failed != h->failed_told) {
        std::snprintf(msg, DXS_MSG_LEN, "redis: %u messages not stored: %s",
                      h->failed - h->failed_told, h->last_error.c_str());
        h->failed_told = h->failed;
        return DXS_ERR_DEVICE;
    }
    return DXS_OK;
}

static const dxs_broker_ops_t ops = { redis_connect, redis_send, redis_disconnect, redis_flush,
                                       nullptr /* lost: XADD refusals are reported by send/flush */,
                                       nullptr };
static const dxs_module_info_t info = { DXS_MODULE_ABI, "redis", DXS_OPS_BROKER, &ops, nullptr, nullptr };

extern "C" G_MODULE_EXPORT const dxs_module_info_t *dxs_module_entry(void) noexcept
{
    static const bool init = [] {
        GST_DEBUG_CATEGORY_INIT(dxs_redis_debug, "dxs-redis", 0, "DX-Stream Redis Streams broker module");
        return true;
    }();
    (void)init;
    return &info;
}
