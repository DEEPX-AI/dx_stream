#include "builtin_conv.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

struct Ctx {
    std::string out;
    std::string error;
};

void put_str(std::string &o, const char *s)
{
    o += '"';
    for (; *s; s++) {
        unsigned char c = static_cast<unsigned char>(*s);
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\b': o += "\\b"; break;
        case '\f': o += "\\f"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                o += buf;
            } else {
                o += static_cast<char>(c);
            }
        }
    }
    o += '"';
}

/* json-glib style: shortest round-trip double, always with a fraction */
void put_num(std::string &o, float f)
{
    double d = f;
    if (!std::isfinite(d)) {
        o += "null";
        return;
    }
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_dtostr(buf, sizeof buf, d);
    o += buf;
    if (!std::strpbrk(buf, ".eEn"))
        o += ".0";
}

void put_key(std::string &o, const char *k)
{
    put_str(o, k);
    o += ':';
}

void put_box(std::string &o, const dxs_rect_t &r)
{
    put_key(o, "box");
    o += "{\"startX\":";
    put_num(o, r.x1);
    o += ",\"startY\":";
    put_num(o, r.y1);
    o += ",\"endX\":";
    put_num(o, r.x2);
    o += ",\"endY\":";
    put_num(o, r.y2);
    o += '}';
}

void put_floats(std::string &o, const float *v, uint32_t n)
{
    o += '[';
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            o += ',';
        put_num(o, v[i]);
    }
    o += ']';
}

/* ,"attributes":[{inference_id,label,score,name}...] in order; nothing when there are none */
template <typename T, typename GetN, typename Get>
void put_attrs(std::string &o, const T *x, GetN get_n, Get get)
{
    const uint32_t n = get_n(x);
    if (!n)
        return;
    o += ",\"attributes\":[";
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = 0;
        int32_t label = DXS_LABEL_NONE;
        float score = 0;
        const char *name = nullptr;
        get(x, i, &id, &label, &score, &name);
        o += i ? ",{\"inference_id\":" : "{\"inference_id\":";
        o += std::to_string(id);
        o += ",\"label\":";
        o += std::to_string(label);
        o += ",\"score\":";
        put_num(o, score);
        o += ",\"name\":";
        put_str(o, name ? name : "");
        o += '}';
    }
    o += ']';
}

void put_object(std::string &o, const dxs_object_t *obj)
{
    if (obj->label == DXS_LABEL_NONE) {
        o += "{}";
        return;
    }
    o += "{\"object\":{\"label_id\":";
    o += std::to_string(obj->label);
    o += ",\"track_id\":";
    o += obj->track_id == DXS_TRACK_ID_NONE ? std::string("-1") : std::to_string(obj->track_id);
    o += ",\"inference_id\":";
    o += std::to_string(obj->inference_id);
    o += ",\"confidence\":";
    put_num(o, obj->confidence);
    o += ',';
    put_key(o, "name");
    const char *name = dxs_object_get_label_name(obj);
    put_str(o, name ? name : "");
    o += ',';
    put_box(o, obj->box);
    put_attrs(o, obj, dxs_object_get_num_attributes, dxs_object_get_attribute);
    uint32_t n_feat = 0;
    const float *feat = dxs_object_get_feature_at(obj, 0, nullptr, &n_feat);
    if (feat) {
        o += ",\"body_feature\":";
        put_floats(o, feat, n_feat);
    }
    uint32_t n_kpts = 0;
    const dxs_point_t *kpts = dxs_object_get_keypoints(obj, &n_kpts);
    if (kpts && n_kpts) {
        o += ",\"pose\":{\"keypoints\":[";
        for (uint32_t i = 0; i < n_kpts; i++) {
            o += i ? ",{\"kx\":" : "{\"kx\":";
            put_num(o, kpts[i].x);
            o += ",\"ky\":";
            put_num(o, kpts[i].y);
            o += ",\"ks\":";
            put_num(o, kpts[i].score);
            o += '}';
        }
        o += "]}";
    }
    if (obj->flags & DXS_OBJECT_FLAG_PREDICTED)
        o += ",\"predicted\":true";
    o += "}}";
}

/* ,"captureTime":"YYYY-MM-DDTHH:MM:SS.mmmZ" (UTC, ms truncated) */
void put_capture_time(std::string &o, uint64_t unix_ns)
{
    GDateTime *dt = g_date_time_new_from_unix_utc(static_cast<gint64>(unix_ns / 1000000000u));
    if (!dt)
        return;
    gchar *s = g_date_time_format(dt, "%Y-%m-%dT%H:%M:%S");
    g_date_time_unref(dt);
    if (!s)
        return;
    char ms[8];
    std::snprintf(ms, sizeof ms, ".%03uZ", static_cast<unsigned>(unix_ns / 1000000u % 1000u));
    o += ",\"captureTime\":\"";
    o += s;
    o += ms;
    o += '"';
    g_free(s);
}

int create(const char *, void **ctx) noexcept
{
    try {
        *ctx = new Ctx;
        return 0;
    } catch (...) {
        return -1;
    }
}

int process(void *ctx, const dxs_msg_input_t *in, const char **out, size_t *out_len) noexcept
{
    auto *c = static_cast<Ctx *>(ctx);
    try {
        std::string &o = c->out;
        o.clear();
        o += "{\"streamId\":";
        o += std::to_string(in->stream_id);
        o += ",\"seqId\":";
        o += std::to_string(in->seq_id);
        o += ",\"width\":";
        o += std::to_string(in->width);
        o += ",\"height\":";
        o += std::to_string(in->height);
        if (in->frame_jpeg_b64) {
            o += ",\"frameData\":";
            put_str(o, in->frame_jpeg_b64);
        }
        o += ",\"objects\":[";
        uint32_t n = in->frame ? dxs_frame_get_num_objects(in->frame) : 0;
        for (uint32_t i = 0; i < n; i++) {
            if (i)
                o += ',';
            put_object(o, dxs_frame_get_object(in->frame, i));
        }
        o += ']';
        if (in->frame)
            put_attrs(o, in->frame, dxs_frame_get_num_attributes, dxs_frame_get_attribute);
        if (in->source_id) {
            o += ",\"sourceId\":";
            put_str(o, in->source_id);
        }
        if (in->ref_ts_ns != UINT64_MAX)
            put_capture_time(o, in->ref_ts_ns);
        o += '}';
        *out = o.c_str();
        *out_len = o.size();
        return 0;
    } catch (...) {
        c->error = "out of memory";
        return -1;
    }
}

void destroy(void *ctx) noexcept
{
    delete static_cast<Ctx *>(ctx);
}

const char *last_error(void *ctx) noexcept
{
    return ctx ? static_cast<Ctx *>(ctx)->error.c_str() : "out of memory";
}

const dxs_msgconv_t conv = { sizeof(dxs_msgconv_t), create, process, destroy, last_error };

} // namespace

const dxs_msgconv_t *dxs_builtin_msgconv(void)
{
    return &conv;
}
