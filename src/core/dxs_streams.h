#pragma once
#include <unordered_map>
#include <gst/video/video.h>

namespace dxs {

/* Per-stream video info from CAPS (stream 0) and wrapped CAPS events. Not thread-safe. */
class StreamInfo {
public:
    /* Does not take ownership. True when a stream's info was set; false with *oom set
     * when storing it ran out of memory. */
    bool on_event(GstEvent *ev, bool *oom = nullptr) noexcept;
    const GstVideoInfo *get(guint sid) const noexcept;
    void clear() noexcept { map_.clear(); }

private:
    std::unordered_map<guint, GstVideoInfo> map_;
};

} // namespace dxs
