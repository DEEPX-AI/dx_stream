#include "pp_loader.h"
#include "dxs_dirs.h"
#include <gmodule.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <vector>
#include "dxs_reloc.h"
#include "dxs_status.h"

#ifndef DXPP_MODULE_DIR
#error "DXPP_MODULE_DIR must be defined"
#endif
/* meson names shared modules lib<name>.so on Linux, <name>.dll with MSVC */
#ifdef G_OS_WIN32
#define DXPP_FORM_PREFIX "dxpp_"
#else
#define DXPP_FORM_PREFIX "libdxpp_"
#endif

namespace dxs {
namespace {

using std::runtime_error;
using std::string;

struct pp_error : runtime_error {
    int st;
    pp_error(int s, const string &m) : runtime_error(m), st(s) {}
};

bool is_bare(const string &s)
{
#ifdef G_OS_WIN32
    return s.find_first_of("/\\") == string::npos;
#else
    return s.find('/') == string::npos;
#endif
}

string list_modules(const string &dir)
{
    std::vector<string> names;
    if (GDir *d = g_dir_open(dir.c_str(), 0, nullptr)) {
        while (const char *n = g_dir_read_name(d))
            if (g_str_has_prefix(n, DXPP_FORM_PREFIX) && g_str_has_suffix(n, "." G_MODULE_SUFFIX))
                names.push_back(n);
        g_dir_close(d);
    }
    std::sort(names.begin(), names.end());
    string s;
    for (const string &n : names)
        s += (s.empty() ? "" : ", ") + n;
    return s.empty() ? "none" : s;
}

/* 4.0.0 layouts: each ends with a pointer, and fields are only appended after it */
constexpr size_t kPostprocMin = offsetof(dxpp_postproc_t, last_error) + sizeof(void *);
constexpr size_t kResultMin = offsetof(dxpp_result_view_t, extra) + sizeof(void *);
constexpr size_t kObjectMin = offsetof(dxpp_object_view_t, extra) + sizeof(void *);

/* empty if a .so struct of struct_size got can be read as T, else why not */
template <class T> string bad_size(uint32_t got, size_t min)
{
    if (got >= min && got <= sizeof(T))
        return string();
    return "struct_size " + std::to_string(got) + ", expected " + std::to_string(sizeof(T)) +
           " (oldest accepted " + std::to_string(min) + ")";
}

/* the .so's prefix of p, fields it does not know zeroed */
template <class T> T widen(const void *p, uint32_t size)
{
    T t{};
    std::memcpy(&t, p, std::min<size_t>(size, sizeof t));
    t.struct_size = sizeof t;
    return t;
}

/* objects have the stride of the .so's object struct_size */
const dxpp_object_view_t *object_at(const dxpp_result_view_t *r, uint32_t i)
{
    return reinterpret_cast<const dxpp_object_view_t *>(
        reinterpret_cast<const char *>(r->objects) + size_t(i) * r->objects[0].struct_size);
}

string check_map(const dxpp_map_view_t &m, bool mask)
{
    bool kind = mask ? m.kind == DXPP_MAP_MASK
                     : (m.kind == DXPP_MAP_SEG || m.kind == DXPP_MAP_DEPTH);
    uint32_t elem = m.kind == DXPP_MAP_DEPTH ? 4 : 1;
    if (!kind || !m.w || !m.h || !m.data || m.stride < m.w * elem)
        return "bad kind, size, data or stride";
    return string();
}

}

string pp_dir()
{
    const char *e = g_getenv("DXPP_MODULE_PATH");
#ifdef G_OS_WIN32
    static const string dir = dxs_reloc_dir("dxpp", DXPP_MODULE_DIR);
    return e && *e ? e : dir;
#else
    return e && *e ? e : DXPP_MODULE_DIR;
#endif
}

string pp_resolve(const string &library)
{
    if (!is_bare(library))
        return library;
    string name = library;
#ifdef G_OS_WIN32
    /* Linux names stay portable: libdxpp_x.so -> dxpp_x.dll */
    if (g_str_has_suffix(name.c_str(), ".so")) {
        name.replace(name.size() - 3, 3, ".dll");
        if (g_str_has_prefix(name.c_str(), "lib"))
            name.erase(0, 3);
    }
#endif
    gchar *p = g_build_filename(pp_dir().c_str(), name.c_str(), nullptr);
    string s = p;
    g_free(p);
    return s;
}

std::unique_ptr<Postproc> Postproc::open(const string &library, const string &params,
                                         const dxpp_model_view_t &mi, string &err,
                                         int *st) noexcept
{
    int code = DXS_ERR_FAILED;
    try {
        if (library.empty())
            throw pp_error(DXS_ERR_INVALID, "postprocess-params needs library-file-path");
        const string path = pp_resolve(library);
        if (!g_file_test(path.c_str(), G_FILE_TEST_EXISTS))
            throw pp_error(DXS_ERR_NOT_FOUND,
                           path + " not found" +
                               (is_bare(library) ? "; postprocess libraries in " + pp_dir() +
                                                       ": " + list_modules(pp_dir())
                                                 : string()));
        std::unique_ptr<Postproc> pp(new Postproc);
        pp->lib_ = g_module_open(path.c_str(), G_MODULE_BIND_LOCAL);
        if (!pp->lib_)
            throw runtime_error("cannot open " + path + ": " + g_module_error());
        gpointer sym = nullptr;
        if (!g_module_symbol(pp->lib_, "dxpp_postproc_entry", &sym) || !sym)
            throw runtime_error(path + " has no dxpp_postproc_entry; rebuild it against "
                                       "dxpp_postproc.h");
        const dxpp_postproc_t *e = reinterpret_cast<dxpp_postproc_entry_fn>(sym)();
        const string bad = bad_size<dxpp_postproc_t>(e ? e->struct_size : 0, kPostprocMin);
        if (!bad.empty())
            throw runtime_error(path + ": invalid dxpp_postproc_t: " + bad +
                                "; rebuild it against dxpp_postproc.h");
        const dxpp_postproc_t p = widen<dxpp_postproc_t>(e, e->struct_size);
        if (!p.create || !p.process || !p.destroy || !p.last_error)
            throw runtime_error(path + ": dxpp_postproc_t has NULL callbacks");
        pp->p_ = p;
        void *ctx = nullptr;
        if (p.create(&mi, params.empty() ? "{}" : params.c_str(), &ctx) != 0 || !ctx) {
            const char *m = ctx ? p.last_error(ctx) : nullptr;
            string why = string("postprocess create failed: ") + (m && *m ? m : "unknown error");
            if (ctx)
                p.destroy(ctx);
            throw pp_error(DXS_ERR_INVALID, why);
        }
        pp->ctx_ = ctx;
        err.clear();
        return pp;
    } catch (const std::exception &e) {
        if (const pp_error *pe = dynamic_cast<const pp_error *>(&e))
            code = pe->st;
        try {
            err = e.what();
        } catch (...) {
        }
    }
    if (st)
        *st = code;
    return nullptr;
}

Postproc::~Postproc()
{
    if (ctx_)
        p_.destroy(ctx_);
    if (lib_)
        g_module_close(lib_);
}

const dxpp_result_view_t *Postproc::process(const dxpp_tensor_view_t *in, uint32_t n,
                                            string &err, bool &fatal) noexcept
{
    fatal = false;
    try {
        const dxpp_result_view_t *r = nullptr;
        if (p_.process(ctx_, in, n, &r) != 0 || !r) {
            const char *m = p_.last_error(ctx_);
            err = m && *m ? m : "postprocess failed";
            return nullptr;
        }
        err = pp_validate(r, &fatal);
        if (fatal)
            err += "; rebuild it against dxpp_postproc.h";
        if (!err.empty())
            return nullptr;
        res_ = widen<dxpp_result_view_t>(r, r->struct_size);
        objs_.resize(r->n_objects);
        for (uint32_t i = 0; i < r->n_objects; i++)
            objs_[i] = widen<dxpp_object_view_t>(object_at(r, i), r->objects[0].struct_size);
        res_.objects = r->n_objects ? objs_.data() : nullptr;
        return &res_;
    } catch (...) {
        return nullptr;
    }
}

string pp_validate(const dxpp_result_view_t *r, bool *fatal)
{
    bool dummy;
    bool &f = fatal ? *fatal : dummy;
    string bad = bad_size<dxpp_result_view_t>(r->struct_size, kResultMin);
    if ((f = !bad.empty()))
        return "result " + bad;
    const dxpp_result_view_t rv = widen<dxpp_result_view_t>(r, r->struct_size);
    r = &rv;
    if ((r->n_objects && !r->objects) || (r->n_cls && (!r->cls_label || !r->cls_score)) ||
        (r->n_feat && !r->feat) || (r->n_maps && !r->maps) || (r->n_labels && !r->labels) ||
        (r->extra_size && !r->extra))
        return "result has a count without data";
    /* the stride, so it is checked before any other object is read */
    const uint32_t size = r->n_objects ? r->objects[0].struct_size : 0;
    if (r->n_objects && (f = !(bad = bad_size<dxpp_object_view_t>(size, kObjectMin)).empty()))
        return "result object 0: " + bad;
    for (uint32_t i = 0; i < r->n_objects; i++) {
        const dxpp_object_view_t *raw = object_at(r, i);
        if ((f = raw->struct_size != size))
            return "result object " + std::to_string(i) + ": struct_size " +
                   std::to_string(raw->struct_size) + ", object 0 has " + std::to_string(size);
        const dxpp_object_view_t o = widen<dxpp_object_view_t>(raw, size);
        string e;
        if ((o.n_kpts && !o.kpts) || (o.n_feat && !o.feat) || (o.extra_size && !o.extra))
            e = "count without data";
        else if (o.mask)
            e = check_map(*o.mask, true);
        if (!e.empty())
            return "result object " + std::to_string(i) + ": " + e;
    }
    for (uint32_t i = 0; i < r->n_maps; i++) {
        string e = check_map(r->maps[i], false);
        if (!e.empty())
            return "result map " + std::to_string(i) + ": " + e;
    }
    for (uint32_t i = 0; i < r->n_labels; i++)
        if (!r->labels[i])
            return "result label " + std::to_string(i) + " is NULL";
    return string();
}

}
