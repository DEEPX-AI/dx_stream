#pragma once
#include <fstream>
#include <string>

namespace dxs {

/* Broker config file (v1 format): `key = value` lines, `[section]` headers, `#` comment lines.
 * An unquoted value ends at an inline comment (whitespace then `#`); a value starting with `"`
 * is everything up to the next `"`, kept literally, and only a comment may follow it.
 * Calls fn(section, key, value, why) per key; fn returns false with `why` to refuse it.
 * False with err "<path>: ..." or "<path>:<line>: <why>" when the file is unreadable, a line is
 * malformed or fn refuses a key; reading stops there. */
template <class F>
bool kv_config_read(const char *path, F &&fn, std::string &err)
{
    std::ifstream in(path);
    if (!in) {
        err = std::string(path) + ": cannot read";
        return false;
    }
    const char *ws = " \t\r\n";
    auto trim = [ws](std::string &s) {
        s.erase(0, s.find_first_not_of(ws));
        s.erase(s.find_last_not_of(ws) + 1);
    };
    /* drops an inline comment: `#` after whitespace */
    auto uncomment = [&trim](std::string &s) {
        for (size_t i = 1; i < s.size(); i++) {
            if (s[i] == '#' && (s[i - 1] == ' ' || s[i - 1] == '\t')) {
                s.erase(i);
                break;
            }
        }
        trim(s);
    };
    std::string line, section, why;
    for (int n = 1; std::getline(in, line); n++) {
        trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        size_t eq = line.find('=');
        std::string raw = line.substr(0, eq), key = raw, value;
        trim(raw);
        uncomment(key);
        const bool no_eq = eq == std::string::npos || key != raw; /* or only in a comment */
        if (no_eq && key.size() >= 2 && key.front() == '[' && key.back() == ']') {
            section = key.substr(1, key.size() - 2);
            trim(section);
            continue;
        }
        if (no_eq || key.empty()) {
            why = "expected 'key = value' or '[section]'";
        } else {
            value = line.substr(eq + 1);
            std::string quoted = value;
            trim(quoted);
            if (!quoted.empty() && quoted[0] == '"') {
                value = quoted;
                size_t close = value.find('"', 1);
                if (close == std::string::npos) {
                    why = "unterminated quote";
                } else {
                    std::string rest = value.substr(close + 1);
                    trim(rest);
                    if (!rest.empty() && rest[0] != '#')
                        why = "text after the closing quote";
                    value = value.substr(1, close - 1);
                }
            } else {
                uncomment(value);
            }
        }
        if (why.empty() && !fn(section, key, value, why) && why.empty())
            why = "key '" + key + "' refused";
        if (!why.empty()) {
            err = std::string(path) + ":" + std::to_string(n) + ": " + why;
            return false;
        }
    }
    return true;
}

} // namespace dxs
