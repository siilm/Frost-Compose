#pragma once

#include "core/pe_info.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fc::scan {

struct CompiledPattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> mask; // 1 = exact match, 0 = wildcard
    bool valid() const noexcept { return !bytes.empty() && bytes.size() == mask.size(); }
};

struct UniqueScanResult {
    bool      ok = false;
    uintptr_t address = 0;
    size_t    match_count = 0;
};

/* Parses IDA-style byte pattern such as "48 8B 05 ? ? ? ?" or "48 8B 05 ?? ?? ?? ??". */
bool parse_ida_pattern(std::string_view pattern_str, CompiledPattern& out);

/* Scans a raw memory buffer in-process (caller guarantees buffer validity). */
std::vector<uintptr_t> scan_buffer(const uint8_t* data, size_t size, uintptr_t base_va, const CompiledPattern& pat);

/* Safely scans a virtual memory range (copies via safe_read / VirtualQuery readable pages). */
std::vector<uintptr_t> scan_range(uintptr_t start, size_t size, const CompiledPattern& pat, bool executable_only = false);

/* Scans all executable sections of a module (never hardcodes ".text"). */
std::vector<uintptr_t> scan_module_exec(const fc::pe::ModuleFingerprint& mod, const CompiledPattern& pat);

/* Enforces match_count == 1 (fail-closed on 0 or >1 matches, logs pattern name and count). */
UniqueScanResult scan_module_unique(const fc::pe::ModuleFingerprint& mod,
                                    std::string_view pattern_name,
                                    std::string_view ida_pattern);

/* Resolves an x64 RIP-relative target: instr_addr + instr_size + *(int32_t*)(instr_addr + disp_offset). */
bool resolve_rip_rel(uintptr_t instr_addr, size_t disp_offset, size_t instr_size, uintptr_t& out_target);

} // namespace fc::scan
