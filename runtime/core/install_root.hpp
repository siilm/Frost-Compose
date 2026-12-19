#pragma once

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <filesystem>
#include <string>

namespace fc {

inline std::filesystem::path install_root(const std::filesystem::path& binary_dir) {
    std::error_code ec;
    auto normalized = binary_dir.lexically_normal();
    while (normalized.has_relative_path() && normalized.filename().empty()) {
        normalized = normalized.parent_path();
    }
    const auto leaf = normalized.filename();
    if (_wcsicmp(leaf.c_str(), L"bin") == 0 || _wcsicmp(leaf.c_str(), L"build") == 0) {
        normalized = normalized.parent_path();
    }
    const auto canon = std::filesystem::weakly_canonical(normalized, ec);
    return ec ? normalized : canon;
}

inline bool current_module_dir(std::filesystem::path& out_dir, std::string& out_error) {
    static const wchar_t anchor = 0;
    HMODULE module = nullptr;
    out_dir.clear();
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            &anchor, &module)) {
        out_error = "cannot locate FC module directory";
        return false;
    }
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (n == 0 || n >= path.size()) {
        out_error = "cannot resolve FC module file path";
        return false;
    }
    path.resize(n);
    out_dir = std::filesystem::path(path).parent_path();
    return true;
}

inline bool resolve_install_root(std::filesystem::path& out_root, std::string& out_error) {
    std::filesystem::path bin_dir;
    out_root.clear();
    if (!current_module_dir(bin_dir, out_error)) {
        return false;
    }
    out_root = install_root(bin_dir);
    return !out_root.empty();
}

inline std::string normalize_path_key(const std::filesystem::path& p) {
    if (p.empty()) return {};
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(p, ec);
    if (ec) {
        norm = std::filesystem::absolute(p, ec);
        if (ec) norm = p;
        norm = norm.lexically_normal();
    }
    const std::wstring w = norm.generic_wstring();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (out.size() > 1 && out.back() == '/') {
        if (out.size() == 3 && out[1] == ':') break; // keep "c:/"
        out.pop_back();
    }
    return out;
}

inline bool has_link_component(std::filesystem::path p) {
    for (; !p.empty() && p.has_relative_path(); p = p.parent_path()) {
        const DWORD attrs = GetFileAttributesW(p.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
    }
    return false;
}

inline bool paths_overlap(const std::filesystem::path& a, const std::filesystem::path& b) {
    const std::string ka = normalize_path_key(a);
    const std::string kb = normalize_path_key(b);
    if (ka.empty() || kb.empty()) return false;
    if (ka == kb) return true;
    auto is_inside = [](const std::string& parent, const std::string& child) {
        if (child.size() <= parent.size()) return false;
        if (child.compare(0, parent.size(), parent) != 0) return false;
        return parent.back() == '/' || child[parent.size()] == '/';
    };
    return is_inside(ka, kb) || is_inside(kb, ka);
}

} // namespace fc
