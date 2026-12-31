#pragma once
#if defined(_WIN32)
#  if defined(DXS_BUILDING)
#    define DXS_API __declspec(dllexport)
#  else
#    define DXS_API __declspec(dllimport)
#  endif
#else
#  define DXS_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
#  define DXS_NOEXCEPT noexcept
#else
#  define DXS_NOEXCEPT
#endif

/* entry symbol of a user .so (dxs_preproc_entry, dxs_msgconv_entry) */
#if defined(_WIN32)
#  define DXS_PLUGIN_EXPORT __declspec(dllexport)
#else
#  define DXS_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif
