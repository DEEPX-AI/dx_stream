#pragma once
#include <glib.h>
#include <stdint.h>
#include <dxstream/dxs_export.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DXS_MODULE_ABI 9u
#define DXS_MODULE_ENTRY "dxs_module_entry"

struct _GstPlugin;

/* what dxs_module_info_t.ops points to; callers check it before casting ops */
typedef enum {
    DXS_OPS_NONE = 0,
    DXS_OPS_INFER = 1,  /* dxs_infer_ops_t */
    DXS_OPS_BROKER = 2, /* dxs_broker_ops_t */
} dxs_ops_kind_t;

typedef struct {
    uint32_t abi;
    const char *name;
    uint32_t ops_kind; /* dxs_ops_kind_t */
    const void *ops;   /* backend function table of ops_kind (NULL: none) */
    const void *pre; /* dxs_preprocess_ops_t, NULL: none */
    /* registers GStreamer elements from the core plugin's plugin_init (NULL: none) */
    gboolean (*elements)(struct _GstPlugin *plugin);
} dxs_module_info_t;

/* The entry registers the module's debug category "dxs-<name>" and logs only there, against
 * the log target the element passes (NULL: lines without an object). Modules cannot post to
 * the bus, so they log WARNING at most and leave ERROR to the element. */
typedef const dxs_module_info_t *(*dxs_module_entry_fn)(void);

/* in the GST_LIBRARY_ERROR_INIT message when the module exists but a library it imports does not */
#define DXS_MODULE_DEP_MISSING "a library it needs is missing"

/* Opens dir/dxs-<name>.so (dir NULL: $DXS_MODULE_PATH, else DXS_MODULE_DIR).
 * Success and failure are cached per path. Errors: GST_RESOURCE_ERROR_NOT_FOUND when the
 * file does not exist, else GST_LIBRARY_ERROR_INIT (message has DXS_MODULE_DEP_MISSING when
 * an imported library is missing). */
const dxs_module_info_t *dxs_module_load(const char *dir, const char *name,
                                         GError **err) DXS_NOEXCEPT;

/* Registers the "dxs-module" debug category; dxs_module_load does it too. */
void dxs_module_debug_init(void) DXS_NOEXCEPT;

#ifdef __cplusplus
}
#endif
