#include "vnpu_codec.h"
#include "dxvnpudec/gstdxvnpudec.h"
#include "dxvnpuenc/gstdxvnpuenc.h"

namespace {

/* outrank software codecs only when a device node exists; runs inside the core plugin's
 * plugin_init, so no libdxvnpu call here */
GstRank codec_rank() noexcept
{
    GDir *dir = g_dir_open(DXS_VNPU_DEV_DIR, 0, nullptr);
    if (!dir)
        return GST_RANK_NONE;
    bool found = false;
    for (const char *n; !found && (n = g_dir_read_name(dir));)
        found = g_str_has_prefix(n, DXS_VNPU_DEV_PREFIX);
    g_dir_close(dir);
    return found ? static_cast<GstRank>(GST_RANK_PRIMARY + 1) : GST_RANK_NONE;
}

} // namespace

gboolean dxs_vnpu_codec_register(GstPlugin *plugin) noexcept
{
    const GstRank rank = codec_rank();
    return gst_element_register(plugin, "dxvnpudec", rank, gst_dxvnpudec_get_type()) &&
           gst_element_register(plugin, "dxvnpuenc", rank, gst_dxvnpuenc_get_type());
}
