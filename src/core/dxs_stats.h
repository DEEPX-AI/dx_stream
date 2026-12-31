#pragma once
#include <gst/gst.h>
#include <atomic>
#include <cstddef>

namespace dxs {

/* Counters behind an element's read-only "stats" property (docs/source/docs/Elements/03_02_DxInfer.md, Statistics).
 * names[i] is the field of counter i; every field is a guint64. */
template <size_t N> class Stats {
public:
    explicit Stats(const char *const (&names)[N]) : names_(names) {}
    /* returns the value before the add */
    guint64 add(size_t i, guint64 n = 1) { return v_[i].fetch_add(n, std::memory_order_relaxed); }
    void sub(size_t i, guint64 n = 1) { v_[i].fetch_sub(n, std::memory_order_relaxed); }
    void set(size_t i, guint64 n) { v_[i].store(n, std::memory_order_relaxed); }
    guint64 get(size_t i) const { return v_[i].load(std::memory_order_relaxed); }
    void reset()
    {
        for (auto &c : v_)
            c.store(0, std::memory_order_relaxed);
    }
    GstStructure *snapshot(const char *name) const
    {
        GstStructure *s = gst_structure_new_empty(name);
        for (size_t i = 0; i < N; i++)
            gst_structure_set(s, names_[i], G_TYPE_UINT64, get(i), nullptr);
        return s;
    }
    /* one DEBUG line with every field, for the stop summary */
    void log(GstDebugCategory *cat, GObject *obj, const char *name) const
    {
        if (gst_debug_category_get_threshold(cat) < GST_LEVEL_DEBUG)
            return;
        GstStructure *s = snapshot(name);
        gchar *str = gst_structure_to_string(s);
        GST_CAT_DEBUG_OBJECT(cat, obj, "stats %s", str);
        g_free(str);
        gst_structure_free(s);
    }

private:
    const char *const (&names_)[N];
    std::atomic<guint64> v_[N]{};
};

inline GParamSpec *stats_param_spec()
{
    return g_param_spec_boxed("stats", "Statistics",
                              "Counters of the current run (guint64 fields), reset at READY->PAUSED",
                              GST_TYPE_STRUCTURE,
                              static_cast<GParamFlags>(G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));
}

} // namespace dxs
