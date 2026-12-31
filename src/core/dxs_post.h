#pragma once
#include <gst/gst.h>

/* GST_ELEMENT_ERROR / GST_ELEMENT_WARNING for a domain and code known only at run time. Like
 * those macros it logs the text and the debug at WARNING for the element in the caller's
 * category, then posts. Takes text and debug (g_malloc'd, may be NULL). */
#define DXS_ELEMENT_POST(el, type, domain, code, text, debug)                                     \
    G_STMT_START                                                                                  \
    {                                                                                             \
        gchar *dxs_txt_ = (text), *dxs_dbg_ = (debug);                                            \
        const gboolean dxs_err_ = (type) == GST_MESSAGE_ERROR;                                    \
        if (dxs_txt_ && dxs_err_)                                                                 \
            GST_WARNING_OBJECT(el, "error: %s", dxs_txt_);                                        \
        else if (dxs_txt_)                                                                        \
            GST_WARNING_OBJECT(el, "warning: %s", dxs_txt_);                                      \
        if (dxs_dbg_ && dxs_err_)                                                                 \
            GST_WARNING_OBJECT(el, "error: %s", dxs_dbg_);                                        \
        else if (dxs_dbg_)                                                                        \
            GST_WARNING_OBJECT(el, "warning: %s", dxs_dbg_);                                      \
        gst_element_message_full(GST_ELEMENT(el), (type), (domain), (code), dxs_txt_, dxs_dbg_,   \
                                 __FILE__, GST_FUNCTION, __LINE__);                               \
    }                                                                                             \
    G_STMT_END
