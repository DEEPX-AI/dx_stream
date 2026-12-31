#include "dxs_module.h"
#include "dxs_dirs.h"
#include "dxs_reloc.h"
#include <gmodule.h>
#include <gst/gst.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#ifdef G_OS_WIN32
#include <windows.h>
#endif

GST_DEBUG_CATEGORY_STATIC(dxs_module_debug);
#define GST_CAT_DEFAULT dxs_module_debug

namespace {

struct GErrorFree {
    void operator()(GError *e) const noexcept { g_error_free(e); }
};

struct CacheEntry {
    const dxs_module_info_t *info = nullptr;
    std::unique_ptr<GError, GErrorFree> error;
};

/* the module exists but the loader could not open it: is a library it imports missing? */
bool dep_missing(const std::string &path, const char *reason)
{
#ifdef G_OS_WIN32
    (void)reason;
    // the loader message is localized: ask the loader again for the error code
    wchar_t *w = reinterpret_cast<wchar_t *>(g_utf8_to_utf16(path.c_str(), -1, nullptr, nullptr, nullptr));
    HMODULE h = w ? LoadLibraryW(w) : nullptr;
    const DWORD code = GetLastError();
    g_free(w);
    if (h) {
        FreeLibrary(h);
        return false;
    }
    return code == ERROR_MOD_NOT_FOUND;
#else
    // dlerror names the file that failed first: another file than the module is one it needs
    return reason && !g_str_has_prefix(reason, path.c_str());
#endif
}

CacheEntry open_module(const std::string &path)
{
    CacheEntry e;
    if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS)) {
        e.error.reset(g_error_new(GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND,
                                  "cannot open %s: no such file", path.c_str()));
        return e;
    }
    GModule *mod = g_module_open(path.c_str(), G_MODULE_BIND_LOCAL);
    if (!mod) {
        const std::string reason = g_module_error() ? g_module_error() : "";
        e.error.reset(g_error_new(GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_INIT, "cannot open %s: %s%s",
                                  path.c_str(), dep_missing(path, reason.c_str()) ? DXS_MODULE_DEP_MISSING ": " : "",
                                  reason.c_str()));
        return e;
    }
    gpointer sym = nullptr;
    if (!g_module_symbol(mod, DXS_MODULE_ENTRY, &sym) || !sym) {
        e.error.reset(g_error_new(GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_INIT,
                                  "%s: missing entry %s", path.c_str(), DXS_MODULE_ENTRY));
        g_module_close(mod);
        return e;
    }
    auto entry = reinterpret_cast<dxs_module_entry_fn>(sym);
    const dxs_module_info_t *info = entry();
    if (!info || info->abi != DXS_MODULE_ABI) {
        e.error.reset(g_error_new(GST_LIBRARY_ERROR, GST_LIBRARY_ERROR_INIT,
                                  "%s: abi mismatch %u, expected %u", path.c_str(),
                                  info ? info->abi : 0u, DXS_MODULE_ABI));
        g_module_close(mod);
        return e;
    }
    g_module_make_resident(mod);
    GST_INFO("loaded %s module %s", info->name ? info->name : "?", path.c_str());
    e.info = info;
    return e;
}

const char *module_dir()
{
    const char *env = g_getenv("DXS_MODULE_PATH");
#ifdef G_OS_WIN32
    static const std::string dir = dxs_reloc_dir("modules", DXS_MODULE_DIR);
    return env && *env ? env : dir.c_str();
#else
    return env && *env ? env : DXS_MODULE_DIR;
#endif
}

std::mutex cache_lock;
// never destroyed: modules stay resident and may be looked up during process exit
auto *cache = new std::unordered_map<std::string, CacheEntry>();

} // namespace

void dxs_module_debug_init(void) noexcept
{
    static gsize once;
    if (g_once_init_enter(&once)) {
        GST_DEBUG_CATEGORY_INIT(dxs_module_debug, "dxs-module", 0, "DX-Stream backend modules");
        g_once_init_leave(&once, 1);
    }
}

const dxs_module_info_t *dxs_module_load(const char *dir, const char *name, GError **err) noexcept
{
    g_return_val_if_fail(name != nullptr, nullptr);
    dxs_module_debug_init();
    char *file = g_strdup_printf("dxs-%s." G_MODULE_SUFFIX, name);
    char *p = g_build_filename(dir ? dir : module_dir(), file, NULL);
    const std::string path = p;
    g_free(p);
    g_free(file);

    const CacheEntry *e;
    {
        std::lock_guard<std::mutex> lock(cache_lock);
        auto it = cache->find(path);
        if (it == cache->end()) {
            GST_DEBUG("opening %s", path.c_str());
            it = cache->emplace(path, open_module(path)).first;
        }
        e = &it->second;
    }
    if (e->error) {
        GST_DEBUG("module %s not available: %s", name, e->error->message);
        g_propagate_error(err, g_error_copy(e->error.get()));
    }
    return e->info;
}
