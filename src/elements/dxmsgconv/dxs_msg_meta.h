#pragma once
#include <gst/gst.h>

G_BEGIN_DECLS

/* Serialized message produced by dxmsgconv, consumed by dxmsgbroker. */
#define DXS_MSG_META_API_NAME "DxsMsgMetaAPI"

typedef struct {
    GstMeta meta;
    GBytes *data;
    gchar *key; /* Kafka message key: source ID, else stream_id in decimal; may be NULL */
} DxsMsgMeta;

GType dxs_msg_meta_api_get_type(void);
#define DXS_MSG_META_API_TYPE (dxs_msg_meta_api_get_type())

/* Takes a new reference on data and ownership of key (g_free'd, may be NULL). Internal on purpose:
 * only dxmsgconv writes it and only dxmsgbroker reads it. */
DxsMsgMeta *dxs_buffer_add_msg_meta(GstBuffer *buf, GBytes *data, gchar *key);

static inline DxsMsgMeta *dxs_buffer_get_msg_meta(GstBuffer *buf)
{
    return (DxsMsgMeta *)gst_buffer_get_meta(buf, DXS_MSG_META_API_TYPE);
}

G_END_DECLS
