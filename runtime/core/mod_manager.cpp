#include "core/mod_manager.hpp"

#include "core/install_root.hpp"
#include "core/json_mini.hpp"
#include "core/mod_audit.hpp"
#include "core/mod_state.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <set>
#include <sstream>

namespace fc::modmgr {

namespace fs = std::filesystem;

namespace {

std::string trim_ascii(std::string_view s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return std::string(s.substr(b, e - b));
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool has_reparse_point(const fs::path& p) {
    const DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool read_text_utf8(const fs::path& p, std::string& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign(std::istreambuf_iterator<char>(ifs), {});
    if (out.starts_with("\xef\xbb\xbf")) out.erase(0, 3);
    return !ifs.bad();
}

std::wstring unique_suffix() {
    const auto now = static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();
    wchar_t buf[64]{};
    std::swprintf(buf, std::size(buf), L"%lu_%lu_%llx",
                  static_cast<unsigned long>(pid),
                  static_cast<unsigned long>(tid),
                  static_cast<unsigned long long>(now));
    return buf;
}

// Safely deletes a directory tree without following any reparse points.
bool remove_tree_no_reparse(const fs::path& root, std::string& out_error) {
    std::error_code ec;
    if (!fs::exists(root, ec) && !has_reparse_point(root)) {
        return true;
    }
    if (has_reparse_point(root)) {
        out_error = "Refusing to traverse reparse point: " + wide_to_utf8(root.wstring());
        return false;
    }
    if (fs::is_directory(root, ec)) {
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (ec) {
                out_error = "Failed to enumerate directory during cleanup: " + ec.message();
                return false;
            }
            if (has_reparse_point(entry.path())) {
                out_error = "Refusing to delete reparse point inside mod tree: " +
                            wide_to_utf8(entry.path().wstring());
                return false;
            }
            if (entry.is_directory(ec)) {
                if (!remove_tree_no_reparse(entry.path(), out_error)) return false;
            } else {
                SetFileAttributesW(entry.path().c_str(), FILE_ATTRIBUTE_NORMAL);
                fs::remove(entry.path(), ec);
                if (ec) {
                    out_error = "Failed to remove file: " + wide_to_utf8(entry.path().wstring()) +
                                " (" + ec.message() + ")";
                    return false;
                }
            }
        }
        SetFileAttributesW(root.c_str(), FILE_ATTRIBUTE_NORMAL);
        fs::remove(root, ec);
        if (ec) {
            out_error = "Failed to remove directory: " + wide_to_utf8(root.wstring()) +
                        " (" + ec.message() + ")";
            return false;
        }
        return true;
    }
    SetFileAttributesW(root.c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove(root, ec);
    if (ec) {
        out_error = "Failed to remove path: " + wide_to_utf8(root.wstring()) + " (" + ec.message() + ")";
        return false;
    }
    return true;
}

// Checks every entry in a tree for reparse points and ensures relative paths stay within root.
bool verify_tree_safe_and_copy(const fs::path& src_root, const fs::path& dst_root, std::string& out_error) {
    std::error_code ec;
    if (has_reparse_point(src_root) || !fs::is_directory(src_root, ec)) {
        out_error = "Source directory is missing, invalid, or a reparse point";
        return false;
    }
    fs::create_directories(dst_root, ec);
    if (ec) {
        out_error = "Failed to create staging directory: " + ec.message();
        return false;
    }

    std::vector<fs::path> stack;
    stack.push_back(src_root);
    while (!stack.empty()) {
        const fs::path cur = stack.back();
        stack.pop_back();
        for (const auto& entry : fs::directory_iterator(cur, ec)) {
            if (ec) {
                out_error = "Directory scan failed: " + ec.message();
                return false;
            }
            const fs::path ep = entry.path();
            if (has_reparse_point(ep)) {
                out_error = "Archive/directory contains forbidden reparse point: " + wide_to_utf8(ep.wstring());
                return false;
            }
            const fs::path rel = fs::relative(ep, src_root, ec);
            if (ec || rel.empty()) {
                out_error = "Invalid relative path inside mod payload";
                return false;
            }
            const std::string rel_u8 = wide_to_utf8(rel.generic_wstring());
            if (rel_u8 == ".." || rel_u8.starts_with("../") || rel_u8.find("/../") != std::string::npos) {
                out_error = "Path traversal detected in mod payload: " + rel_u8;
                return false;
            }
            const fs::path target = dst_root / rel;
            if (entry.is_directory(ec)) {
                fs::create_directories(target, ec);
                if (ec) {
                    out_error = "Failed to create staged subdirectory: " + ec.message();
                    return false;
                }
                stack.push_back(ep);
            } else if (entry.is_regular_file(ec)) {
                fs::create_directories(target.parent_path(), ec);
                fs::copy_file(ep, target, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    out_error = "Failed to copy payload file " + rel_u8 + ": " + ec.message();
                    return false;
                }
            }
        }
    }
    return true;
}

bool locate_manifest_root(const fs::path& extracted_root, fs::path& out_mod_root, std::string& out_error) {
    std::error_code ec;
    if (fs::is_regular_file(extracted_root / L"mod.json", ec)) {
        out_mod_root = extracted_root;
        return true;
    }
    std::vector<fs::path> nested_candidates;
    for (const auto& ent : fs::directory_iterator(extracted_root, ec)) {
        if (ec) {
            out_error = "Failed scanning extracted mod root: " + ec.message();
            return false;
        }
        if (ent.is_directory(ec) && !has_reparse_point(ent.path()) &&
            fs::is_regular_file(ent.path() / L"mod.json", ec)) {
            nested_candidates.push_back(ent.path());
        }
    }
    if (nested_candidates.size() == 1) {
        out_mod_root = nested_candidates[0];
        return true;
    }
    if (nested_candidates.size() > 1) {
        out_error = "Mod package contains multiple nested mod.json directories";
        return false;
    }
    out_error = "Mod package is missing mod.json";
    return false;
}

bool collect_default_enabled_mods(const fs::path& mods_dir, std::set<std::string>& out_enabled, std::string& out_error) {
    std::error_code ec;
    if (!fs::is_directory(mods_dir, ec)) return true;
    for (const auto& ent : fs::directory_iterator(mods_dir, ec)) {
        if (ec) {
            out_error = "Failed scanning mods directory: " + ec.message();
            return false;
        }
        if (!ent.is_directory(ec) || has_reparse_point(ent.path()) || ent.path().filename().wstring().starts_with(L".")) continue;
        const fs::path manifest_path = ent.path() / L"mod.json";
        if (!fs::is_regular_file(manifest_path, ec)) continue;
        std::string raw;
        fc::conflict::ModManifest m{};
        if (read_text_utf8(manifest_path, raw) && fc::conflict::parse_mod_manifest_json(raw, m) &&
            fc::state::is_valid_token(m.id)) {
            if (m.enabled_by_default) {
                out_enabled.insert(fc::conflict::to_lower_ascii(trim_ascii(m.id)));
            }
        }
    }
    return true;
}

std::wstring quote_cmd_arg(const std::wstring& arg) {
    if (arg.empty()) return L"\"\"";
    const bool needs_quotes = arg.find_first_of(L" \t\"") != std::wstring::npos;
    if (!needs_quotes) return arg;
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(c);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

bool extract_zip_with_system_tar(const fs::path& archive_path, const fs::path& dst_dir, std::string& out_error) {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (n == 0 || n >= std::size(sys_dir)) {
        out_error = "Cannot resolve Windows System32 directory";
        return false;
    }
    const fs::path tar_exe = fs::path(std::wstring(sys_dir, n)) / L"tar.exe";
    std::error_code ec;
    if (!fs::is_regular_file(tar_exe, ec)) {
        out_error = "Windows built-in tar.exe is unavailable for archive extraction";
        return false;
    }

    std::wstring cmd = quote_cmd_arg(tar_exe.wstring()) + L" -xf " +
                       quote_cmd_arg(archive_path.wstring()) + L" -C " +
                       quote_cmd_arg(dst_dir.wstring());

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    if (!CreateProcessW(tar_exe.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, dst_dir.c_str(), &si, &pi)) {
        out_error = "Failed to launch tar.exe (GetLastError=" + std::to_string(GetLastError()) + ")";
        return false;
    }

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 60000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (wait_rc != WAIT_OBJECT_0) {
        out_error = "Timed out extracting archive with tar.exe";
        return false;
    }
    if (exit_code != 0) {
        out_error = "Archive extraction failed (tar.exe exit=" + std::to_string(exit_code) + ")";
        return false;
    }
    return true;
}

bool resolve_selection_file(const fs::path& mods_dir,
                            const fs::path& moddata_root_in,
                            const fs::path& default_mods_dir_in,
                            bool            create_parent,
                            fs::path&       out_list_path,
                            std::string&    out_error) {
    fs::path eff_moddata = moddata_root_in;
    fs::path eff_default_mods = default_mods_dir_in;
    if (eff_moddata.empty()) {
        if (!fc::state::default_moddata_root(eff_moddata, out_error)) {
            return false;
        }
        if (eff_default_mods.empty()) {
            fs::path root;
            std::string rerr;
            if (fc::resolve_install_root(root, rerr)) {
                eff_default_mods = root / L"mods";
            }
        }
    } else if (eff_default_mods.empty()) {
        eff_default_mods = eff_moddata.parent_path() / L"mods";
    }
    return fc::state::resolve_enabled_mods_path(
        mods_dir, eff_moddata, eff_default_mods, out_list_path, out_error, create_parent);
}

} // namespace

bool read_enabled_mods(const fs::path&           mods_dir,
                       std::vector<std::string>& out_enabled,
                       bool&                     out_explicit,
                       std::string&              out_error,
                       const fs::path&           moddata_root,
                       const fs::path&           default_mods_dir) {
    out_enabled.clear();
    out_explicit = false;
    out_error.clear();

    fs::path list_path;
    if (!resolve_selection_file(mods_dir, moddata_root, default_mods_dir, false, list_path, out_error)) {
        return false;
    }
    std::error_code ec;
    if (!fs::exists(list_path, ec)) {
        return true;
    }
    if (has_reparse_point(list_path) || !fs::is_regular_file(list_path, ec)) {
        out_error = "Invalid enabled_mods.json: path is a directory or reparse point";
        return false;
    }
    out_explicit = true;
    std::string raw;
    if (!read_text_utf8(list_path, raw)) {
        out_error = "Cannot read enabled_mods.json";
        return false;
    }
    return parse_enabled_mods(raw, out_enabled, out_error);
}

bool parse_enabled_mods(const std::string& raw, std::vector<std::string>& out_enabled, std::string& out_error) {
    size_t i = 0;
    fc::json::detail::skip_ws(raw, i);
    if (i >= raw.size() || raw[i++] != '[') {
        out_error = "Invalid enabled_mods.json: expected JSON array";
        return false;
    }
    std::set<std::string> uniq;
    fc::json::detail::skip_ws(raw, i);
    while (i < raw.size() && raw[i] != ']') {
        std::string id;
        if (!fc::json::detail::parse_string(raw, i, id)) {
            out_error = "Invalid enabled_mods.json: expected string mod ID";
            return false;
        }
        const std::string key = fc::conflict::to_lower_ascii(trim_ascii(id));
        if (!fc::state::is_valid_token(key)) {
            out_error = "Invalid enabled_mods.json: invalid mod ID";
            return false;
        }
        uniq.insert(key);
        fc::json::detail::skip_ws(raw, i);
        if (i < raw.size() && raw[i] == ',') {
            ++i;
            fc::json::detail::skip_ws(raw, i);
            if (i < raw.size() && raw[i] == ']') {
                out_error = "Invalid enabled_mods.json: trailing comma";
                return false;
            }
        } else {
            break;
        }
    }
    if (i >= raw.size() || raw[i++] != ']') {
        out_error = "Invalid enabled_mods.json: unterminated JSON array";
        return false;
    }
    fc::json::detail::skip_ws(raw, i);
    if (i != raw.size()) {
        out_error = "Invalid enabled_mods.json: trailing content";
        return false;
    }
    out_enabled.assign(uniq.begin(), uniq.end());
    return true;
}

bool write_enabled_mods_atomic(const fs::path&                 mods_dir,
                               const std::vector<std::string>& enabled_ids,
                               std::string&                    out_error,
                               const fs::path&                 moddata_root,
                               const fs::path&                 default_mods_dir) {
    out_error.clear();
    fs::path target;
    if (!resolve_selection_file(mods_dir, moddata_root, default_mods_dir, true, target, out_error)) {
        return false;
    }
    std::error_code ec;

    std::set<std::string> sorted_ids;
    for (const auto& id : enabled_ids) {
        const std::string k = fc::conflict::to_lower_ascii(trim_ascii(id));
        if (!k.empty()) sorted_ids.insert(k);
    }

    std::ostringstream oss;
    oss << "[";
    bool first = true;
    for (const auto& id : sorted_ids) {
        if (!first) oss << ",";
        first = false;
        oss << fc::json::quote(id);
    }
    oss << "]";
    const std::string content = oss.str();

    const fs::path tmp = target.parent_path() / (target.filename().wstring() + L".tmp_" + unique_suffix());
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            out_error = "Cannot open temporary enabled_mods.json for write";
            return false;
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            out_error = "Failed writing temporary enabled_mods.json";
            ofs.close();
            fs::remove(tmp, ec);
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        out_error = "Failed atomically replacing enabled_mods.json (GetLastError=" +
                    std::to_string(GetLastError()) + ")";
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool set_mod_enabled(const fs::path&    mods_dir,
                     const std::string& mod_id,
                     bool               enable,
                     bool&              out_changed,
                     std::string&       out_error,
                     const fs::path&    moddata_root,
                     const fs::path&    default_mods_dir) {
    out_changed = false;
    out_error.clear();
    const std::string key = fc::conflict::to_lower_ascii(trim_ascii(mod_id));
    if (!fc::state::is_valid_token(key)) {
        out_error = "Invalid mod_id token: " + mod_id;
        return false;
    }

    const fs::path mod_dir = mods_dir / utf8_to_wide(key);
    std::error_code ec;
    if (!fs::is_directory(mod_dir, ec) || has_reparse_point(mod_dir) ||
        !fs::is_regular_file(mod_dir / L"mod.json", ec)) {
        out_error = "Mod is not installed: " + key;
        return false;
    }

    std::string raw;
    fc::conflict::ModManifest manifest{};
    if (!read_text_utf8(mod_dir / L"mod.json", raw) ||
        !fc::conflict::parse_mod_manifest_json(raw, manifest) ||
        fc::conflict::to_lower_ascii(trim_ascii(manifest.id)) != key) {
        out_error = "Installed mod manifest is invalid or mismatched: " + key;
        return false;
    }
    if (enable) {
        const auto audit = fc::audit::audit_mod_manifest(manifest);
        if (!audit.ok) {
            out_error = "Cannot enable mod failing v4 audit: " + audit.reason;
            return false;
        }
    }

    std::vector<std::string> current;
    bool explicit_list = false;
    if (!read_enabled_mods(mods_dir, current, explicit_list, out_error, moddata_root, default_mods_dir)) {
        return false;
    }

    std::set<std::string> enabled_set(current.begin(), current.end());
    if (!explicit_list) {
        if (!collect_default_enabled_mods(mods_dir, enabled_set, out_error)) {
            return false;
        }
    }

    const bool was_enabled = enabled_set.contains(key);
    if (enable) {
        enabled_set.insert(key);
    } else {
        enabled_set.erase(key);
    }
    out_changed = (was_enabled != enable) || !explicit_list;

    std::vector<std::string> next(enabled_set.begin(), enabled_set.end());
    return write_enabled_mods_atomic(mods_dir, next, out_error, moddata_root, default_mods_dir);
}

InstallModResult install_mod_from_directory(const fs::path& src_dir,
                                            const fs::path& mods_dir,
                                            int             enable_override,
                                            const fs::path& moddata_root,
                                            const fs::path& default_mods_dir) {
    InstallModResult res{};
    std::error_code ec;
    if (!fs::is_directory(src_dir, ec) || has_reparse_point(src_dir)) {
        res.error = "Source mod directory does not exist or is a reparse point";
        return res;
    }

    fs::path mod_root;
    if (!locate_manifest_root(src_dir, mod_root, res.error)) {
        return res;
    }

    std::string raw;
    fc::conflict::ModManifest manifest{};
    if (!read_text_utf8(mod_root / L"mod.json", raw) ||
        !fc::conflict::parse_mod_manifest_json(raw, manifest)) {
        res.error = "Failed to parse mod.json";
        return res;
    }
    const auto audit = fc::audit::audit_mod_manifest(manifest);
    if (!audit.ok) {
        res.error = "Mod manifest failed v4 audit: " + audit.reason;
        return res;
    }

    const std::string key = fc::conflict::to_lower_ascii(trim_ascii(manifest.id));
    fs::create_directories(mods_dir, ec);
    if (ec) {
        res.error = "Failed to create mods directory: " + ec.message();
        return res;
    }

    const fs::path staging_dir = mods_dir / (L".staging_" + utf8_to_wide(key) + L"_" + unique_suffix());
    const fs::path target_dir  = mods_dir / utf8_to_wide(key);
    const fs::path backup_dir  = mods_dir / (L".backup_" + utf8_to_wide(key) + L"_" + unique_suffix());

    auto cleanup_staging = [&]() {
        std::string ignore;
        remove_tree_no_reparse(staging_dir, ignore);
    };

    if (!verify_tree_safe_and_copy(mod_root, staging_dir, res.error)) {
        cleanup_staging();
        return res;
    }

    // Verify full package fingerprint inside staging before touching any live installation.
    fc::audit::ModFingerprintResult fp{};
    const bool fp_ok = moddata_root.empty()
        ? fc::audit::compute_mod_fingerprint(staging_dir.wstring(), manifest, fp)
        : fc::audit::compute_mod_fingerprint(staging_dir.wstring(), manifest, moddata_root, fp);
    if (!fp_ok || !fp.ok) {
        res.error = "Failed to compute SHA-256 package fingerprint for staged mod";
        cleanup_staging();
        return res;
    }

    // Preserve previous enabled state if updating an existing installation and caller didn't override.
    std::vector<std::string> cur_enabled;
    bool explicit_list = false;
    if (!read_enabled_mods(mods_dir, cur_enabled, explicit_list, res.error, moddata_root, default_mods_dir)) {
        cleanup_staging();
        return res;
    }
    std::set<std::string> enabled_set(cur_enabled.begin(), cur_enabled.end());
    if (!explicit_list) {
        if (!collect_default_enabled_mods(mods_dir, enabled_set, res.error)) {
            cleanup_staging();
            return res;
        }
    }

    const bool had_existing = fs::exists(target_dir, ec);
    if (had_existing && has_reparse_point(target_dir)) {
        res.error = "Existing target mod path is a reparse point; refusing to overwrite";
        cleanup_staging();
        return res;
    }

    const bool prev_enabled = enabled_set.contains(key);
    if (had_existing) {
        if (!MoveFileExW(target_dir.c_str(), backup_dir.c_str(), MOVEFILE_WRITE_THROUGH)) {
            res.error = "Failed moving existing mod aside for atomic update (GetLastError=" +
                        std::to_string(GetLastError()) + ")";
            cleanup_staging();
            return res;
        }
    }

    if (!MoveFileExW(staging_dir.c_str(), target_dir.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD err_code = GetLastError();
        res.error = "Failed activating staged mod (GetLastError=" + std::to_string(err_code) + ")";
        if (had_existing && !MoveFileExW(backup_dir.c_str(), target_dir.c_str(), MOVEFILE_WRITE_THROUGH))
            res.error += "; rollback failed, previous payload retained at " + wide_to_utf8(backup_dir.wstring());
        cleanup_staging();
        return res;
    }

    bool final_enabled = manifest.enabled_by_default;
    if (enable_override == 1) final_enabled = true;
    else if (enable_override == 0) final_enabled = false;
    else if (had_existing) final_enabled = prev_enabled;

    if (final_enabled) enabled_set.insert(key);
    else enabled_set.erase(key);

    std::vector<std::string> next_enabled(enabled_set.begin(), enabled_set.end());
    std::string en_err;
    if (!write_enabled_mods_atomic(mods_dir, next_enabled, en_err, moddata_root, default_mods_dir)) {
        res.error = "Failed updating enabled_mods.json: " + en_err;
        if (!MoveFileExW(target_dir.c_str(), staging_dir.c_str(), MOVEFILE_WRITE_THROUGH)) {
            res.error += "; rollback failed moving new payload aside";
        } else {
            if (had_existing && !MoveFileExW(backup_dir.c_str(), target_dir.c_str(), MOVEFILE_WRITE_THROUGH))
                res.error += "; rollback failed, previous payload retained at " + wide_to_utf8(backup_dir.wstring());
            cleanup_staging();
        }
        return res;
    }
    if (had_existing) {
        std::string ignore;
        remove_tree_no_reparse(backup_dir, ignore);
    }

    res.ok = true;
    res.updated_existing = had_existing;
    res.enabled = final_enabled;
    res.mod_id = manifest.id;
    res.version = manifest.version;
    res.package_sha256 = fp.package_sha256_hex;
    res.installed_dir = target_dir;
    return res;
}

InstallModResult install_mod_from_archive(const fs::path& archive_path,
                                          const fs::path& mods_dir,
                                          int             enable_override,
                                          const fs::path& moddata_root,
                                          const fs::path& default_mods_dir) {
    InstallModResult res{};
    std::error_code ec;
    if (fs::is_directory(archive_path, ec)) {
        return install_mod_from_directory(archive_path, mods_dir, enable_override, moddata_root, default_mods_dir);
    }
    if (!fs::is_regular_file(archive_path, ec)) {
        res.error = "Mod archive not found: " + wide_to_utf8(archive_path.wstring());
        return res;
    }

    fs::create_directories(mods_dir, ec);
    if (ec) {
        res.error = "Failed to create mods directory: " + ec.message();
        return res;
    }

    const fs::path unpack_dir = mods_dir / (L".unpack_" + unique_suffix());
    fs::create_directories(unpack_dir, ec);
    if (ec) {
        res.error = "Failed to create temporary unpack directory: " + ec.message();
        return res;
    }

    auto cleanup_unpack = [&]() {
        std::string ignore;
        remove_tree_no_reparse(unpack_dir, ignore);
    };

    if (!extract_zip_with_system_tar(archive_path, unpack_dir, res.error)) {
        cleanup_unpack();
        return res;
    }

    res = install_mod_from_directory(unpack_dir, mods_dir, enable_override, moddata_root, default_mods_dir);
    cleanup_unpack();
    return res;
}

bool remove_installed_mod(const fs::path&    mods_dir,
                          const std::string& mod_id,
                          std::string&       out_error,
                          const fs::path&    moddata_root,
                          const fs::path&    default_mods_dir) {
    out_error.clear();
    const std::string key = fc::conflict::to_lower_ascii(trim_ascii(mod_id));
    if (!fc::state::is_valid_token(key)) {
        out_error = "Invalid mod_id token: " + mod_id;
        return false;
    }
    const fs::path target_dir = mods_dir / utf8_to_wide(key);
    std::error_code ec;
    if (!fs::exists(target_dir, ec) && !has_reparse_point(target_dir)) {
        out_error = "Mod is not installed: " + key;
        return false;
    }
    if (has_reparse_point(target_dir)) {
        out_error = "Refusing to remove reparse point: " + wide_to_utf8(target_dir.wstring());
        return false;
    }

    if (!fs::is_directory(target_dir, ec) || !fs::is_regular_file(target_dir / L"mod.json", ec)) {
        out_error = "Not an installed mod directory";
        return false;
    }
    std::vector<std::string> current;
    bool explicit_list = false;
    if (!read_enabled_mods(mods_dir, current, explicit_list, out_error, moddata_root, default_mods_dir)) return false;
    std::set<std::string> enabled_set(current.begin(), current.end());
    const bool update_list = explicit_list && enabled_set.erase(key) > 0;
    std::vector<std::string> next(enabled_set.begin(), enabled_set.end());
    const auto backup = mods_dir / (L".backup_" + utf8_to_wide(key) + L"_" + unique_suffix());
    if (!MoveFileExW(target_dir.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH)) {
        out_error = "Cannot stage mod removal (GetLastError=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (update_list && !write_enabled_mods_atomic(mods_dir, next, out_error, moddata_root, default_mods_dir)) {
        if (!MoveFileExW(backup.c_str(), target_dir.c_str(), MOVEFILE_WRITE_THROUGH))
            out_error += "; rollback failed, payload retained at " + wide_to_utf8(backup.wstring());
        return false;
    }
    return remove_tree_no_reparse(backup, out_error);
}

} // namespace fc::modmgr
