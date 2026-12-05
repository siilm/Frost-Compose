#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace fc::pe {

struct SectionInfo {
    std::string name;
    uint32_t    virtual_address = 0;
    uint32_t    virtual_size = 0;
    uint32_t    characteristics = 0;
    bool        is_executable = false;
    bool        is_readable = false;
};

struct ModuleFingerprint {
    std::string              module_name;
    std::string              file_path_utf8;
    uint64_t                 file_size = 0;
    std::string              sha256_hex;
    uintptr_t                image_base = 0;
    uint32_t                 size_of_image = 0;
    uint32_t                 time_date_stamp = 0;
    uint32_t                 entry_point_rva = 0;
    std::vector<SectionInfo> sections;
};

/* Computes SHA-256 hex digest of a file on disk using Windows CNG (BCrypt). */
bool compute_file_sha256(const std::wstring& file_path, std::string& out_hex, uint64_t* out_size = nullptr);

/* Extracts PE metadata, sections, and optional disk SHA-256 from a loaded module. */
bool inspect_module(HMODULE module, ModuleFingerprint& out, bool include_sha256 = true);

/* Helper to convert wide string to UTF-8. */
std::string wide_to_utf8(const std::wstring& ws);
std::wstring utf8_to_wide(const std::string& s);

} // namespace fc::pe
