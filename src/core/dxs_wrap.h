#pragma once
#include <gst/gst.h>
#include <dxstream/dxs_export.h>

G_BEGIN_DECLS

#define DXS_VIDEORAW_MEDIA_TYPE "application/x-dxvideoraw"
#define DXS_VIDEORAW_CAPS_STR                 \
    DXS_VIDEORAW_MEDIA_TYPE ", "              \
    "width=(int)[1,2147483647], "             \
    "height=(int)[1,2147483647], "            \
    "framerate=(fraction)[0/1,2147483647/1]"

#define DXS_WRAPPED_EVENT "application/x-dx-wrapped-event"
#define DXS_WRAPPED_EVENT_UPSTREAM "application/x-dx-wrapped-event-upstream"

/* wrap functions take ownership of inner */
GstEvent *dxs_event_wrap(gint stream_id, GstEvent *inner) DXS_NOEXCEPT;
GstEvent *dxs_event_wrap_upstream(gint stream_id, GstEvent *inner) DXS_NOEXCEPT;
gboolean dxs_event_is_wrapped(GstEvent *e) DXS_NOEXCEPT;
/* also accepts the legacy CUSTOM_UPSTREAM + DXS_WRAPPED_EVENT form */
gboolean dxs_event_is_wrapped_upstream(GstEvent *e) DXS_NOEXCEPT;
/* consumes outer, returns inner (transfer full) or NULL */
GstEvent *dxs_event_unwrap(GstEvent *outer, gint *stream_id) DXS_NOEXCEPT;

/* "<prefix><n>" with n in [0, G_MAXINT], or -1 */
gint dxs_name_index(const gchar *name, const char *prefix) DXS_NOEXCEPT;
gint dxs_pad_index(GstPad *pad, const char *prefix) DXS_NOEXCEPT;
/* one frame at the caps framerate, 0 if unknown */
GstClockTime dxs_caps_frame_duration(const GstCaps *caps) DXS_NOEXCEPT;
gboolean dxs_caps_is_videoraw(const GstCaps *caps) DXS_NOEXCEPT;

G_END_DECLS
