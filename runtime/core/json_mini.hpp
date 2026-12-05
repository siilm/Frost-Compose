#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace fc::json {

inline std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

inline std::string quote(std::string_view s) {
    return "\"" + escape(s) + "\"";
}

inline std::string hex_u64(uint64_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return quote(buf);
}

struct RpcRequest {
    std::string id_raw = "null"; // Raw JSON literal for id (number, string, or null)
    std::string method;
    std::string params_raw = "{}";
};

namespace detail {

inline void skip_ws(std::string_view s, size_t& i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) {
        ++i;
    }
}

inline bool parse_string(std::string_view s, size_t& i, std::string& out) {
    out.clear();
    if (i >= s.size() || s[i] != '\"') return false;
    ++i;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\"') return true;
        if (c == '\\') {
            if (i >= s.size()) return false;
            char esc = s[i++];
            switch (esc) {
                case '\"': out.push_back('\"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

inline bool skip_value(std::string_view s, size_t& i, std::string& raw_out) {
    skip_ws(s, i);
    if (i >= s.size()) return false;
    const size_t start = i;
    const char c = s[i];
    if (c == '\"') {
        std::string tmp;
        if (!parse_string(s, i, tmp)) return false;
        raw_out = std::string(s.substr(start, i - start));
        return true;
    }
    if (c == '{' || c == '[') {
        const char open = c;
        const char close = (c == '{') ? '}' : ']';
        int depth = 0;
        bool in_str = false;
        while (i < s.size()) {
            char ch = s[i++];
            if (in_str) {
                if (ch == '\\' && i < s.size()) {
                    ++i;
                } else if (ch == '\"') {
                    in_str = false;
                }
            } else {
                if (ch == '\"') {
                    in_str = true;
                } else if (ch == open) {
                    ++depth;
                } else if (ch == close) {
                    --depth;
                    if (depth == 0) {
                        raw_out = std::string(s.substr(start, i - start));
                        return true;
                    }
                }
            }
        }
        return false;
    }

    // Primitive (number, true, false, null)
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' &&
           !std::isspace(static_cast<unsigned char>(s[i]))) {
        ++i;
    }
    if (i == start) return false;
    raw_out = std::string(s.substr(start, i - start));
    return true;
}

} // namespace detail

inline bool parse_rpc_request(std::string_view payload, RpcRequest& out) {
    out = RpcRequest{};
    size_t i = 0;
    detail::skip_ws(payload, i);
    if (i >= payload.size() || payload[i] != '{') return false;
    ++i;

    bool has_method = false;
    while (i < payload.size()) {
        detail::skip_ws(payload, i);
        if (i < payload.size() && payload[i] == '}') {
            ++i;
            break;
        }
        std::string key;
        if (!detail::parse_string(payload, i, key)) return false;
        detail::skip_ws(payload, i);
        if (i >= payload.size() || payload[i] != ':') return false;
        ++i;

        std::string val_raw;
        if (!detail::skip_value(payload, i, val_raw)) return false;

        if (key == "method") {
            size_t mi = 0;
            if (!detail::parse_string(val_raw, mi, out.method)) return false;
            has_method = !out.method.empty();
        } else if (key == "id") {
            out.id_raw = val_raw;
        } else if (key == "params") {
            out.params_raw = val_raw;
        }

        detail::skip_ws(payload, i);
        if (i < payload.size() && payload[i] == ',') {
            ++i;
        } else if (i < payload.size() && payload[i] == '}') {
            ++i;
            break;
        } else {
            return false;
        }
    }
    return has_method;
}

inline bool extract_raw_param(std::string_view params_json, std::string_view key_name, std::string& out_raw) {
    size_t i = 0;
    detail::skip_ws(params_json, i);
    if (i >= params_json.size() || params_json[i] != '{') return false;
    ++i;
    while (i < params_json.size()) {
        detail::skip_ws(params_json, i);
        if (i < params_json.size() && params_json[i] == '}') return false;
        std::string key;
        if (!detail::parse_string(params_json, i, key)) return false;
        detail::skip_ws(params_json, i);
        if (i >= params_json.size() || params_json[i] != ':') return false;
        ++i;
        std::string val_raw;
        if (!detail::skip_value(params_json, i, val_raw)) return false;
        if (key == key_name) {
            out_raw = std::move(val_raw);
            return true;
        }
        detail::skip_ws(params_json, i);
        if (i < params_json.size() && params_json[i] == ',') {
            ++i;
        } else {
            break;
        }
    }
    return false;
}

inline bool extract_string_param(std::string_view params_json, std::string_view key_name, std::string& out_val) {
    std::string raw;
    if (!extract_raw_param(params_json, key_name, raw)) return false;
    size_t vi = 0;
    return detail::parse_string(raw, vi, out_val);
}

inline bool extract_bool_param(std::string_view params_json, std::string_view key_name, bool& out_val) {
    std::string raw;
    if (!extract_raw_param(params_json, key_name, raw)) return false;
    if (raw == "true")  { out_val = true; return true; }
    if (raw == "false") { out_val = false; return true; }
    return false;
}

inline bool extract_double_param(std::string_view params_json, std::string_view key_name, double& out_val) {
    std::string raw;
    if (!extract_raw_param(params_json, key_name, raw)) return false;
    char* end = nullptr;
    const double v = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || *end != '\0') return false;
    out_val = v;
    return true;
}

inline std::string make_rpc_ok(std::string_view id_raw, std::string_view result_json) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(id_raw) +
           ",\"result\":" + std::string(result_json) + "}";
}

inline std::string make_rpc_error(std::string_view id_raw, int code, std::string_view message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::string(id_raw) +
           ",\"error\":{\"code\":" + std::to_string(code) +
           ",\"message\":" + quote(message) + "}}";
}

} // namespace fc::json
