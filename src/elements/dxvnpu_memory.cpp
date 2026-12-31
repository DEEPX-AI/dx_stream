#include "dxvnpu_memory.h"
#include "dxs_vnpu_memory.h"
#include "dxvnpu_common.h"

GST_DEBUG_CATEGORY_STATIC(dxvnpumem_debug);
#define GST_CAT_DEFAULT dxvnpumem_debug

GstDebugCategory *dxvn_debug_category() noexcept
{
    static gsize done = 0;
    if (g_once_init_enter(&done)) {
        GST_DEBUG_CATEGORY_INIT(dxvnpumem_debug, "dxs-vnpumem", 0,
                                "DX-Stream vnpu device frames and buffers");
        g_once_init_leave(&done, 1);
    }
    return dxvnpumem_debug;
}

struct DxvnPipelineOwner {
    gint refs;
    dxvnpu_pipeline_t pl;
};

namespace {
/* public layout first, so the core plugin can read it as DxsVnpuMemory */
struct VnMemory {
    DxsVnpuMemory pub;
    DxvnPipelineOwner *owner;
};
struct DxVnpuAllocator {
    GstAllocator parent;
};
struct DxVnpuAllocatorClass {
    GstAllocatorClass parent_class;
};
} // namespace

G_DEFINE_TYPE(DxVnpuAllocator, dxvnpu_allocator, GST_TYPE_ALLOCATOR)

DxvnPipelineOwner *dxvn_owner_new(dxvnpu_pipeline_t pl) noexcept
{
    return new DxvnPipelineOwner{ 1, pl };
}

guint dxvn_owner_frames(DxvnPipelineOwner *o) noexcept
{
    return o ? static_cast<guint>(g_atomic_int_get(&o->refs) - 1) : 0;
}

void dxvn_owner_unref(DxvnPipelineOwner *o) noexcept
{
    if (!o || !g_atomic_int_dec_and_test(&o->refs))
        return;
    dxvnpu_pipeline_destroy(&o->pl);
    GST_DEBUG("pipeline destroyed reason='last device frame released'");
    delete o;
}

static GstMemory *alloc_unsupported(GstAllocator *, gsize, GstAllocationParams *) noexcept
{
    GST_WARNING("alloc refused reason='device frames are only created by dxvnpudec'");
    return nullptr;
}

static void mem_free(GstAllocator *, GstMemory *mem) noexcept
{
    auto *vm = reinterpret_cast<VnMemory *>(mem);
    DxsVnpuMemory *m = &vm->pub;
    auto h = static_cast<dxvnpu_buffer_t>(m->handle);
    dxvnpu_status_t s = DXVNPU_OK;
    /* returns any reference a relay did not consume; a failed release keeps the handle */
    for (int i = 0; h && i < 3; i++)
        s = dxvnpu_buffer_release(&h);
    if (h)
        GST_WARNING("frame release failed handle=%p reason='%s'", m->handle, dxvn::status_str(s));
    GST_LOG("frame released handle=%p relays-unused=%d", m->handle, m->relays);
    dxvn_owner_unref(vm->owner);
    g_slice_free(VnMemory, vm);
}

static gpointer mem_map(GstMemory *mem, gsize, GstMapFlags) noexcept
{
    GST_WARNING("map refused memory=%p type=%s reason='no host mapping, use system-memory caps "
                "for pixel access'", mem, DXS_VNPU_MEMORY_TYPE);
    return nullptr;
}

static void mem_unmap(GstMemory *) noexcept {}

static GstMemory *mem_share(GstMemory *, gssize, gssize) noexcept
{
    return nullptr;
}

static void dxvnpu_allocator_class_init(DxVnpuAllocatorClass *klass)
{
    GST_ALLOCATOR_CLASS(klass)->alloc = alloc_unsupported;
    GST_ALLOCATOR_CLASS(klass)->free = mem_free;
}

static void dxvnpu_allocator_init(DxVnpuAllocator *self)
{
    GstAllocator *a = GST_ALLOCATOR(self);
    a->mem_type = DXS_VNPU_MEMORY_TYPE;
    a->mem_map = mem_map;
    a->mem_unmap = mem_unmap;
    a->mem_share = mem_share;
    GST_OBJECT_FLAG_SET(self, GST_ALLOCATOR_FLAG_CUSTOM_ALLOC);
}

static GstAllocator *allocator() noexcept
{
    static GstAllocator *a = [] {
        dxvn_debug_category();
        auto *al = static_cast<GstAllocator *>(g_object_new(dxvnpu_allocator_get_type(), nullptr));
        gst_object_ref_sink(al);
        GST_OBJECT_FLAG_SET(al, GST_OBJECT_FLAG_MAY_BE_LEAKED);
        return al;
    }();
    return a;
}

GstMemory *dxvn_memory_wrap(dxvnpu_buffer_t handle, const dxvnpu_frame_info_t &fi,
                            gint32 device, DxvnPipelineOwner *owner, guint relays) noexcept
{
    auto *vm = g_slice_new0(VnMemory);
    DxsVnpuMemory *m = &vm->pub;
    const gsize size = static_cast<gsize>(fi.stride) * fi.slice_height * 3 / 2;
    gst_memory_init(GST_MEMORY_CAST(m), GST_MEMORY_FLAG_NOT_MAPPABLE, allocator(), nullptr,
                    size, 0, 0, size);
    m->handle = handle;
    m->width = fi.width;
    m->height = fi.height;
    m->stride = fi.stride;
    m->slice_height = fi.slice_height;
    m->format = fi.format;
    m->device = device;
    m->relays = static_cast<gint>(relays);
    if (owner)
        g_atomic_int_inc(&owner->refs);
    vm->owner = owner;
    return GST_MEMORY_CAST(m);
}
