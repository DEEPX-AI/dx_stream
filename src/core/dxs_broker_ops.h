#pragma once
#include <stddef.h>
#include <stdint.h>
#include "dxs_status.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Message broker backend ABI (dxs_module_info_t.ops). C only; GstObject appears only as the
 * opaque log target: lines are logged for it until disconnect returns (a module may ref it). */

struct _GstObject;

typedef struct dxs_broker dxs_broker_t;

typedef struct {
    /* conn_info "host:port"; config_path may be NULL. DXS_OK: connected. DXS_ERR_AGAIN: the
     * broker is not reachable yet (msg says why); *h is set and the module keeps connecting in
     * the background; until it is connected send returns AGAIN or fails. Any other status: *h untouched, msg
     * says why (DXS_ERR_INVALID: conn_info or config refused). */
    int (*connect)(const char *conn_info, const char *config_path, const char *topic,
                   struct _GstObject *log, dxs_broker_t **h, char msg[DXS_MSG_LEN]);
    /* DXS_OK: sent. DXS_ERR_AGAIN: the broker is not reachable, the module keeps the message
     * and delivers it once connected (msg says why). DXS_ERR_FULL: the queue of kept messages
     * is full, the message is lost. Any other status: the message is lost.
     * key: message key (Kafka partitioning), may be NULL; brokers without keys ignore it. */
    int (*send)(dxs_broker_t *h, const void *data, size_t len, const char *key,
                char msg[DXS_MSG_LEN]);
    void (*disconnect)(dxs_broker_t *h);
    /* waits for queued messages (EOS); NULL: nothing is queued */
    int (*flush)(dxs_broker_t *h, int timeout_ms, char msg[DXS_MSG_LEN]);
    /* messages send took (DXS_OK, DXS_ERR_AGAIN) and later could not deliver, since connect.
     * Any thread while h is open. NULL: a taken message is never lost */
    uint64_t (*lost)(dxs_broker_t *h);
    /* stop: waits up to timeout_ms for queued messages, then gives up the rest and counts it
     * in lost; afterwards only lost and disconnect are called. NULL: nothing is queued */
    void (*shutdown)(dxs_broker_t *h, int timeout_ms);
} dxs_broker_ops_t;

#ifdef __cplusplus
}
#endif
