#include "core/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace fc::mem {

namespace {

bool is_protect_readable(DWORD protect) noexcept {
    if ((protect & PAGE_GUARD) || (protect & PAGE_NOACCESS)) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_READONLY ||
           base == PAGE_READWRITE ||
           base == PAGE_WRITECOPY ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

bool is_protect_executable(DWORD protect) noexcept {
    if ((protect & PAGE_GUARD) || (protect & PAGE_NOACCESS)) {
        return false;
    }
    const DWORD base = protect & 0xFFu;
    return base == PAGE_EXECUTE ||
           base == PAGE_EXECUTE_READ ||
           base == PAGE_EXECUTE_READWRITE ||
           base == PAGE_EXECUTE_WRITECOPY;
}

} // namespace

bool safe_read_bytes(uintptr_t addr, void* out_buf, size_t size) noexcept {
    if (!out_buf || size == 0) {
        return false;
    }
    if (!is_canonical_user_ptr(addr)) {
        return false;
    }
    if (addr > UINTPTR_MAX - size) {
        return false;
    }
    const uintptr_t end = addr + size - 1;
    if (!is_canonical_user_ptr(end)) {
        return false;
    }

    SIZE_T bytes_read = 0;
    const BOOL ok = ReadProcessMemory(
        GetCurrentProcess(),
        reinterpret_cast<LPCVOID>(addr),
        out_buf,
        size,
        &bytes_read
    );
    return ok != FALSE && bytes_read == size;
}

bool safe_read_cstr(uintptr_t addr, std::string& out, size_t max_len) {
    out.clear();
    if (!is_canonical_user_ptr(addr) || max_len == 0) {
        return false;
    }

    constexpr size_t kPageSize = 4096;
    char chunk[64]{};
    size_t total = 0;
    uintptr_t cur = addr;

    while (total < max_len) {
        if (!is_canonical_user_ptr(cur)) {
            out.clear();
            return false;
        }
        const size_t page_rem = kPageSize - (static_cast<size_t>(cur) & (kPageSize - 1));
        const size_t want = std::min({sizeof(chunk), max_len - total, page_rem});

        if (!safe_read_bytes(cur, chunk, want)) {
            out.clear();
            return false;
        }

        const void* nul = std::memchr(chunk, '\0', want);
        if (nul != nullptr) {
            const size_t len = static_cast<size_t>(static_cast<const char*>(nul) - chunk);
            out.append(chunk, len);
            return true;
        }

        out.append(chunk, want);
        total += want;
        cur += want;
    }

    // String exceeded max_len without a NUL terminator: treat as invalid/unterminated.
    out.clear();
    return false;
}

std::vector<MemoryRegion> query_regions(uintptr_t range_start, size_t range_size, bool executable_only) {
    std::vector<MemoryRegion> result;
    if (!is_canonical_user_ptr(range_start) || range_size == 0) {
        return result;
    }
    const uintptr_t range_end = (range_start > UINTPTR_MAX - range_size)
        ? 0x00007FFFFFFEFFFFULL
        : range_start + range_size;

    uintptr_t cur = range_start;
    while (cur < range_end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const uintptr_t region_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = region_base + mbi.RegionSize;
        if (region_end <= cur) {
            break;
        }

        if (mbi.State == MEM_COMMIT) {
            const bool readable = is_protect_readable(mbi.Protect);
            const bool executable = is_protect_executable(mbi.Protect);
            if (readable && (!executable_only || executable)) {
                const uintptr_t clipped_start = std::max(cur, region_base);
                const uintptr_t clipped_end = std::min(range_end, region_end);
                if (clipped_end > clipped_start) {
                    result.push_back(MemoryRegion{
                        clipped_start,
                        static_cast<size_t>(clipped_end - clipped_start),
                        static_cast<uint32_t>(mbi.Protect),
                        executable,
                        readable
                    });
                }
            }
        }
        cur = region_end;
    }
    return result;
}

} // namespace fc::mem
