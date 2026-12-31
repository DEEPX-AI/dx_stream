#pragma once
#include <stddef.h>
#include <stdint.h>
#include <dxstream/dxs_c_api.h>

#ifdef __cplusplus
extern "C" {
#endif

/* User message converter for dxmsgconv (library-file-path), loaded at READY.
 * create: once; config_json is the config-file-path content or "{}". 0 = success.
 * process: once per frame picked by message-interval. *out must stay valid until the next
 *   process or destroy; dxmsgconv copies it. Nonzero or *out == NULL sends nothing.
 * dxs_msg_input_t only grows at the end: read a field only when struct_size covers it, e.g.
 *   in->struct_size >= offsetof(dxs_msg_input_t, source_id) + sizeof in->source_id.
 * struct_size: ABI contract in dxs_types.h; a 4.0 .so keeps working on later 4.x hosts. */

typedef struct {
    uint32_t struct_size;
    uint32_t stream_id;
    uint64_t seq_id;
    uint32_t width, height;
    const dxs_frame_t *frame;
    const char *frame_jpeg_b64; /* NULL unless include-frame and encoding succeeded */
    /* since 4.0 */
    uint64_t pts;       /* buffer PTS in ns, UINT64_MAX (GST_CLOCK_TIME_NONE) if none */
    uint64_t ref_ts_ns; /* capture time in ns since 1970-01-01 UTC from the buffer's reference
                         * timestamp (timestamp/x-ntp first, else timestamp/x-unix), UINT64_MAX if none */
    const char *source_id; /* dxs_frame_get_source_id(frame): NULL if unset, valid during process */
} dxs_msg_input_t;

typedef struct {
    uint32_t struct_size; /* sizeof(dxs_msgconv_t) */
    int (*create)(const char *config_json, void **ctx);
    int (*process)(void *ctx, const dxs_msg_input_t *in, const char **out, size_t *out_len);
    void (*destroy)(void *ctx);
    const char *(*last_error)(void *ctx);
} dxs_msgconv_t;

typedef const dxs_msgconv_t *(*dxs_msgconv_entry_fn)(void);

DXS_PLUGIN_EXPORT const dxs_msgconv_t *dxs_msgconv_entry(void);

#ifdef __cplusplus
}
#endif
