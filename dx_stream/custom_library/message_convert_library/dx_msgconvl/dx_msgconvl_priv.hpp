/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#ifndef __DX_MSGCONVL_PRIV_H__
#define __DX_MSGCONVL_PRIV_H__

#include "gstdxstream/gst-dxmsgmeta.hpp"
#include <vector>
#include <string>

// private property from config file
struct _DxMsgContextPriv {
    guint _customId;
    std::vector<std::string> _object_include_list;

};
using DxMsgContextPriv = _DxMsgContextPriv;

DxMsgContextPriv *dxcontext_create_contextPriv(void);
void dxcontext_delete_contextPriv(DxMsgContextPriv *contextPriv);

bool dxcontext_parse_json_config(const gchar *file,
                                 DxMsgContextPriv *contextPriv);

gchar *dxpayload_convert_to_json(DxMsgContext *context,
                                 GstDxMsgMetaInfo *meta_info);

#endif /* __DX_MSGCONVL_PRIV_H__ */