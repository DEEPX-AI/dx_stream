#pragma once
#include <gst/gst.h>
#include <dxvnpu/dxvnpu_c_api.h>
#include "dxs_post.h"

/* "dxs-vnpumem": device frames and buffers, for helpers that have no element */
GstDebugCategory *dxvn_debug_category() noexcept;

namespace dxvn {

constexpr gint kPollMs = 50;
/* drain gives up, and a waiting handle_frame posts an ERROR, when the device makes no
 * progress for this long */
constexpr gint64 kDrainStallMs = 5000;

/* handle_frame's device stall check, fed on each acquire/put TIMEOUT. The clock runs only
 * while the device alone keeps the input waiting (waiting_on_device: the output task is not
 * pushing and holds no device frame downstream), in any state: a PAUSED sink waiting to
 * preroll or holding its preroll shows as pushing. Output progress restarts it */
class StallClock {
public:
    bool expired(bool waiting_on_device, guint64 progress) noexcept
    {
        const gint64 now = g_get_monotonic_time();
        if (!waiting_on_device || !since_ || progress != seen_) {
            since_ = now;
            seen_ = progress;
            return false;
        }
        return now - since_ >= kDrainStallMs * G_TIME_SPAN_MILLISECOND;
    }
    void reset() noexcept { since_ = 0; }

private:
    gint64 since_ = 0;
    guint64 seen_ = 0;
};

/* owns one dxvnpu_buffer_t handle; release is the only terminator */
class Buffer {
public:
    Buffer() noexcept = default;
    ~Buffer() { reset(); }
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    dxvnpu_buffer_t *out() noexcept
    {
        reset();
        return &b_;
    }
    dxvnpu_buffer_t get() const noexcept { return b_; }
    dxvnpu_buffer_t take() noexcept
    {
        dxvnpu_buffer_t b = b_;
        b_ = nullptr;
        return b;
    }
    explicit operator bool() const noexcept { return b_ != nullptr; }
    dxvnpu_status_t reset() noexcept
    {
        dxvnpu_status_t s = DXVNPU_OK;
        /* a failed release leaves the handle valid for a retry */
        for (int i = 0; b_ && i < 3; i++)
            s = dxvnpu_buffer_release(&b_);
        if (b_) {
            GST_CAT_WARNING(dxvn_debug_category(), "buffer release failed handle=%p reason='%s'",
                            b_, dxvnpu_status_string(s));
            b_ = nullptr;
        }
        return s;
    }

private:
    dxvnpu_buffer_t b_ = nullptr;
};

class Config {
public:
    Config() noexcept = default;
    ~Config()
    {
        if (c_)
            dxvnpu_config_destroy(&c_);
    }
    Config(const Config &) = delete;
    Config &operator=(const Config &) = delete;
    dxvnpu_config_t *out() noexcept { return &c_; }
    dxvnpu_config_t get() const noexcept { return c_; }

private:
    dxvnpu_config_t c_ = nullptr;
};

// headers without DXVNPU_ERROR_THERMAL: an overheated device fails as a generic error, no throttling
inline bool is_thermal(dxvnpu_status_t s) noexcept
{
#ifdef HAVE_DXVNPU_ERROR_THERMAL
    return s == DXVNPU_ERROR_THERMAL;
#else
    (void)s;
    return false;
#endif
}

inline const char *status_str(dxvnpu_status_t s) noexcept
{
    const char *str = dxvnpu_status_string(s);
    return str ? str : "unknown status";
}

/* the GError domain/code for a dxvnpu status */
inline void status_error(dxvnpu_status_t s, GQuark *dom, gint *err) noexcept
{
    GQuark domain = GST_LIBRARY_ERROR;
    gint code = GST_LIBRARY_ERROR_FAILED;
    switch (s) {
    case DXVNPU_ERROR_DEVICE_NOT_FOUND:
        domain = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_NOT_FOUND;
        break;
    case DXVNPU_ERROR_DEVICE_BUSY:
        domain = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_BUSY;
        break;
    case DXVNPU_ERROR_OUT_OF_MEMORY:
    case DXVNPU_ERROR_DEVICE_FULL:
        domain = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_NO_SPACE_LEFT;
        break;
    case DXVNPU_ERROR_IO:
#ifdef HAVE_DXVNPU_ERROR_THERMAL
    case DXVNPU_ERROR_THERMAL:
#endif
        domain = GST_RESOURCE_ERROR;
        code = GST_RESOURCE_ERROR_FAILED;
        break;
    case DXVNPU_ERROR_NOT_SUPPORTED:
        domain = GST_CORE_ERROR;
        code = GST_CORE_ERROR_NOT_IMPLEMENTED;
        break;
    case DXVNPU_ERROR_INIT_FAILED:
    case DXVNPU_ERROR_NOT_INITIALIZED:
        code = GST_LIBRARY_ERROR_INIT;
        break;
    default:
        break;
    }
    *dom = domain;
    *err = code;
}

/* cheap pre-flight check run in open() so autopluggers skip us; it cannot detect a device
 * whose firmware stops answering, so pipeline creation can still fail later */
inline bool device_usable(gint id, gchar **why) noexcept
{
    uint64_t n = 0;
    dxvnpu_status_t s = dxvnpu_get_device_count(&n);
    if (s || n == 0) {
        *why = g_strdup_printf("no DEEPX vnpu device found (%s)", s ? status_str(s) : "count 0");
        return false;
    }
    if (id >= 0 && static_cast<uint64_t>(id) >= n) {
        *why = g_strdup_printf("device %d does not exist, %" G_GUINT64_FORMAT " present", id, n);
        return false;
    }
    const gint first = id < 0 ? 0 : id, last = id < 0 ? static_cast<gint>(n) - 1 : id;
    for (gint d = first; d <= last; d++) {
        dxvnpu_device_health_t h = DXVNPU_DEVICE_HEALTH_ERROR;
        dxvnpu_refresh_device_status(static_cast<int8_t>(d));
        s = dxvnpu_get_device_health(static_cast<int8_t>(d), &h);
        if (!s && h != DXVNPU_DEVICE_HEALTH_ERROR && h != DXVNPU_DEVICE_HEALTH_CRITICAL)
            return true;
        g_free(*why);
        *why = s ? g_strdup_printf("device %d health query failed: %s", d, status_str(s))
                 : g_strdup_printf("device %d reports health %d", d, h);
    }
    return false;
}

} // namespace dxvn

#define DXVN_OPEN_CHECK(self, device_id)                                                   \
    G_STMT_START                                                                          \
    {                                                                                     \
        gchar *why_ = nullptr;                                                            \
        if (!dxvn::device_usable(device_id, &why_)) {                                     \
            GST_ELEMENT_ERROR(self, RESOURCE, NOT_FOUND,                                  \
                              ("DEEPX vnpu device is not available"),                     \
                              ("device unusable device-id=%d reason='%s'", device_id, why_)); \
            g_free(why_);                                                                 \
            return FALSE;                                                                 \
        }                                                                                 \
    }                                                                                     \
    G_STMT_END

/* posts "<text>: <status>" as an ERROR, the GError picked from the status; what names the
 * dxvnpu call in the debug */
#define DXVN_ERROR(self, text, what, s)                                                     \
    G_STMT_START                                                                          \
    {                                                                                     \
        GQuark dom_;                                                                      \
        gint code_;                                                                       \
        const dxvnpu_status_t st_ = (s);                                                  \
        dxvn::status_error(st_, &dom_, &code_);                                           \
        DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, dom_, code_,                            \
                         g_strdup_printf("%s: %s", text, dxvn::status_str(st_)),          \
                         g_strdup_printf("%s failed status=%d", what, static_cast<int>(st_))); \
    }                                                                                     \
    G_STMT_END

/* handle_frame gave up: the device made no progress for kDrainStallMs; what names the call */
#define DXVN_STALL_ERROR(self, what)                                                       \
    DXS_ELEMENT_POST(self, GST_MESSAGE_ERROR, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_FAILED, \
                     g_strdup("DEEPX device stopped responding"),                          \
                     g_strdup_printf("%s: no progress waited=%" G_GINT64_FORMAT "ms", what,  \
                                     dxvn::kDrainStallMs))
