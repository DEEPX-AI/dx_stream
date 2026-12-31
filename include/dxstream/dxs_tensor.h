#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <dxstream/dxs_export.h>
#include <dxstream/dxs_types.h>
#include <dxstream/dxs_object.h>
#include <dxstream/dxs_frame.h>

G_BEGIN_DECLS

typedef struct dxs_tensor dxs_tensor_t;

DXS_API bool dxs_frame_add_tensor(dxs_frame_t *f, uint32_t inference_id, const char *name,
                                  uint32_t dtype, const uint32_t *dims, uint32_t rank,
                                  const void *data, size_t size) DXS_NOEXCEPT;
DXS_API uint32_t dxs_frame_get_num_tensors(const dxs_frame_t *f,
                                           uint32_t inference_id) DXS_NOEXCEPT;
DXS_API const dxs_tensor_t *dxs_frame_get_tensor(const dxs_frame_t *f, uint32_t inference_id,
                                                 uint32_t i) DXS_NOEXCEPT;

DXS_API bool dxs_object_add_tensor(dxs_object_t *o, uint32_t inference_id, const char *name,
                                   uint32_t dtype, const uint32_t *dims, uint32_t rank,
                                   const void *data, size_t size) DXS_NOEXCEPT;
DXS_API uint32_t dxs_object_get_num_tensors(const dxs_object_t *o,
                                            uint32_t inference_id) DXS_NOEXCEPT;
DXS_API const dxs_tensor_t *dxs_object_get_tensor(const dxs_object_t *o, uint32_t inference_id,
                                                  uint32_t i) DXS_NOEXCEPT;

DXS_API const char *dxs_tensor_get_name(const dxs_tensor_t *t) DXS_NOEXCEPT;
DXS_API uint32_t dxs_tensor_get_dtype(const dxs_tensor_t *t) DXS_NOEXCEPT;
DXS_API const uint32_t *dxs_tensor_get_dims(const dxs_tensor_t *t, uint32_t *rank) DXS_NOEXCEPT;
DXS_API const void *dxs_tensor_get_data(const dxs_tensor_t *t, size_t *size) DXS_NOEXCEPT;

G_END_DECLS
