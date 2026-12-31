#include "dxs_streams.h"
#include "dxs_wrap.h"
#include <new>

namespace dxs {

static bool parse(GstEvent *ev, GstVideoInfo *info)
{
    GstCaps *caps;
    gst_event_parse_caps(ev, &caps);
    if (dxs_caps_is_videoraw(caps))
        return false;
    return gst_video_info_from_caps(info, caps);
}

bool StreamInfo::on_event(GstEvent *ev, bool *oom) noexcept
{
    GstVideoInfo info;
    if (oom)
        *oom = false;
    try {
        if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
            if (!parse(ev, &info))
                return false;
            map_[0] = info;
            return true;
        }
        if (!dxs_event_is_wrapped(ev))
            return false;
        gint sid = 0;
        GstEvent *inner = dxs_event_unwrap(gst_event_ref(ev), &sid);
        if (!inner)
            return false;
        bool ok = GST_EVENT_TYPE(inner) == GST_EVENT_CAPS && sid >= 0 && parse(inner, &info);
        gst_event_unref(inner);
        if (ok)
            map_[static_cast<guint>(sid)] = info;
        return ok;
    } catch (const std::bad_alloc &) {
        if (oom)
            *oom = true;
        return false;
    }
}

const GstVideoInfo *StreamInfo::get(guint sid) const noexcept
{
    auto it = map_.find(sid);
    return it == map_.end() ? nullptr : &it->second;
}

} // namespace dxs
