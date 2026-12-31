#include "dxs_msg_meta.h"

GType dxs_msg_meta_api_get_type(void)
{
    static GType type;
    static const gchar *tags[] = { NULL };
    if (g_once_init_enter(&type)) {
        GType t = gst_meta_api_type_register(DXS_MSG_META_API_NAME, tags);
        g_once_init_leave(&type, t);
    }
    return type;
}

static gboolean msg_meta_init(GstMeta *meta, gpointer, GstBuffer *) noexcept
{
    reinterpret_cast<DxsMsgMeta *>(meta)->data = nullptr;
    reinterpret_cast<DxsMsgMeta *>(meta)->key = nullptr;
    return TRUE;
}

static void msg_meta_free(GstMeta *meta, GstBuffer *) noexcept
{
    auto *m = reinterpret_cast<DxsMsgMeta *>(meta);
    if (m->data)
        g_bytes_unref(m->data);
    m->data = nullptr;
    g_clear_pointer(&m->key, g_free);
}

static gboolean msg_meta_transform(GstBuffer *dst, GstMeta *meta, GstBuffer *, GQuark,
                                   gpointer) noexcept
{
    auto *m = reinterpret_cast<DxsMsgMeta *>(meta);
    return m->data && dxs_buffer_add_msg_meta(dst, m->data, g_strdup(m->key)) != nullptr;
}

static const GstMetaInfo *msg_meta_info(void)
{
    static const GstMetaInfo *info;
    if (g_once_init_enter(&info)) {
        const GstMetaInfo *i = gst_meta_register(DXS_MSG_META_API_TYPE, "DxsMsgMeta",
                                                 sizeof(DxsMsgMeta), msg_meta_init,
                                                 msg_meta_free, msg_meta_transform);
        g_once_init_leave(&info, i);
    }
    return info;
}

DxsMsgMeta *dxs_buffer_add_msg_meta(GstBuffer *buf, GBytes *data, gchar *key)
{
    if (!data || !gst_buffer_is_writable(buf)) {
        g_free(key);
        g_return_val_if_fail(data != nullptr, nullptr);
        g_return_val_if_fail(gst_buffer_is_writable(buf), nullptr);
    }
    DxsMsgMeta *m = dxs_buffer_get_msg_meta(buf);
    if (!m)
        m = reinterpret_cast<DxsMsgMeta *>(gst_buffer_add_meta(buf, msg_meta_info(), nullptr));
    if (!m) {
        g_free(key);
        return nullptr;
    }
    g_free(m->key);
    m->key = key;
    g_bytes_ref(data);
    if (m->data)
        g_bytes_unref(m->data);
    m->data = data;
    return m;
}
