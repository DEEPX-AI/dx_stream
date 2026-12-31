#include <gst/gst.h>
#include "dxs_dirs.h"
#include "dxinputselector/gstdxinputselector.h"
#include "dxinfer/gstdxinfer.h"
#include "dxoutputselector/gstdxoutputselector.h"
#include "dxtracker/gstdxtracker.h"
#include "dxgather/gstdxgather.h"
#include "dxmsgconv/gstdxmsgconv.h"
#include "dxmsgbroker/gstdxmsgbroker.h"
#include "dxosd/gstdxosd.h"
#include "dxscale/gstdxscale.h"
#include "dxconvert/gstdxconvert.h"
#include "dxs_module.h"
#include "vnpu_codec.h"
#include <dxstream/dxs_c_api.h>

/* dxvnpudec/dxvnpuenc come from the vnpu module (needs libdxvnpu). The registry rescans this
 * plugin when the module, libdxvnpu (ld.so.cache) or the vnpu device nodes change. */
static void register_vnpu_codecs(GstPlugin *plugin) noexcept
{
    static const char *env[] = {"DXS_MODULE_PATH", "LD_LIBRARY_PATH", nullptr};
    static const char *dirs[] = {DXS_MODULE_DIR, "/etc", nullptr};
    static const char *names[] = {"dxs-vnpu." G_MODULE_SUFFIX, "libdxvnpu.so.0", "ld.so.cache",
                                  nullptr};
    gst_plugin_add_dependency(plugin, env, dirs, names, GST_PLUGIN_DEPENDENCY_FLAG_NONE);
    static const char *dev_dirs[] = {DXS_VNPU_DEV_DIR, nullptr};
    static const char *dev_names[] = {DXS_VNPU_DEV_PREFIX, nullptr};
    gst_plugin_add_dependency(plugin, nullptr, dev_dirs, dev_names,
                              GST_PLUGIN_DEPENDENCY_FLAG_FILE_NAME_IS_PREFIX);
    const dxs_module_info_t *mi = dxs_module_load(nullptr, "vnpu", nullptr);
    if (mi && mi->elements && !mi->elements(plugin))
        GST_WARNING("vnpu codec registration failed");
}

static gboolean plugin_init(GstPlugin *plugin) noexcept
{
    static const struct {
        const char *name;
        GType (*type)(void);
    } elements[] = {
        {"dxinputselector", gst_dxinputselector_get_type},
        {"dxinfer", gst_dxinfer_get_type},
        {"dxoutputselector", gst_dxoutputselector_get_type},
        {"dxtracker", gst_dxtracker_get_type},
        {"dxgather", gst_dxgather_get_type},
        {"dxmsgconv", gst_dxmsgconv_get_type},
        {"dxmsgbroker", gst_dxmsgbroker_get_type},
        {"dxosd", gst_dxosd_get_type},
        {"dxscale", gst_dxscale_get_type},
        {"dxconvert", gst_dxconvert_get_type},
    };
    /* list the library categories in --gst-debug-help */
    dxs_module_debug_init();
    (void)dxs_frame_meta_api_get_type();
    for (const auto &e : elements)
        if (!gst_element_register(plugin, e.name, GST_RANK_NONE, e.type()))
            return FALSE;
    register_vnpu_codecs(plugin);
    return TRUE;
}

GST_PLUGIN_DEFINE(GST_VERSION_MAJOR, GST_VERSION_MINOR, dxstream,
                  "DEEPX DX-Stream core elements", plugin_init, VERSION,
                  "Proprietary", PACKAGE, "https://deepx.ai")
