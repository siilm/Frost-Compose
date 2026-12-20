#include "core/mod_state.hpp"
#include "core/json_mini.hpp"
#include "core/mod_audit.hpp"

#include <windows.h>
#include "core/install_root.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fc::state {

namespace {

namespace fs = std::filesystem;

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool is_reserved_dos_name(std::string_view token) {
    const size_t dot = token.find('.');
    const std::string stem = to_lower_ascii(dot == std::string_view::npos ? token : token.substr(0, dot));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    if (stem.size() == 4 && (starts_with(stem, "com") || starts_with(stem, "lpt")) &&
        stem[3] >= '0' && stem[3] <= '9') {
        return true;
    }
    return false;
}

bool has_reparse_point(const fs::path& p) {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool ensure_directory_no_reparse(const fs::path& base, const std::vector<std::wstring>& parts,
                                 bool create_if_missing, fs::path& out, std::string& err) {
    if (base.empty()) {
        err = "base directory is empty";
        return false;
    }
    if (fc::has_link_component(base)) {
        err = "base directory cannot be a reparse point";
        return false;
    }
    std::error_code ec;
    if (create_if_missing) {
        if (!fs::exists(base, ec)) {
            if (!fs::create_directories(base, ec) && !fs::exists(base, ec)) {
                err = "failed to create base state directory";
                return false;
            }
        }
        if (has_reparse_point(base) || !fs::is_directory(base, ec)) {
            err = "base state path is not a valid directory";
            return false;
        }
    }

    fs::path cur = base;
    for (const auto& part : parts) {
        cur /= part;
        if (has_reparse_point(cur)) {
            err = "state path segment cannot be a reparse point";
            return false;
        }
        if (create_if_missing) {
            if (!fs::exists(cur, ec)) {
                if (!fs::create_directory(cur, ec) && !fs::exists(cur, ec)) {
                    err = "failed to create mod state directory";
                    return false;
                }
            }
            if (has_reparse_point(cur) || !fs::is_directory(cur, ec)) {
                err = "mod state path segment is not a directory";
                return false;
            }
        }
    }
    out = cur;
    return true;
}

bool read_file_bytes(const fs::path& p, std::string& out, size_t max_bytes = 4u * 1024u * 1024u) {
    out.clear();
    if (has_reparse_point(p)) return false;
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return false;
    const auto sz = fs::file_size(p, ec);
    if (ec || sz > max_bytes) return false;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.resize(static_cast<size_t>(sz));
    if (sz > 0) {
        ifs.read(out.data(), static_cast<std::streamsize>(sz));
        if (static_cast<uint64_t>(ifs.gcount()) != sz) return false;
    }
    return true;
}

bool write_file_atomic(const fs::path& target, std::string_view bytes, std::string& err) {
    if (has_reparse_point(target) || has_reparse_point(target.parent_path())) {
        err = "refusing to write through reparse point";
        return false;
    }
    static std::atomic<uint64_t> s_tmp_seq{1};
    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();
    const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    const std::wstring tmp_name = target.filename().wstring() + L".tmp." +
                                  std::to_wstring(pid) + L"." + std::to_wstring(tid) + L"." +
                                  std::to_wstring(seq);
    const fs::path tmp_path = target.parent_path() / tmp_name;

    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "failed to open temporary config file for writing (err=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    const char* ptr = bytes.data();
    size_t rem = bytes.size();
    bool ok = true;
    while (rem > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(rem, static_cast<size_t>(1u << 20)));
        DWORD written = 0;
        if (!WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            err = "failed writing temporary config file (err=" + std::to_string(GetLastError()) + ")";
            ok = false;
            break;
        }
        ptr += chunk;
        rem -= chunk;
    }
    if (ok && !FlushFileBuffers(h)) {
        err = "failed flushing temporary config file (err=" + std::to_string(GetLastError()) + ")";
        ok = false;
    }
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        return false;
    }

    if (!MoveFileExW(tmp_path.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = "atomic replace failed (err=" + std::to_string(GetLastError()) + ")";
        DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

/* ---- Strict canonical JSON AST (deterministic serialization parity with C# ModStateService) ---- */
struct JVal {
    enum class Kind { Null, Bool, Int, Double, String, Array, Object };
    Kind                         kind = Kind::Null;
    bool                         b = false;
    int64_t                      i = 0;
    double                       d = 0.0;
    std::string                  s;
    std::vector<JVal>            arr;
    std::map<std::string, JVal>  obj;
};

struct JParser {
    std::string_view src;
    size_t           pos = 0;
    std::string      err;

    void skip_ws() {
        while (pos < src.size() &&
               (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) {
            ++pos;
        }
    }

    bool parse_value(JVal& out, int depth = 0) {
        if (depth > 32) { err = "JSON nesting too deep"; return false; }
        skip_ws();
        if (pos >= src.size()) { err = "unexpected end of JSON"; return false; }
        const char c = src[pos];
        if (c == '{') return parse_object(out, depth);
        if (c == '[') return parse_array(out, depth);
        if (c == '"') {
            out = JVal{};
            out.kind = JVal::Kind::String;
            if (!fc::json::detail::parse_string(src, pos, out.s)) {
                err = "invalid JSON string";
                return false;
            }
            return true;
        }
        if (c == 't' && src.substr(pos, 4) == "true") {
            pos += 4;
            out = JVal{};
            out.kind = JVal::Kind::Bool;
            out.b = true;
            return true;
        }
        if (c == 'f' && src.substr(pos, 5) == "false") {
            pos += 5;
            out = JVal{};
            out.kind = JVal::Kind::Bool;
            out.b = false;
            return true;
        }
        if (c == 'n' && src.substr(pos, 4) == "null") {
            pos += 4;
            out = JVal{};
            out.kind = JVal::Kind::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return parse_number(out);
        }
        err = "unexpected JSON token";
        return false;
    }

    bool parse_number(JVal& out) {
        const size_t start = pos;
        if (src[pos] == '-') ++pos;
        if (pos >= src.size() || !std::isdigit(static_cast<unsigned char>(src[pos]))) {
            err = "invalid JSON number";
            return false;
        }
        if (src[pos] == '0') {
            ++pos;
        } else {
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
        }
        bool is_float = false;
        if (pos < src.size() && src[pos] == '.') {
            is_float = true;
            ++pos;
            if (pos >= src.size() || !std::isdigit(static_cast<unsigned char>(src[pos]))) {
                err = "invalid JSON fraction";
                return false;
            }
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
        }
        if (pos < src.size() && (src[pos] == 'e' || src[pos] == 'E')) {
            is_float = true;
            ++pos;
            if (pos < src.size() && (src[pos] == '+' || src[pos] == '-')) ++pos;
            if (pos >= src.size() || !std::isdigit(static_cast<unsigned char>(src[pos]))) {
                err = "invalid JSON exponent";
                return false;
            }
            while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) ++pos;
        }

        const std::string token(src.substr(start, pos - start));
        out = JVal{};
        if (!is_float) {
            char* endp = nullptr;
            errno = 0;
            const long long iv = std::strtoll(token.c_str(), &endp, 10);
            if (errno == 0 && endp && *endp == '\0') {
                out.kind = JVal::Kind::Int;
                out.i = static_cast<int64_t>(iv);
                return true;
            }
        }
        double dv = 0;
        const auto end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, dv, std::chars_format::general);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(dv)) {
            err = "invalid JSON float";
            return false;
        }
        // Canonicalize integral finite floats within safe integer range to Int
        if (dv == 0.0) {
            out.kind = JVal::Kind::Int;
            out.i = 0;
            return true;
        }
        const double tr = std::trunc(dv);
        if (tr == dv && dv >= -9007199254740991.0 && dv <= 9007199254740991.0) {
            out.kind = JVal::Kind::Int;
            out.i = static_cast<int64_t>(dv);
        } else {
            out.kind = JVal::Kind::Double;
            out.d = dv;
        }
        return true;
    }

    bool parse_array(JVal& out, int depth) {
        ++pos; // '['
        out = JVal{};
        out.kind = JVal::Kind::Array;
        skip_ws();
        if (pos < src.size() && src[pos] == ']') {
            ++pos;
            return true;
        }
        while (pos < src.size()) {
            JVal elem;
            if (!parse_value(elem, depth + 1)) return false;
            out.arr.push_back(std::move(elem));
            skip_ws();
            if (pos < src.size() && src[pos] == ',') {
                ++pos;
                continue;
            }
            if (pos < src.size() && src[pos] == ']') {
                ++pos;
                return true;
            }
            err = "expected ',' or ']' in array";
            return false;
        }
        err = "unterminated JSON array";
        return false;
    }

    bool parse_object(JVal& out, int depth) {
        ++pos; // '{'
        out = JVal{};
        out.kind = JVal::Kind::Object;
        skip_ws();
        if (pos < src.size() && src[pos] == '}') {
            ++pos;
            return true;
        }
        while (pos < src.size()) {
            skip_ws();
            if (pos >= src.size() || src[pos] != '"') {
                err = "expected object key string";
                return false;
            }
            std::string key;
            if (!fc::json::detail::parse_string(src, pos, key)) {
                err = "invalid object key string";
                return false;
            }
            skip_ws();
            if (pos >= src.size() || src[pos] != ':') {
                err = "expected ':' after object key";
                return false;
            }
            ++pos;
            JVal val;
            if (!parse_value(val, depth + 1)) return false;
            out.obj[std::move(key)] = std::move(val);
            skip_ws();
            if (pos < src.size() && src[pos] == ',') {
                ++pos;
                continue;
            }
            if (pos < src.size() && src[pos] == '}') {
                ++pos;
                return true;
            }
            err = "expected ',' or '}' in object";
            return false;
        }
        err = "unterminated JSON object";
        return false;
    }
};

bool parse_json_object_or_empty(std::string_view text, JVal& out, std::string& err) {
    const std::string trimmed = trim_ascii(text);
    if (trimmed.empty()) {
        out = JVal{};
        out.kind = JVal::Kind::Object;
        return true;
    }
    // Strip UTF-8 BOM if present
    std::string_view view = trimmed;
    if (view.size() >= 3 && static_cast<uint8_t>(view[0]) == 0xEF &&
        static_cast<uint8_t>(view[1]) == 0xBB && static_cast<uint8_t>(view[2]) == 0xBF) {
        view.remove_prefix(3);
    }
    JParser p{view};
    if (!p.parse_value(out)) {
        err = p.err;
        return false;
    }
    p.skip_ws();
    if (p.pos != view.size()) {
        err = "trailing characters after JSON object";
        return false;
    }
    if (out.kind != JVal::Kind::Object) {
        err = "config root must be a JSON object";
        return false;
    }
    return true;
}

void merge_objects_inplace(JVal& base, const JVal& over) {
    if (base.kind != JVal::Kind::Object || over.kind != JVal::Kind::Object) {
        base = over;
        return;
    }
    for (const auto& [k, v] : over.obj) {
        auto it = base.obj.find(k);
        if (it != base.obj.end() &&
            it->second.kind == JVal::Kind::Object &&
            v.kind == JVal::Kind::Object) {
            merge_objects_inplace(it->second, v);
        } else {
            base.obj[k] = v;
        }
    }
}

void write_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void serialize_canonical(const JVal& v, std::string& out) {
    switch (v.kind) {
        case JVal::Kind::Null:
            out += "null";
            break;
        case JVal::Kind::Bool:
            out += (v.b ? "true" : "false");
            break;
        case JVal::Kind::Int:
            out += std::to_string(v.i);
            break;
        case JVal::Kind::Double: {
            char buf[64]{};
            double val = (v.d == 0.0) ? 0.0 : v.d;
            auto result = std::to_chars(buf, buf + sizeof(buf), val, std::chars_format::general, 17);
            out.append(buf, result.ptr);
            break;
        }
        case JVal::Kind::String:
            write_escaped_string(out, v.s);
            break;
        case JVal::Kind::Array:
            out.push_back('[');
            for (size_t i = 0; i < v.arr.size(); ++i) {
                if (i > 0) out.push_back(',');
                serialize_canonical(v.arr[i], out);
            }
            out.push_back(']');
            break;
        case JVal::Kind::Object:
            out.push_back('{');
            bool first = true;
            for (const auto& [k, child] : v.obj) {
                if (!first) out.push_back(',');
                first = false;
                write_escaped_string(out, k);
                out.push_back(':');
                serialize_canonical(child, out);
            }
            out.push_back('}');
            break;
    }
}

struct MetaRecord {
    uint64_t    revision = 0;
    std::string content_sha256;
};

MetaRecord read_meta_or_default(const fs::path& config_dir, const std::string& current_override_sha) {
    MetaRecord rec{};
    rec.content_sha256 = current_override_sha;
    std::string raw;
    if (!read_file_bytes(config_dir / L"config.meta.json", raw, 64u * 1024u)) {
        return rec;
    }
    double rev = 0.0;
    if (fc::json::extract_double_param(raw, "revision", rev) && rev >= 0.0) {
        rec.revision = static_cast<uint64_t>(rev);
    }
    std::string sha;
    if (fc::json::extract_string_param(raw, "content_sha256", sha) && !sha.empty()) {
        rec.content_sha256 = to_lower_ascii(sha);
    }
    return rec;
}

class ScopedLockFile {
public:
    ScopedLockFile() = default;
    ~ScopedLockFile() { release(); }

    bool acquire(const fs::path& lock_path, DWORD timeout_ms = 2000) {
        lock_path_ = lock_path;
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        while (true) {
            handle_ = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) return true;
            const DWORD err = GetLastError();
            if ((err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) || GetTickCount64() >= deadline) {
                return false;
            }
            Sleep(15);
        }
    }

    void release() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

private:
    fs::path lock_path_;
    HANDLE   handle_ = INVALID_HANDLE_VALUE;
};

} // namespace

bool is_valid_token(std::string_view token) {
    if (token.empty() || token.size() > 96) return false;
    if (!std::isalnum(static_cast<unsigned char>(token[0]))) return false;
    if (token.back() == '.') return false;
    for (char c : token) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    if (token.find("..") != std::string_view::npos) return false;
    if (is_reserved_dos_name(token)) return false;
    return true;
}

bool StateLease::acquire(const fs::path& root, bool exclusive, std::string& error) {
    release();
    fs::path dir;
    if (!ensure_directory_no_reparse(root, {L"@fc"}, true, dir, error)) return false;
    const auto file = dir / L"state.lock";
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, exclusive ? 0 : FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE || has_reparse_point(file)) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        error = "mods-data is busy or unavailable; stop all instances before maintenance";
        return false;
    }
    handle_ = h;
    return true;
}

void StateLease::release() noexcept {
    if (handle_) CloseHandle(handle_);
    handle_ = nullptr;
}

bool default_moddata_root(fs::path& out_root, std::string& out_error) {
    fs::path root;
    out_root.clear();
    if (!fc::resolve_install_root(root, out_error)) {
        return false;
    }
    out_root = default_moddata_root_for(root);
    return true;
}

fs::path default_moddata_root_for(const fs::path& install_root) {
    return install_root / L"mods-data";
}

fs::path fc_state_dir(const fs::path& moddata_root) {
    return moddata_root / L"@fc";
}

fs::path default_verification_cache_root(const fs::path& moddata_root) {
    return fc_state_dir(moddata_root) / L"asset-verification";
}

bool resolve_enabled_mods_path(const fs::path& mods_dir,
                               const fs::path& moddata_root,
                               const fs::path& default_mods_dir,
                               fs::path&       out_path,
                               std::string&    out_error,
                               bool            create_parent) {
    out_path.clear();
    out_error.clear();
    if (moddata_root.empty()) {
        out_error = "moddata root is empty";
        return false;
    }
    const fs::path eff_default_mods = default_mods_dir.empty()
        ? (moddata_root.parent_path() / L"mods")
        : default_mods_dir;
    const std::string mods_key = fc::normalize_path_key(mods_dir);
    const std::string def_key = fc::normalize_path_key(eff_default_mods);
    if (mods_key.empty()) {
        out_error = "mods directory is empty";
        return false;
    }

    const bool is_default = (!def_key.empty() && mods_key == def_key);
    std::vector<std::wstring> parts;
    parts.push_back(L"@fc");
    if (!is_default) {
        parts.push_back(L"selections");
    }

    fs::path parent_dir;
    if (!ensure_directory_no_reparse(moddata_root, parts, create_parent, parent_dir, out_error)) {
        return false;
    }

    if (is_default) {
        out_path = parent_dir / L"enabled_mods.json";
    } else {
        uint8_t digest[32]{};
        std::string hex;
        if (!fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(mods_key.data()),
                                      mods_key.size(), digest, hex)) {
            out_error = "failed hashing explicit mods_dir key";
            return false;
        }
        out_path = parent_dir / utf8_to_wide(hex.substr(0, 32) + ".json");
    }
    if (has_reparse_point(out_path)) {
        out_error = "enabled_mods selection file cannot be a reparse point";
        out_path.clear();
        return false;
    }
    return true;
}

bool validate_state_dir_not_protected(const fs::path&              candidate_dir,
                                      const std::vector<fs::path>& protected_dirs,
                                      std::string&                 out_error) {
    out_error.clear();
    if (candidate_dir.empty()) {
        out_error = "state directory is empty";
        return false;
    }
    if (fc::has_link_component(candidate_dir)) {
        out_error = "state directory cannot be a reparse point";
        return false;
    }
    for (const auto& prot : protected_dirs) {
        if (prot.empty()) continue;
        if (fc::paths_overlap(candidate_dir, prot)) {
            out_error = "state directory overlaps a protected read-only tree";
            return false;
        }
    }
    return true;
}

bool reset_mod_user_state(const fs::path& moddata_root,
                          std::string_view mod_id,
                          std::string&     out_error) {
    out_error.clear();
    fs::path target_dir;
    if (!resolve_mod_data_dir(moddata_root, mod_id, ModDataKind::Root, "", target_dir, out_error, false)) {
        return false;
    }
    std::error_code ec;
    if (!fs::exists(target_dir, ec)) {
        if (has_reparse_point(target_dir)) {
            out_error = "refusing to reset reparse point mod state directory";
            return false;
        }
        return true;
    }
    if (has_reparse_point(target_dir) || !fs::is_directory(target_dir, ec)) {
        out_error = "mod state path is invalid or a reparse point";
        return false;
    }
    StateLease lease;
    if (!lease.acquire(moddata_root, true, out_error)) return false;
    // Validate the whole tree before the first deletion.
    std::vector<fs::path> files;
    std::vector<fs::path> dirs;
    std::vector<fs::path> stack{target_dir};
    while (!stack.empty()) {
        const fs::path cur = stack.back();
        stack.pop_back();
        if (has_reparse_point(cur)) {
            out_error = "refusing to traverse reparse point during mod state reset";
            return false;
        }
        dirs.push_back(cur);
        for (const auto& ent : fs::directory_iterator(cur, ec)) {
            if (ec) {
                out_error = "failed enumerating mod state directory: " + ec.message();
                return false;
            }
            if (has_reparse_point(ent.path())) {
                out_error = "refusing to delete reparse point inside mod state directory";
                return false;
            }
            if (ent.is_directory(ec)) {
                stack.push_back(ent.path());
            } else {
                files.push_back(ent.path());
            }
        }
    }
    for (const auto& file : files) {
        if (!fs::remove(file, ec) && ec) {
            out_error = "failed removing mod state file: " + ec.message();
            return false;
        }
    }
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
        SetFileAttributesW(it->c_str(), FILE_ATTRIBUTE_NORMAL);
        fs::remove(*it, ec);
        if (ec) {
            out_error = "failed removing mod state directory: " + ec.message();
            return false;
        }
    }
    return true;
}

bool resolve_mod_data_dir(const fs::path& moddata_root,
                          std::string_view mod_id,
                          ModDataKind      kind,
                          std::string_view instance_id,
                          fs::path&        out_dir,
                          std::string&     out_error,
                          bool             create_if_missing) {
    const std::string id_norm = to_lower_ascii(trim_ascii(mod_id));
    if (!is_valid_token(id_norm)) {
        out_error = "invalid mod_id for externalized state directory";
        return false;
    }

    std::vector<std::wstring> parts;
    parts.push_back(utf8_to_wide(id_norm));
    switch (kind) {
        case ModDataKind::Root:
        case ModDataKind::Config:
            break;
        case ModDataKind::Logs:
            parts.push_back(L"logs");
            break;
        case ModDataKind::Cache:
            parts.push_back(L"cache");
            break;
        case ModDataKind::Workspace: {
            const std::string inst = trim_ascii(instance_id);
            if (!is_valid_token(inst)) {
                out_error = "invalid instance_id for mod workspace directory";
                return false;
            }
            parts.push_back(L"workspaces");
            parts.push_back(utf8_to_wide(inst));
            break;
        }
        default:
            out_error = "unknown ModDataKind";
            return false;
    }

    return ensure_directory_no_reparse(moddata_root, parts, create_if_missing, out_dir, out_error);
}

fs::path resolve_readonly_default_config_path(const fs::path& mod_dir, std::string_view config_file) {
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(mod_dir, ec);
    if (ec || !fs::is_directory(root, ec)) return {};

    auto check_candidate = [&](std::string_view rel_raw) -> fs::path {
        const std::string rel = trim_ascii(rel_raw);
        if (rel.empty()) return {};
        const fs::path cand = fs::weakly_canonical(root / utf8_to_wide(rel), ec);
        if (ec || has_reparse_point(cand) || !fs::is_regular_file(cand, ec)) return {};
        const fs::path r = fs::relative(cand, root, ec);
        if (ec || r.empty()) return {};
        const std::wstring rw = r.generic_wstring();
        if (rw == L".." || rw.rfind(L"../", 0) == 0) return {};
        return cand;
    };

    if (!trim_ascii(config_file).empty()) {
        return check_candidate(config_file);
    }
    if (auto p = check_candidate("defaults/config.json"); !p.empty()) return p;
    return {};
}

bool is_non_sync_config_key(std::string_view key) {
    const std::string k = to_lower_ascii(trim_ascii(key));
    if (k.empty()) return true;
    if (k == "player_name" || k == "log_level" || k == "log_path" ||
        k == "last_join_host" || k == "last_join_port" || k == "ui_theme" ||
        k == "online_players" || k == "player_count" || k == "_meta" || k == "_revision") {
        return true;
    }
    if (starts_with(k, "window_") || starts_with(k, "local_") || starts_with(k, "ui_")) return true;
    if (ends_with(k, "_path") || ends_with(k, "_dir") || ends_with(k, "_log")) return true;
    return false;
}

bool merge_config_json(std::string_view default_json,
                       std::string_view override_json,
                       std::string&     out_merged_json,
                       std::string&     out_error) {
    JVal base, over;
    if (!parse_json_object_or_empty(default_json, base, out_error)) return false;
    if (!parse_json_object_or_empty(override_json, over, out_error)) return false;
    merge_objects_inplace(base, over);
    out_merged_json.clear();
    serialize_canonical(base, out_merged_json);
    return true;
}

bool canonicalize_sync_config_json(std::string_view                effective_json,
                                   const std::vector<std::string>& sync_fields,
                                   std::string&                    out_canonical_json,
                                   std::string&                    out_error) {
    JVal root;
    if (!parse_json_object_or_empty(effective_json, root, out_error)) return false;

    JVal filtered;
    filtered.kind = JVal::Kind::Object;

    if (!sync_fields.empty()) {
        for (const auto& raw_key : sync_fields) {
            const std::string k = trim_ascii(raw_key);
            if (k.empty()) continue;
            auto it = root.obj.find(k);
            if (it != root.obj.end()) {
                filtered.obj[k] = it->second;
            }
        }
    } else {
        for (const auto& [k, v] : root.obj) {
            if (!is_non_sync_config_key(k)) {
                filtered.obj[k] = v;
            }
        }
    }

    out_canonical_json.clear();
    serialize_canonical(filtered, out_canonical_json);
    return true;
}

LoadedConfigState load_mod_config_state(const fs::path&  mod_dir,
                                        const fs::path&  moddata_root,
                                        std::string_view mod_id,
                                        std::string_view config_file) {
    LoadedConfigState out{};
    std::string default_raw;
    const fs::path def_path = resolve_readonly_default_config_path(mod_dir, config_file);
    if (!def_path.empty()) {
        if (!read_file_bytes(def_path, default_raw)) {
            out.error = "Cannot read default config (4 MiB limit)";
            return out;
        }
        out.has_defaults = true;
    } else if (!config_file.empty()) {
        out.error = "Declared default config unavailable";
        return out;
    }

    fs::path cfg_dir;
    std::string dir_err;
    std::string override_raw;
    if (resolve_mod_data_dir(moddata_root, mod_id, ModDataKind::Config, "", cfg_dir, dir_err, false)) {
        const fs::path override_path = cfg_dir / L"config.json";
        std::error_code ec;
        out.has_override = fs::exists(override_path, ec);
        if (ec || (out.has_override && !read_file_bytes(override_path, override_raw))) {
            out.error = "Cannot read override config (4 MiB limit)";
            return out;
        }
        uint8_t digest[32]{};
        std::string cur_sha;
        fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(override_raw.data()),
                                 override_raw.size(), digest, cur_sha);
        const MetaRecord meta = read_meta_or_default(cfg_dir, cur_sha);
        out.revision = meta.revision;
        out.override_sha256 = cur_sha;
    } else {
        out.error = dir_err;
        return out;
    }

    JVal over_parsed;
    if (!parse_json_object_or_empty(override_raw, over_parsed, out.error)) {
        return out;
    }
    out.override_json.clear();
    serialize_canonical(over_parsed, out.override_json);

    if (!merge_config_json(default_raw, override_raw, out.effective_json, out.error)) {
        return out;
    }
    out.ok = true;
    return out;
}

bool compute_effective_gameplay_config_hash(const fs::path&                 mod_dir,
                                            const fs::path&                 moddata_root,
                                            std::string_view                mod_id,
                                            std::string_view                config_file,
                                            const std::vector<std::string>& sync_fields,
                                            bool&                           out_has_config,
                                            uint8_t                         out_digest[32],
                                            std::string&                    out_hex,
                                            std::string&                    out_error) {
    out_has_config = false;
    out_hex.clear();
    std::memset(out_digest, 0, 32);

    const LoadedConfigState loaded = load_mod_config_state(mod_dir, moddata_root, mod_id, config_file);
    if (!loaded.ok) {
        out_error = loaded.error;
        return false;
    }
    if (!loaded.has_defaults && !loaded.has_override && sync_fields.empty()) {
        return true;
    }

    std::string canonical;
    if (!canonicalize_sync_config_json(loaded.effective_json, sync_fields, canonical, out_error)) {
        return false;
    }
    if (!fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(canonical.data()),
                                  canonical.size(), out_digest, out_hex)) {
        out_error = "SHA-256 computation failed for GameplayConfigHash";
        return false;
    }
    out_has_config = true;
    return true;
}

SaveConfigResult save_mod_config_override_atomic(const fs::path&  moddata_root,
                                                 std::string_view mod_id,
                                                 std::string_view override_json,
                                                 uint64_t         expected_revision,
                                                 std::string_view expected_override_sha256) {
    SaveConfigResult res{};
    JVal parsed;
    if (!parse_json_object_or_empty(override_json, parsed, res.error)) {
        res.status = ConfigSaveStatus::ParseError;
        return res;
    }
    std::string canonical_override;
    serialize_canonical(parsed, canonical_override);

    fs::path cfg_dir;
    if (!resolve_mod_data_dir(moddata_root, mod_id, ModDataKind::Config, "", cfg_dir, res.error, true)) {
        res.status = ConfigSaveStatus::IoError;
        return res;
    }

    ScopedLockFile lock;
    if (!lock.acquire(cfg_dir / L"config.lock")) {
        res.status = ConfigSaveStatus::IoError;
        res.error = "failed to acquire mod config lock (directory read-only or busy)";
        return res;
    }

    std::string existing_raw;
    const fs::path cfg_file = cfg_dir / L"config.json";
    std::error_code ec;
    const bool existed = fs::exists(cfg_file, ec);
    if (ec || (existed && !read_file_bytes(cfg_file, existing_raw)) || canonical_override.size() > 4u * 1024u * 1024u) {
        res.error = "Invalid or unreadable config (4 MiB limit)";
        return res;
    }
    uint8_t cur_digest[32]{};
    std::string cur_sha;
    fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(existing_raw.data()),
                             existing_raw.size(), cur_digest, cur_sha);
    const MetaRecord meta = read_meta_or_default(cfg_dir, cur_sha);

    if (meta.revision != expected_revision) {
        res.status = ConfigSaveStatus::Conflict;
        res.revision = meta.revision;
        res.override_sha256 = cur_sha;
        res.error = "concurrent config modification detected (expected revision " +
                    std::to_string(expected_revision) + ", disk revision " +
                    std::to_string(meta.revision) + ")";
        return res;
    }
    if (!expected_override_sha256.empty() &&
        to_lower_ascii(expected_override_sha256) != cur_sha) {
        res.status = ConfigSaveStatus::Conflict;
        res.revision = meta.revision;
        res.override_sha256 = cur_sha;
        res.error = "concurrent config content modification detected";
        return res;
    }

    if (!write_file_atomic(cfg_file, canonical_override, res.error)) {
        res.status = ConfigSaveStatus::IoError;
        return res;
    }

    uint8_t new_digest[32]{};
    std::string new_sha;
    fc::audit::sha256_buffer(reinterpret_cast<const uint8_t*>(canonical_override.data()),
                             canonical_override.size(), new_digest, new_sha);
    const uint64_t next_rev = meta.revision + 1u;
    const std::string meta_json = "{\"revision\":" + std::to_string(next_rev) +
                                  ",\"content_sha256\":\"" + new_sha + "\"}\n";
    if (!write_file_atomic(cfg_dir / L"config.meta.json", meta_json, res.error)) {
        std::string rollback_error;
        if (!(existed ? write_file_atomic(cfg_file, existing_raw, rollback_error) : fs::remove(cfg_file, ec))) {
            res.error += "; failed to restore previous config, reload required";
        }
        res.status = ConfigSaveStatus::IoError;
        return res;
    }

    res.status = ConfigSaveStatus::Ok;
    res.revision = next_rev;
    res.override_sha256 = std::move(new_sha);
    return res;
}

} // namespace fc::state
