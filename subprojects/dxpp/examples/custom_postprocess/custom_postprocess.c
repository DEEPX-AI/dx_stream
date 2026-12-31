/* SPDX-License-Identifier: MIT */
/* Sample custom postprocessor (dxpp_postproc.h): one object in the middle of the model input
 * and one classification, whatever the outputs hold.
 * config_json: {"fail":true} makes process fail, "fail_create" makes create fail.
 * SAMPLE_SIZE / SAMPLE_RESULT_SIZE override struct_size of the entry / result (tests). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dxpp/dxpp_postproc.h>

#ifndef SAMPLE_SIZE
#define SAMPLE_SIZE sizeof(dxpp_postproc_t)
#endif
#ifndef SAMPLE_RESULT_SIZE
#define SAMPLE_RESULT_SIZE sizeof(dxpp_result_view_t)
#endif

typedef struct {
    int fail;
    dxpp_object_view_t obj;
    int32_t cls_label;
    float cls_score;
    dxpp_result_view_t res;
    char err[128];
} sample_t;

static const char *const labels[] = { "zero", "one" };

static int sample_create(const dxpp_model_view_t *m, const char *config_json, void **ctx)
{
    sample_t *s = calloc(1, sizeof *s);
    if (!s)
        return -1;
    *ctx = s;
    if (strstr(config_json, "fail_create")) {
        snprintf(s->err, sizeof s->err, "sample: create failed on request");
        return -1;
    }
    float w = (float)m->in_w, h = (float)m->in_h;
    s->fail = strstr(config_json, "\"fail\":true") != NULL;
    s->obj.struct_size = sizeof s->obj;
    s->obj.box = (dxpp_rect_t){ w / 4, h / 4, 3 * w / 4, 3 * h / 4 };
    s->obj.score = 0.9f;
    s->obj.label = 1;
    s->cls_label = 1;
    s->cls_score = 0.5f;
    s->res.struct_size = SAMPLE_RESULT_SIZE;
    s->res.n_objects = 1;
    s->res.objects = &s->obj;
    s->res.n_cls = 1;
    s->res.cls_label = &s->cls_label;
    s->res.cls_score = &s->cls_score;
    s->res.n_labels = 2;
    s->res.labels = labels;
    return 0;
}

static int sample_process(void *ctx, const dxpp_tensor_view_t *in, uint32_t n,
                          const dxpp_result_view_t **out)
{
    sample_t *s = ctx;
    (void)in;
    (void)n;
    if (s->fail) {
        snprintf(s->err, sizeof s->err, "sample: fail requested");
        return -1;
    }
    *out = &s->res;
    return 0;
}

static void sample_destroy(void *ctx)
{
    free(ctx);
}

static const char *sample_last_error(void *ctx)
{
    return ((sample_t *)ctx)->err;
}

static const dxpp_postproc_t sample = {
    SAMPLE_SIZE, sample_create, sample_process, sample_destroy, sample_last_error,
};

DXPP_EXPORT const dxpp_postproc_t *dxpp_postproc_entry(void)
{
    return &sample;
}
