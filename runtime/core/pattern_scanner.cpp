#include "core/pattern_scanner.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace fc::scan {

namespace {

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string hex_addr(uintptr_t addr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

} // namespace

bool parse_ida_pattern(std::string_view pattern_str, CompiledPattern& out) {
    out.bytes.clear();
    out.mask.clear();

    size_t i = 0;
    const size_t n = pattern_str.size();
    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(pattern_str[i]))) {
            ++i;
        }
        if (i >= n) break;

        size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(pattern_str[i]))) {
            ++i;
        }
        std::string_view tok = pattern_str.substr(start, i - start);
        if (tok == "?" || tok == "??") {
            out.bytes.push_back(0);
            out.mask.push_back(0);
        } else if (tok.size() == 2) {
            const int hi = hex_val(tok[0]);
            const int lo = hex_val(tok[1]);
            if (hi < 0 || lo < 0) {
                out.bytes.clear();
                out.mask.clear();
                return false;
            }
            out.bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
            out.mask.push_back(1);
        } else {
            out.bytes.clear();
            out.mask.clear();
            return false;
        }
    }

    return out.valid();
}

std::vector<uintptr_t> scan_buffer(const uint8_t* data, size_t size, uintptr_t base_va, const CompiledPattern& pat) {
    std::vector<uintptr_t> hits;
    if (!data || !pat.valid() || size < pat.bytes.size()) {
        return hits;
    }

    const size_t plen = pat.bytes.size();
    const size_t limit = size - plen;

    // Pick first non-wildcard anchor byte for fast skip.
    size_t anchor = 0;
    bool has_anchor = false;
    for (size_t j = 0; j < plen; ++j) {
        if (pat.mask[j] != 0) {
            anchor = j;
            has_anchor = true;
            break;
        }
    }

    if (!has_anchor) {
        return hits; // Reject all-wildcard patterns
    }

    const uint8_t anchor_byte = pat.bytes[anchor];
    for (size_t i = 0; i <= limit; ++i) {
        if (data[i + anchor] != anchor_byte) {
            continue;
        }
        bool matched = true;
        for (size_t j = 0; j < plen; ++j) {
            if (pat.mask[j] != 0 && data[i + j] != pat.bytes[j]) {
                matched = false;
                break;
            }
        }
        if (matched) {
            hits.push_back(base_va + i);
        }
    }
    return hits;
}

std::vector<uintptr_t> scan_range(uintptr_t start, size_t size, const CompiledPattern& pat, bool executable_only) {
    std::vector<uintptr_t> hits;
    if (!pat.valid() || size < pat.bytes.size()) {
        return hits;
    }

    const auto regions = fc::mem::query_regions(start, size, executable_only);
    constexpr size_t kChunkSize = 4 * 1024 * 1024; // 4 MiB chunks with overlap
    const size_t overlap = pat.bytes.size() > 1 ? pat.bytes.size() - 1 : 0;
    std::vector<uint8_t> buf;

    for (const auto& reg : regions) {
        if (reg.size < pat.bytes.size()) continue;
        size_t offset = 0;
        while (offset < reg.size) {
            const size_t to_read = std::min(kChunkSize, reg.size - offset);
            if (to_read < pat.bytes.size()) break;
            buf.resize(to_read);
            if (fc::mem::safe_read_bytes(reg.base + offset, buf.data(), to_read)) {
                auto chunk_hits = scan_buffer(buf.data(), to_read, reg.base + offset, pat);
                for (uintptr_t h : chunk_hits) {
                    if (hits.empty() || hits.back() != h) {
                        hits.push_back(h);
                    }
                }
            }
            if (offset + to_read >= reg.size) break;
            offset += (to_read > overlap) ? (to_read - overlap) : to_read;
        }
    }
    return hits;
}

std::vector<uintptr_t> scan_module_exec(const fc::pe::ModuleFingerprint& mod, const CompiledPattern& pat) {
    std::vector<uintptr_t> hits;
    if (!pat.valid() || mod.image_base == 0) {
        return hits;
    }

    bool any_exec_section = false;
    for (const auto& sec : mod.sections) {
        if (!sec.is_executable || sec.virtual_size == 0) continue;
        any_exec_section = true;
        auto sec_hits = scan_range(mod.image_base + sec.virtual_address, sec.virtual_size, pat, false);
        hits.insert(hits.end(), sec_hits.begin(), sec_hits.end());
    }

    // Fallback: if PE sections were stripped/obfuscated, query executable pages directly.
    if (!any_exec_section && mod.size_of_image > 0) {
        hits = scan_range(mod.image_base, mod.size_of_image, pat, true);
    }

    std::sort(hits.begin(), hits.end());
    hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
    return hits;
}

UniqueScanResult scan_module_unique(const fc::pe::ModuleFingerprint& mod,
                                    std::string_view pattern_name,
                                    std::string_view ida_pattern) {
    UniqueScanResult res{};
    CompiledPattern pat;
    if (!parse_ida_pattern(ida_pattern, pat)) {
        fc::log::error("scanner", "invalid AOB pattern syntax", {
            {"pattern", std::string(pattern_name)}
        });
        return res;
    }

    const auto hits = scan_module_exec(mod, pat);
    res.match_count = hits.size();
    if (hits.size() == 1) {
        res.ok = true;
        res.address = hits[0];
        fc::log::info("scanner", "pattern matched uniquely", {
            {"pattern", std::string(pattern_name)},
            {"va", hex_addr(res.address)},
            {"rva", hex_addr(res.address - mod.image_base)}
        });
    } else {
        fc::log::warn("scanner", "pattern unique match failed (fail-closed)", {
            {"pattern", std::string(pattern_name)},
            {"matches", std::to_string(hits.size())}
        });
    }
    return res;
}

bool resolve_rip_rel(uintptr_t instr_addr, size_t disp_offset, size_t instr_size, uintptr_t& out_target) {
    out_target = 0;
    int32_t disp = 0;
    if (!fc::mem::safe_read(instr_addr + disp_offset, disp)) {
        return false;
    }
    const int64_t next_rip = static_cast<int64_t>(instr_addr + instr_size);
    const int64_t target = next_rip + static_cast<int64_t>(disp);
    if (target <= 0) {
        return false;
    }
    out_target = static_cast<uintptr_t>(target);
    return fc::mem::is_canonical_user_ptr(out_target);
}

} // namespace fc::scan
