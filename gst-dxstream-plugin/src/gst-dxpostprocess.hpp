/*
 * Copyright (C) 2018- DEEPX Ltd.
 * All rights reserved.
 *
 * This software is the property of DEEPX and is provided exclusively to customers
 * who are supplied with DEEPX NPU (Neural Processing Unit).
 * Unauthorized sharing or usage is strictly prohibited by law.
 */

#ifndef GST_DXPOSTPROCESS_H
#define GST_DXPOSTPROCESS_H

#include "dxcommon.hpp"
#include "./../metadata/gst-dxframemeta.hpp"
#include "./../metadata/gst-dxobjectmeta.hpp"
#include <gst/base/gstbasetransform.h>
#include <gst/gst.h>

G_BEGIN_DECLS

#define GST_TYPE_DXPOSTPROCESS (gst_dxpostprocess_get_type())
G_DECLARE_FINAL_TYPE(GstDxPostprocess, gst_dxpostprocess, GST, DXPOSTPROCESS,
                     GstBaseTransform)

struct _GstDxPostprocess {
    GstBaseTransform _parent_instance;

    gchar *_config_file_path;
    gchar *_library_file_path;
    gchar *_function_name;

    gboolean _secondary_mode;
    guint _infer_id;

    guint _frame_count_for_fps;
    double _acc_fps;

    void *_library_handle;
    void (*_postproc_function)(GstBuffer *, std::vector<dxs::DXTensor>, DXFrameMeta *,
                               DXObjectMeta *);
};

G_END_DECLS

#endif // GST_DXPOSTPROCESS_H