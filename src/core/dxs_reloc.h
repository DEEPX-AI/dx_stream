#pragma once
#include <glib.h>
#include <string>

#ifdef G_OS_WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

/* <dir of the DLL holding this code>\..\<sub> if that dir exists (relocatable install),
 * else built_in */
static inline std::string dxs_reloc_dir(const char *sub, const char *built_in)
{
    HMODULE h = nullptr;
    wchar_t w[MAX_PATH];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&dxs_reloc_dir), &h) &&
        GetModuleFileNameW(h, w, MAX_PATH) < MAX_PATH) {
        gchar *file = g_utf16_to_utf8(reinterpret_cast<const gunichar2 *>(w), -1, nullptr,
                                      nullptr, nullptr);
        gchar *dir = file ? g_path_get_dirname(file) : nullptr;
        gchar *cand = dir ? g_build_filename(dir, "..", sub, nullptr) : nullptr;
        std::string r = cand && g_file_test(cand, G_FILE_TEST_IS_DIR) ? cand : built_in;
        g_free(cand);
        g_free(dir);
        g_free(file);
        return r;
    }
    return built_in;
}
#endif
