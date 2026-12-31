#pragma once
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include "dxs_status.h"

/* No-response judgement of the inference backend contract (dxs_infer_ops.h), one per device.
 * Latency: request put on the device -> its result. X = 10 s before the device's first result,
 * then max(1 s, 5 x the longest of the last DXS_HANG_RING latencies). The backend checks every
 * DXS_HANG_TICK_MS: a device whose oldest request is older than X is hung for good.
 * Tests only, undocumented: env DXS_TEST_HANG_X_MS, read at init, replaces both 10 s and 1 s. */

#define DXS_HANG_TICK_MS 100
#define DXS_HANG_RING 64

typedef struct {
    gint64 lat[DXS_HANG_RING]; /* us */
    guint n, next;
    gint64 first, floor; /* us */
    gboolean hung;
} dxs_hang_t;

static inline void dxs_hang_init(dxs_hang_t *d)
{
    const char *e = g_getenv("DXS_TEST_HANG_X_MS");
    const gint64 t = e ? g_ascii_strtoll(e, NULL, 10) * G_TIME_SPAN_MILLISECOND : 0;
    memset(d, 0, sizeof *d);
    d->first = t > 0 ? t : 10 * G_TIME_SPAN_SECOND;
    d->floor = t > 0 ? t : G_TIME_SPAN_SECOND;
}

static inline void dxs_hang_done(dxs_hang_t *d, gint64 t_put, gint64 now)
{
    d->lat[d->next] = now - t_put;
    d->next = (d->next + 1) % DXS_HANG_RING;
    if (d->n < DXS_HANG_RING)
        d->n++;
}

/* us */
static inline gint64 dxs_hang_x(const dxs_hang_t *d)
{
    gint64 m = 0;
    if (!d->n)
        return d->first;
    for (guint i = 0; i < d->n; i++)
        m = MAX(m, d->lat[i]);
    return MAX(d->floor, 5 * m);
}

/* oldest: t_put of the device's oldest request on it, 0 none. TRUE: it just became hung, msg
 * says "<mod>: device <id> did not respond for <ms> ms (limit <ms> ms)" */
static inline gboolean dxs_hang_check(dxs_hang_t *d, gint64 oldest, gint64 now, const char *mod,
                                      int id, char msg[DXS_MSG_LEN])
{
    const gint64 x = dxs_hang_x(d);
    if (d->hung || !oldest || now - oldest <= x)
        return FALSE;
    d->hung = TRUE;
    snprintf(msg, DXS_MSG_LEN, "%s: device %d did not respond for %lld ms (limit %lld ms)", mod,
             id, (long long)((now - oldest) / 1000), (long long)(x / 1000));
    return TRUE;
}
