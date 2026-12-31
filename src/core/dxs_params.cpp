#include "dxs_params.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <gst/gst.h>

namespace dxs {
namespace {

void put_string(std::string &o, const char *s)
{
    o += '"';
    for (; *s; s++) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c == '"' || c == '\\') {
            o += '\\';
            o += *s;
        } else if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else {
            o += *s;
        }
    }
    o += '"';
}

bool put_double(std::string &o, double d)
{
    if (!std::isfinite(d))
        return false;
    char b[G_ASCII_DTOSTR_BUF_SIZE];
    for (int prec = 1; prec <= 17; prec++) {
        char fmt[8];
        std::snprintf(fmt, sizeof fmt, "%%.%dg", prec);
        g_ascii_formatd(b, sizeof b, fmt, d);
        if (g_ascii_strtod(b, nullptr) == d)
            break;
    }
    o += b;
    if (!std::strpbrk(b, ".eE"))
        o += ".0";
    return true;
}

bool put_value(std::string &o, const GValue *v)
{
    GType t = G_VALUE_TYPE(v);
    if (t == G_TYPE_INT) o += std::to_string(g_value_get_int(v));
    else if (t == G_TYPE_UINT) o += std::to_string(g_value_get_uint(v));
    else if (t == G_TYPE_INT64) o += std::to_string(g_value_get_int64(v));
    else if (t == G_TYPE_UINT64) o += std::to_string(g_value_get_uint64(v));
    else if (t == G_TYPE_DOUBLE) return put_double(o, g_value_get_double(v));
    else if (t == G_TYPE_FLOAT) return put_double(o, g_value_get_float(v));
    else if (t == G_TYPE_BOOLEAN) o += g_value_get_boolean(v) ? "true" : "false";
    else if (t == G_TYPE_STRING) put_string(o, g_value_get_string(v) ? g_value_get_string(v) : "");
    else if (t == GST_TYPE_ARRAY || t == GST_TYPE_LIST) {
        bool arr = t == GST_TYPE_ARRAY;
        guint n = arr ? gst_value_array_get_size(v) : gst_value_list_get_size(v);
        o += '[';
        for (guint i = 0; i < n; i++) {
            if (i)
                o += ',';
            if (!put_value(o, arr ? gst_value_array_get_value(v, i) : gst_value_list_get_value(v, i)))
                return false;
        }
        o += ']';
    } else {
        return false;
    }
    return true;
}

}

bool params_to_json(const char *params, std::string &json, std::string &err)
{
    json = "{}";
    err.clear();
    if (!params || !*params)
        return true;
    std::string desc = std::string("p, ") + params;
    GstStructure *s = gst_structure_from_string(desc.c_str(), nullptr);
    if (!s) {
        err = std::string("cannot parse postprocess-params '") + params +
              "' (expected key=value, key=value)";
        return false;
    }
    std::string o = "{";
    for (gint i = 0; i < gst_structure_n_fields(s); i++) {
        const char *k = gst_structure_nth_field_name(s, i);
        if (i)
            o += ',';
        put_string(o, k);
        o += ':';
        if (!put_value(o, gst_structure_get_value(s, k))) {
            err = std::string("postprocess-params: unsupported value of '") + k + "'";
            gst_structure_free(s);
            return false;
        }
    }
    gst_structure_free(s);
    json = o + "}";
    return true;
}

}
