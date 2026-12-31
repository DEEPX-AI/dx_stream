#pragma once
#include <string>

namespace dxs {

/* "k=v, k=v" in GstStructure field syntax -> JSON object. NULL or "" -> "{}". */
bool params_to_json(const char *params, std::string &json, std::string &err);

}
