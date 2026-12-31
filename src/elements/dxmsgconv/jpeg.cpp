#include "jpeg.h"

/* jpegenc codes RGB input as an RGB (Adobe, 4:4:4) JPEG that GStreamer 1.20 jpegdec
 * cannot decode to RGB; give it JFIF-style full-range BT.601 I420 instead. */
static GstBuffer *to_i420(GstBuffer *buf, const GstVideoInfo *in, GstVideoInfo *out)
{
    gst_video_info_set_format(out, GST_VIDEO_FORMAT_I420, GST_VIDEO_INFO_WIDTH(in),
                              GST_VIDEO_INFO_HEIGHT(in));
    out->fps_n = in->fps_n;
    out->fps_d = in->fps_d;
    out->interlace_mode = in->interlace_mode;
    out->colorimetry.range = GST_VIDEO_COLOR_RANGE_0_255;
    out->colorimetry.matrix = GST_VIDEO_COLOR_MATRIX_BT601;
    GstVideoConverter *c = gst_video_converter_new(const_cast<GstVideoInfo *>(in), out, nullptr);
    if (!c)
        return nullptr;
    GstBuffer *dst = gst_buffer_new_allocate(nullptr, GST_VIDEO_INFO_SIZE(out), nullptr);
    GstVideoFrame s, d;
    gboolean ok = gst_video_frame_map(&s, const_cast<GstVideoInfo *>(in), buf, GST_MAP_READ);
    if (ok && !(ok = gst_video_frame_map(&d, out, dst, GST_MAP_WRITE)))
        gst_video_frame_unmap(&s);
    if (ok) {
        gst_video_converter_frame(c, &s, &d);
        gst_video_frame_unmap(&d);
        gst_video_frame_unmap(&s);
    }
    gst_video_converter_free(c);
    if (!ok)
        gst_clear_buffer(&dst);
    return dst;
}

gchar *dxs_jpeg_encode_b64(GstBuffer *buf, const GstVideoInfo *info, GError **err)
{
    GstVideoInfo yuv;
    GstBuffer *conv = nullptr;
    if (GST_VIDEO_INFO_IS_RGB(info)) {
        if (!(conv = to_i420(buf, info, &yuv))) {
            g_set_error(err, GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "RGB to I420 conversion failed");
            return nullptr;
        }
        buf = conv;
        info = &yuv;
    }
    GstCaps *caps = gst_video_info_to_caps(const_cast<GstVideoInfo *>(info));
    GstSample *in = gst_sample_new(buf, caps, nullptr, nullptr);
    gst_caps_unref(caps);
    if (conv)
        gst_buffer_unref(conv);
    GstCaps *to = gst_caps_new_empty_simple("image/jpeg");
    GstSample *out = gst_video_convert_sample(in, to, GST_SECOND, err);
    gst_caps_unref(to);
    gst_sample_unref(in);
    if (!out)
        return nullptr;
    gchar *b64 = nullptr;
    GstBuffer *jpg = gst_sample_get_buffer(out);
    GstMapInfo m;
    if (jpg && gst_buffer_map(jpg, &m, GST_MAP_READ)) {
        b64 = g_base64_encode(m.data, m.size);
        gst_buffer_unmap(jpg, &m);
    }
    gst_sample_unref(out);
    return b64;
}
