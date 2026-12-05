#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace fc::mem {

struct MemoryRegion {
    uintptr_t base = 0;
    size_t    size = 0;
    uint32_t  protect = 0;
    bool      executable = false;
    bool      readable = false;
};

/* Validates canonical Windows x64 user-mode address range. */
constexpr bool is_canonical_user_ptr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

/* Kernel-guarded read (ReadProcessMemory on current process) — crash-free under MinGW x64 without VEH conflicts. */
bool safe_read_bytes(uintptr_t addr, void* out_buf, size_t size) noexcept;

template <typename T>
bool safe_read(uintptr_t addr, T& out) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "safe_read<T> requires trivially copyable T");
    return safe_read_bytes(addr, &out, sizeof(T));
}

/* Reads a null-terminated ASCII/UTF-8 string safely across page boundaries. */
bool safe_read_cstr(uintptr_t addr, std::string& out, size_t max_len = 256);

/* Enumerates committed readable (and optionally only executable) regions within [range_start, range_start + range_size). */
std::vector<MemoryRegion> query_regions(uintptr_t range_start, size_t range_size, bool executable_only = false);

} // namespace fc::mem
