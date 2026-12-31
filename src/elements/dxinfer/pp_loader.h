#pragma once
#include <memory>
#include <string>
#include <vector>
#include <dxpp/dxpp_postproc.h>

struct _GModule;

namespace dxs {

/* dir of the dxpp postprocess libraries: $DXPP_MODULE_PATH, else the install dir */
std::string pp_dir();
/* a bare file name is looked up in pp_dir(); a path is used as is */
std::string pp_resolve(const std::string &library);
/* empty if the result is consistent, else why not; *fatal: a struct_size the host cannot read
   (older than 4.0.0 or newer than this host) */
std::string pp_validate(const dxpp_result_view_t *r, bool *fatal = nullptr);

/* a dlopened postprocess .so and its context */
class Postproc {
public:
    /* on failure st (if given) is a dxs_status_t: NOT_FOUND no file, FAILED not a usable
       library, INVALID bad settings */
    static std::unique_ptr<Postproc> open(const std::string &library, const std::string &params,
                                          const dxpp_model_view_t &mi, std::string &err,
                                          int *st = nullptr) noexcept;
    Postproc(const Postproc &) = delete;
    Postproc &operator=(const Postproc &) = delete;
    ~Postproc();
    /* the result in this host's layout: fields the .so does not know are zero */
    const dxpp_result_view_t *process(const dxpp_tensor_view_t *in, uint32_t n,
                                     std::string &err, bool &fatal) noexcept;

private:
    Postproc() = default;
    _GModule *lib_ = nullptr;
    dxpp_postproc_t p_{};
    void *ctx_ = nullptr;
    dxpp_result_view_t res_{};
    std::vector<dxpp_object_view_t> objs_;
};

}
