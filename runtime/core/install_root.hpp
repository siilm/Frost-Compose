#pragma once
#include <filesystem>
#include <cwchar>

namespace fc {
inline std::filesystem::path install_root(const std::filesystem::path& binary_dir) {
    const auto leaf = binary_dir.filename();
    return _wcsicmp(leaf.c_str(), L"bin") == 0 || _wcsicmp(leaf.c_str(), L"build") == 0
        ? binary_dir.parent_path() : binary_dir;
}
} // namespace fc
