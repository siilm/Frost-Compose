#include "core/pe_info.hpp"
#include "core/memory.hpp"

#include <bcrypt.h>

#include <cstdio>
#include <cstring>

namespace fc::pe {

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                           nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), needed);
    return out;
}

bool compute_file_sha256(const std::wstring& file_path, std::string& out_hex, uint64_t* out_size) {
    out_hex.clear();
    if (out_size) *out_size = 0;

    HANDLE hFile = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fsize{};
    if (GetFileSizeEx(hFile, &fsize) && out_size) {
        *out_size = static_cast<uint64_t>(fsize.QuadPart);
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;

    do {
        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) break;
        DWORD hash_obj_size = 0;
        DWORD cb_data = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hash_obj_size),
                              sizeof(hash_obj_size), &cb_data, 0) != 0) break;

        std::vector<UCHAR> hash_obj(hash_obj_size);
        if (BCryptCreateHash(hAlg, &hHash, hash_obj.data(), hash_obj_size, nullptr, 0, 0) != 0) break;

        std::vector<UCHAR> buf(1024 * 1024);
        DWORD bytes_read = 0;
        bool read_ok = true;
        while (ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) && bytes_read > 0) {
            if (BCryptHashData(hHash, buf.data(), bytes_read, 0) != 0) {
                read_ok = false;
                break;
            }
        }
        if (!read_ok) break;

        UCHAR digest[32]{};
        if (BCryptFinishHash(hHash, digest, sizeof(digest), 0) != 0) break;

        char hex[65]{};
        for (size_t i = 0; i < sizeof(digest); ++i) {
            std::snprintf(hex + i * 2, 3, "%02X", digest[i]);
        }
        out_hex.assign(hex, 64);
        ok = true;
    } while (false);

    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hFile);
    return ok;
}

bool inspect_module(HMODULE module, ModuleFingerprint& out, bool include_sha256) {
    out = ModuleFingerprint{};
    if (!module) {
        module = GetModuleHandleW(nullptr);
    }
    if (!module) {
        return false;
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(module);
    out.image_base = base;

    wchar_t path_buf[MAX_PATH * 4]{};
    const DWORD path_len = GetModuleFileNameW(module, path_buf, static_cast<DWORD>(std::size(path_buf)));
    if (path_len > 0 && path_len < std::size(path_buf)) {
        std::wstring full_path(path_buf, path_len);
        out.file_path_utf8 = wide_to_utf8(full_path);
        const size_t slash = out.file_path_utf8.find_last_of("\\/");
        out.module_name = (slash == std::string::npos)
            ? out.file_path_utf8
            : out.file_path_utf8.substr(slash + 1);

        if (include_sha256) {
            compute_file_sha256(full_path, out.sha256_hex, &out.file_size);
        } else {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(full_path.c_str(), GetFileExInfoStandard, &fad)) {
                out.file_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            }
        }
    }

    IMAGE_DOS_HEADER dos{};
    if (!fc::mem::safe_read(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    IMAGE_NT_HEADERS64 nt{};
    if (!fc::mem::safe_read(base + static_cast<uintptr_t>(dos.e_lfanew), nt) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    out.size_of_image = nt.OptionalHeader.SizeOfImage;
    out.time_date_stamp = nt.FileHeader.TimeDateStamp;
    out.entry_point_rva = nt.OptionalHeader.AddressOfEntryPoint;

    const uintptr_t sec_table = base + static_cast<uintptr_t>(dos.e_lfanew) +
        offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;

    const uint16_t num_sections = nt.FileHeader.NumberOfSections;
    out.sections.reserve(num_sections);

    for (uint16_t i = 0; i < num_sections; ++i) {
        IMAGE_SECTION_HEADER sh{};
        if (!fc::mem::safe_read(sec_table + static_cast<uintptr_t>(i) * sizeof(IMAGE_SECTION_HEADER), sh)) {
            break;
        }
        char name_buf[9]{};
        std::memcpy(name_buf, sh.Name, 8);
        SectionInfo si{};
        si.name = name_buf;
        si.virtual_address = sh.VirtualAddress;
        si.virtual_size = sh.Misc.VirtualSize != 0 ? sh.Misc.VirtualSize : sh.SizeOfRawData;
        si.characteristics = sh.Characteristics;
        si.is_executable = (sh.Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE)) != 0;
        si.is_readable = (sh.Characteristics & IMAGE_SCN_MEM_READ) != 0;
        out.sections.push_back(std::move(si));
    }

    return true;
}

} // namespace fc::pe
