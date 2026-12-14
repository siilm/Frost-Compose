#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace fc::bf1::rtti {

namespace {

bool is_plausible_type_name(std::string_view s, bool allow_empty = false) noexcept {
    if (s.empty()) return allow_empty;
    if (s.size() > 200) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

bool read_type_node_name(uintptr_t type_info_va, std::string& out_name,
                         RawTypeInfo* out_raw = nullptr, RawTypeInfoData* out_data = nullptr,
                         bool allow_empty_name = true) {
    RawTypeInfo raw{};
    if (!fc::mem::safe_read(type_info_va, raw)) return false;
    if (!fc::mem::is_canonical_user_ptr(raw.info_data_ptr)) return false;

    RawTypeInfoData data{};
    if (!fc::mem::safe_read(raw.info_data_ptr, data)) return false;
    if (!fc::mem::is_canonical_user_ptr(data.name_ptr)) return false;

    if (!fc::mem::safe_read_cstr(data.name_ptr, out_name, 200)) return false;
    if (!is_plausible_type_name(out_name, allow_empty_name)) return false;

    if (out_raw) *out_raw = raw;
    if (out_data) *out_data = data;
    return true;
}

size_t measure_forward_chain(uintptr_t start_va, size_t max_steps) {
    std::unordered_set<uintptr_t> seen;
    uintptr_t cur = start_va;
    size_t count = 0;

    while (cur != 0 && count < max_steps) {
        if (!seen.insert(cur).second) break;
        RawTypeInfo raw{};
        std::string name;
        if (!read_type_node_name(cur, name, &raw)) {
            break;
        }
        ++count;
        cur = raw.next_ptr;
    }
    return count;
}

std::string bytes_to_hex(uintptr_t va, size_t len) {
    std::vector<uint8_t> buf(len);
    if (!fc::mem::safe_read_bytes(va, buf.data(), len)) {
        return {};
    }
    std::string out;
    out.reserve(len * 3);
    char tmp[4]{};
    for (size_t i = 0; i < len; ++i) {
        std::snprintf(tmp, sizeof(tmp), i + 1 < len ? "%02X " : "%02X", buf[i]);
        out += tmp;
    }
    return out;
}

std::string hex_u64_plain(uint64_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

// Scans readable regions in [range_start, range_start + range_size) for exact byte occurrences of a NUL-terminated string.
std::vector<uintptr_t> find_cstr_addresses(uintptr_t range_start, size_t range_size, const std::string& needle) {
    fc::scan::CompiledPattern pat;
    pat.bytes.assign(needle.begin(), needle.end());
    pat.bytes.push_back(0); // Include NUL terminator
    pat.mask.assign(pat.bytes.size(), 1);
    return fc::scan::scan_range(range_start, range_size, pat, false);
}

// Finds 8-byte-aligned slots inside readable regions whose uint64_t value matches any target in `targets`.
std::vector<uintptr_t> find_qword_refs(const std::vector<fc::mem::MemoryRegion>& regions,
                                       const std::unordered_set<uintptr_t>& targets) {
    std::vector<uintptr_t> hits;
    if (targets.empty()) return hits;

    constexpr size_t kChunk = 2 * 1024 * 1024;
    std::vector<uint8_t> buf;

    for (const auto& reg : regions) {
        size_t off = 0;
        while (off < reg.size) {
            const size_t want = std::min(kChunk, reg.size - off);
            if (want < sizeof(uint64_t)) break;
            buf.resize(want);
            if (fc::mem::safe_read_bytes(reg.base + off, buf.data(), want)) {
                const uintptr_t chunk_va = reg.base + off;
                const size_t align_adj = (8 - (chunk_va & 7)) & 7;
                for (size_t i = align_adj; i + sizeof(uint64_t) <= want; i += 8) {
                    uint64_t val = 0;
                    std::memcpy(&val, buf.data() + i, sizeof(val));
                    if (targets.count(static_cast<uintptr_t>(val)) != 0) {
                        hits.push_back(chunk_va + i);
                    }
                }
            }
            off += want;
        }
    }
    return hits;
}

// Walks backwards from a known TypeInfo node to the head of the linked list in a single O(N) pass.
uintptr_t backtrack_to_list_head(const std::vector<fc::mem::MemoryRegion>& regions,
                                 uintptr_t range_start,
                                 size_t range_size,
                                 uintptr_t known_node_va) {
    const uintptr_t range_end = range_start + range_size;

    // Single pass: collect every valid TypeInfo node's (m_Next -> node_va) edge across readable regions.
    std::unordered_map<uintptr_t, uintptr_t> prev_map;
    prev_map.reserve(16384);

    constexpr size_t kChunk = 2 * 1024 * 1024;
    std::vector<uint8_t> buf;
    for (const auto& reg : regions) {
        size_t off = 0;
        while (off < reg.size) {
            const size_t want = std::min(kChunk, reg.size - off);
            if (want < 16) break;
            buf.resize(want);
            if (fc::mem::safe_read_bytes(reg.base + off, buf.data(), want)) {
                const uintptr_t chunk_va = reg.base + off;
                const size_t align_adj = (8 - (chunk_va & 7)) & 7;
                for (size_t i = align_adj; i + 16 <= want; i += 8) {
                    uint64_t info_ptr = 0;
                    uint64_t next_ptr = 0;
                    std::memcpy(&info_ptr, buf.data() + i, 8);
                    std::memcpy(&next_ptr, buf.data() + i + 8, 8);

                    // Fast filter: both pointers must be 8-byte aligned and inside the target module/range.
                    if ((info_ptr & 7) != 0 || (next_ptr & 7) != 0) continue;
                    if (info_ptr < range_start || info_ptr >= range_end) continue;
                    if (next_ptr < range_start || next_ptr >= range_end) continue;
                    if (next_ptr == chunk_va + i) continue;

                    // Secondary filter: validate TypeInfoData header before accepting as TypeInfo predecessor.
                    RawTypeInfoData cand_data{};
                    if (!fc::mem::safe_read(static_cast<uintptr_t>(info_ptr), cand_data)) continue;
                    if (cand_data.name_ptr < range_start || cand_data.name_ptr >= range_end) continue;

                    std::string name;
                    if (!fc::mem::safe_read_cstr(static_cast<uintptr_t>(cand_data.name_ptr), name, 200)) continue;
                    if (name.empty()) {
                        // Only real anonymous ArrayTypeInfo nodes (flags == 0x0041, total_size == 8) have empty names;
                        // prevents stepping past the true list head onto g_FirstTypeInfo - 8.
                        if (cand_data.flags != 0x0041u || cand_data.total_size != 8u) {
                            continue;
                        }
                    } else if (!is_plausible_type_name(name, false)) {
                        continue;
                    }
                    prev_map[static_cast<uintptr_t>(next_ptr)] = chunk_va + i;
                }
            }
            off += want;
        }
    }

    uintptr_t head = known_node_va;
    std::unordered_set<uintptr_t> visited_back;
    visited_back.insert(head);

    while (true) {
        auto it = prev_map.find(head);
        if (it == prev_map.end() || !visited_back.insert(it->second).second) {
            break;
        }
        head = it->second;
    }

    return head;
}

// Scans executable regions of mod for RIP-relative x64 instructions referencing target_va.
std::vector<CodeReferenceHit> find_rip_rel_code_refs(const fc::pe::ModuleFingerprint& mod, uintptr_t target_va, size_t max_hits = 16) {
    std::vector<CodeReferenceHit> hits;
    if (mod.image_base == 0 || target_va == 0) return hits;

    auto exec_regions = fc::mem::query_regions(mod.image_base, mod.size_of_image, true);
    if (exec_regions.empty()) {
        for (const auto& sec : mod.sections) {
            if (!sec.is_executable || sec.virtual_size < 7) continue;
            auto r = fc::mem::query_regions(mod.image_base + sec.virtual_address, sec.virtual_size, false);
            exec_regions.insert(exec_regions.end(), r.begin(), r.end());
        }
    }

    constexpr size_t kChunk = 4 * 1024 * 1024;
    std::vector<uint8_t> buf;

    for (const auto& reg : exec_regions) {
        size_t off = 0;
        while (off < reg.size && hits.size() < max_hits) {
            const size_t want = std::min(kChunk, reg.size - off);
            if (want < 7) break;
            buf.resize(want);
            if (fc::mem::safe_read_bytes(reg.base + off, buf.data(), want)) {
                const uintptr_t chunk_va = reg.base + off;
                for (size_t i = 0; i + 7 <= want && hits.size() < max_hits; ++i) {
                    const uint8_t rex = buf[i];
                    const uint8_t op = buf[i + 1];
                    const uint8_t modrm = buf[i + 2];
                    // Match 7-byte REX.W/R MOV/LEA/CMP r64, [rip + disp32] or [rip + disp32], r64
                    if ((rex == 0x48 || rex == 0x4C) &&
                        (op == 0x8B || op == 0x8D || op == 0x89 || op == 0x39 || op == 0x3B) &&
                        ((modrm & 0xC7) == 0x05)) {
                        int32_t disp = 0;
                        std::memcpy(&disp, buf.data() + i + 3, sizeof(disp));
                        const int64_t next_rip = static_cast<int64_t>(chunk_va + i + 7);
                        if (static_cast<uintptr_t>(next_rip + disp) == target_va) {
                            CodeReferenceHit hit{};
                            hit.instr_va = chunk_va + i;
                            hit.instr_rva = hit.instr_va - mod.image_base;
                            hit.target_va = target_va;
                            hit.target_rva = target_va - mod.image_base;
                            hit.bytes_hex = bytes_to_hex(hit.instr_va, 24);
                            hits.push_back(std::move(hit));
                        }
                    }
                }
            }
            if (off + want >= reg.size) break;
            off += want - 6;
        }
    }
    return hits;
}

} // namespace

const TypeEntry* TypeInfoCatalog::find_by_name(std::string_view name) const {
    auto it = by_name.find(std::string(name));
    if (it == by_name.end() || it->second >= types.size()) return nullptr;
    return &types[it->second];
}

const TypeEntry* TypeInfoCatalog::find_by_class_id(uint16_t class_id) const {
    auto it = by_class_id.find(class_id);
    if (it == by_class_id.end() || it->second >= types.size()) return nullptr;
    return &types[it->second];
}

bool walk_typeinfo_list(uintptr_t first_type_info_va, TypeInfoCatalog& out_catalog, size_t max_nodes) {
    out_catalog.types.clear();
    out_catalog.by_name.clear();
    out_catalog.by_class_id.clear();

    if (!fc::mem::is_canonical_user_ptr(first_type_info_va)) {
        return false;
    }

    std::unordered_set<uintptr_t> visited;
    visited.reserve(8192);
    out_catalog.types.reserve(8192);

    uintptr_t cur = first_type_info_va;
    while (cur != 0 && out_catalog.types.size() < max_nodes) {
        if (!visited.insert(cur).second) {
            fc::log::warn("typeinfo", "cycle detected in TypeInfo list; stopping walk", {
                {"va", hex_u64_plain(cur)},
                {"count", std::to_string(out_catalog.types.size())}
            });
            break;
        }

        RawTypeInfo raw{};
        RawTypeInfoData data{};
        std::string name;
        if (!read_type_node_name(cur, name, &raw, &data)) {
            RawTypeInfo diag_raw{};
            fc::mem::safe_read(cur, diag_raw);
            fc::log::warn("typeinfo", "invalid TypeInfo node encountered; stopping walk", {
                {"va", hex_u64_plain(cur)},
                {"count", std::to_string(out_catalog.types.size())},
                {"node_hex", bytes_to_hex(cur, 32)},
                {"infodata_hex", fc::mem::is_canonical_user_ptr(diag_raw.info_data_ptr)
                    ? bytes_to_hex(diag_raw.info_data_ptr, 32) : std::string("invalid")}
            });
            break;
        }

        // For anonymous ArrayTypeInfo (m_Name == "", basic_type == 4), resolve element type at +0x20 for readability
        if (name.empty() && basic_type_code(data.flags) == 4u) {
            uint64_t elem_type_va = 0;
            if (fc::mem::safe_read(raw.info_data_ptr + 0x20, elem_type_va) &&
                fc::mem::is_canonical_user_ptr(elem_type_va)) {
                std::string elem_name;
                if (read_type_node_name(elem_type_va, elem_name, nullptr, nullptr, false) && !elem_name.empty()) {
                    name = elem_name + "[]";
                }
            }
            if (name.empty()) {
                name = "<anon_array_" + hex_u64_plain(cur) + ">";
            }
        }

        TypeEntry entry{};
        entry.name = std::move(name);
        entry.type_info_va = cur;
        entry.info_data_va = raw.info_data_ptr;
        entry.next_va = raw.next_ptr;
        entry.flags = data.flags;
        entry.basic_type = basic_type_code(data.flags);
        entry.total_size = data.total_size;
        entry.alignment = data.alignment;
        entry.declared_field_count = data.field_count;
        entry.runtime_id = raw.runtime_id;

        if (entry.basic_type == kBasicTypeClass) {
            RawClassInfo ci{};
            if (fc::mem::safe_read(cur, ci)) {
                entry.is_class = true;
                entry.super_va = ci.super_ptr;
                entry.default_instance_va = ci.default_instance;
                entry.class_id = ci.class_id;
                entry.last_sub_class_id = ci.last_sub_class_id;

                if (fc::mem::is_canonical_user_ptr(ci.super_ptr)) {
                    std::string super_name;
                    if (read_type_node_name(ci.super_ptr, super_name)) {
                        entry.super_name = std::move(super_name);
                    }
                }

                // Read declared FieldInfoData array from ClassInfoData if valid and reasonable
                RawClassInfoData cid{};
                if (fc::mem::safe_read(raw.info_data_ptr, cid) &&
                    fc::mem::is_canonical_user_ptr(cid.fields_ptr) &&
                    data.field_count > 0 && data.field_count <= 1024) {
                    entry.fields.reserve(data.field_count);
                    for (uint16_t fi = 0; fi < data.field_count; ++fi) {
                        RawFieldInfoData fraw{};
                        const uintptr_t fva = cid.fields_ptr + static_cast<uintptr_t>(fi) * sizeof(RawFieldInfoData);
                        if (!fc::mem::safe_read(fva, fraw)) break;
                        std::string fname;
                        if (!fc::mem::safe_read_cstr(fraw.name_ptr, fname, 128) || !is_plausible_type_name(fname, false)) {
                            // Stop gracefully if layout differs; avoids bogus garbage fields
                            entry.fields.clear();
                            break;
                        }
                        FieldEntry fe{};
                        fe.name = std::move(fname);
                        fe.flags = fraw.flags;
                        fe.offset = fraw.field_offset;
                        fe.field_type_va = fraw.field_type_ptr;
                        if (fc::mem::is_canonical_user_ptr(fraw.field_type_ptr)) {
                            RawTypeInfo ft_raw{};
                            RawTypeInfoData ft_data{};
                            if (read_type_node_name(fraw.field_type_ptr, fe.field_type_name, &ft_raw, &ft_data, true) &&
                                fe.field_type_name.empty() && basic_type_code(ft_data.flags) == 4u) {
                                uint64_t elem_va = 0;
                                std::string elem_name;
                                if (fc::mem::safe_read(ft_raw.info_data_ptr + 0x20, elem_va) &&
                                    read_type_node_name(elem_va, elem_name, nullptr, nullptr, false) &&
                                    !elem_name.empty()) {
                                    fe.field_type_name = elem_name + "[]";
                                }
                            }
                        }
                        entry.fields.push_back(std::move(fe));
                    }
                }
            }
        }

        const size_t idx = out_catalog.types.size();
        out_catalog.by_name[entry.name] = idx;
        if (entry.is_class && entry.class_id != 0) {
            out_catalog.by_class_id[entry.class_id] = idx;
        }
        out_catalog.types.push_back(std::move(entry));

        cur = raw.next_ptr;
    }

    return !out_catalog.types.empty();
}

bool discover_in_memory_range(uintptr_t range_start,
                              size_t range_size,
                              TypeInfoCatalog& out_catalog,
                              const std::vector<std::string>& anchor_names,
                              size_t min_chain_len) {
    out_catalog = TypeInfoCatalog{};
    if (range_size == 0 || !fc::mem::is_canonical_user_ptr(range_start)) {
        return false;
    }

    const std::vector<std::string> anchors = anchor_names.empty()
        ? std::vector<std::string>{
            "ClientSoldierEntity",
            "ClientVehicleEntity",
            "StaticModelGroupEntityData",
            "SoldierWeaponUnlockAsset",
            "EntityData",
            "DataContainer"
          }
        : anchor_names;

    const auto all_readable = fc::mem::query_regions(range_start, range_size, false);
    if (all_readable.empty()) {
        return false;
    }

    // Prefer non-executable data regions first (avoids scanning ~150MB of packed/code sections).
    std::vector<fc::mem::MemoryRegion> data_regions;
    for (const auto& r : all_readable) {
        if (!r.executable) {
            data_regions.push_back(r);
        }
    }
    const auto& scan_regions = data_regions.empty() ? all_readable : data_regions;

    fc::log::info("typeinfo", "probe scan regions prepared", {
        {"all_readable", std::to_string(all_readable.size())},
        {"data_regions", std::to_string(data_regions.size())},
        {"code_head_hex", bytes_to_hex(range_start + 0x1000, 8)}
    });

    uintptr_t best_node = 0;
    size_t best_chain_len = 0;
    std::string best_anchor;

    for (const auto& anchor : anchors) {
        std::vector<uintptr_t> str_vas;
        fc::scan::CompiledPattern str_pat;
        str_pat.bytes.assign(anchor.begin(), anchor.end());
        str_pat.bytes.push_back(0);
        str_pat.mask.assign(str_pat.bytes.size(), 1);
        for (const auto& reg : scan_regions) {
            auto h = fc::scan::scan_range(reg.base, reg.size, str_pat, false);
            str_vas.insert(str_vas.end(), h.begin(), h.end());
        }
        if (str_vas.empty()) {
            str_vas = find_cstr_addresses(range_start, range_size, anchor);
        }
        if (str_vas.empty()) {
            fc::log::debug("typeinfo", "anchor string not found", {{"anchor", anchor}});
            continue;
        }

        std::unordered_set<uintptr_t> str_set(str_vas.begin(), str_vas.end());
        auto info_data_candidates = find_qword_refs(all_readable, str_set);
        if (info_data_candidates.empty()) {
            fc::log::debug("typeinfo", "no TypeInfoData refs for anchor", {
                {"anchor", anchor},
                {"str_hits", std::to_string(str_vas.size())},
                {"first_str_va", hex_u64_plain(str_vas[0])}
            });
            continue;
        }

        std::unordered_set<uintptr_t> data_set(info_data_candidates.begin(), info_data_candidates.end());
        auto type_info_candidates = find_qword_refs(all_readable, data_set);
        fc::log::info("typeinfo", "anchor candidate summary", {
            {"anchor", anchor},
            {"str_hits", std::to_string(str_vas.size())},
            {"infodata_hits", std::to_string(info_data_candidates.size())},
            {"typeinfo_hits", std::to_string(type_info_candidates.size())},
            {"first_infodata", hex_u64_plain(info_data_candidates[0])},
            {"first_typeinfo", type_info_candidates.empty() ? std::string("0x0") : hex_u64_plain(type_info_candidates[0])}
        });

        for (uintptr_t node_va : type_info_candidates) {
            const size_t chain_len = measure_forward_chain(node_va, std::max<size_t>(min_chain_len * 2, 128));
            fc::log::debug("typeinfo", "candidate chain probe", {
                {"node_va", hex_u64_plain(node_va)},
                {"chain_len", std::to_string(chain_len)},
                {"node_hex", bytes_to_hex(node_va, 32)}
            });
            if (chain_len >= min_chain_len && chain_len > best_chain_len) {
                best_chain_len = chain_len;
                best_node = node_va;
                best_anchor = anchor;
            }
        }

        if (best_node != 0) {
            break;
        }
    }

    if (best_node == 0) {
        fc::log::warn("typeinfo", "live discovery probe did not locate any valid TypeInfo chain");
        return false;
    }

    const uintptr_t head_va = backtrack_to_list_head(all_readable, range_start, range_size, best_node);
    out_catalog.discovery.found = true;
    out_catalog.discovery.method = "live_probe";
    out_catalog.discovery.first_type_info_va = head_va;
    out_catalog.discovery.sample_class_name = best_anchor;
    out_catalog.discovery.sample_typeinfo_hex = bytes_to_hex(best_node, 0x58);

    RawTypeInfo sample_raw{};
    if (fc::mem::safe_read(best_node, sample_raw) && fc::mem::is_canonical_user_ptr(sample_raw.info_data_ptr)) {
        out_catalog.discovery.sample_infodata_hex = bytes_to_hex(sample_raw.info_data_ptr, 0x40);
    }

    // Locate global variable(s) holding head_va (g_FirstTypeInfo)
    std::unordered_set<uintptr_t> head_set{head_va};
    auto head_refs = find_qword_refs(all_readable, head_set);
    if (!head_refs.empty()) {
        out_catalog.discovery.first_type_info_ptr_va = head_refs[0];
    }

    return walk_typeinfo_list(head_va, out_catalog);
}

struct VerifiedTypeInfoAob {
    const char* name;
    const char* pattern;
    size_t      disp_offset;
    size_t      instr_size;
};

constexpr VerifiedTypeInfoAob kVerifiedTypeInfoAobs[] = {
    // Primary (bf1_no_drm.exe 5161504): TypeInfo list walk (RVA 0x366EC9 -> g_FirstTypeInfo RVA 0x3764488)
    {"FirstTypeInfo_Walk",  "48 8B 35 ? ? ? ? 48 8B C6 48 85 F6 0F 84 ? ? ? ? 45 33 E4", 3, 7},
    // Secondary (bf1_no_drm.exe 5161504): GetTypeInfoCount (RVA 0x367560 -> g_FirstTypeInfo RVA 0x3764488)
    {"FirstTypeInfo_Count", "48 8B 0D ? ? ? ? 33 C0 48 85 C9 74 0D 66 90 48 8B 49 08 FF C0", 3, 7},
    {nullptr, nullptr, 0, 0}
};

size_t count_typeinfo_nodes_fast(uintptr_t head_va, size_t max_steps) {
    if (!fc::mem::is_canonical_user_ptr(head_va)) return 0;
    uintptr_t cur = head_va;
    size_t count = 0;
    while (cur != 0 && count < max_steps) {
        RawTypeInfo raw{};
        if (!fc::mem::safe_read(cur, raw) || !fc::mem::is_canonical_user_ptr(raw.info_data_ptr)) {
            break;
        }
        ++count;
        if (raw.next_ptr == cur) break;
        cur = raw.next_ptr;
    }
    return count;
}

bool probe_typeinfo_list_state(const fc::pe::ModuleFingerprint& mod,
                               uintptr_t& out_ptr_va,
                               uintptr_t& out_head_va,
                               size_t& out_count,
                               size_t max_steps) {
    out_ptr_va = 0;
    out_head_va = 0;
    out_count = 0;
    if (mod.image_base == 0 || mod.size_of_image == 0) {
        return false;
    }

    for (const auto& entry : kVerifiedTypeInfoAobs) {
        if (!entry.pattern) break;
        const auto scan = fc::scan::scan_module_unique(mod, entry.name, entry.pattern);
        if (!scan.ok) continue;
        uintptr_t ptr_va = 0;
        if (!fc::scan::resolve_rip_rel(scan.address, entry.disp_offset, entry.instr_size, ptr_va)) {
            continue;
        }
        uintptr_t head_va = 0;
        fc::mem::safe_read(ptr_va, head_va);
        out_ptr_va = ptr_va;
        out_head_va = head_va;
        out_count = head_va ? count_typeinfo_nodes_fast(head_va, max_steps) : 0;
        return true;
    }
    return false;
}

bool discover_and_build_catalog(const fc::pe::ModuleFingerprint& mod,
                                TypeInfoCatalog& out_catalog,
                                const std::vector<std::string>& anchor_names,
                                size_t min_chain_len) {
    out_catalog = TypeInfoCatalog{};
    if (mod.image_base == 0 || mod.size_of_image == 0) {
        return false;
    }

    fc::log::info("typeinfo", "starting FirstTypeInfo discovery", {
        {"module", mod.module_name},
        {"base", hex_u64_plain(mod.image_base)},
        {"size", hex_u64_plain(mod.size_of_image)}
    });

    // Step 1: Verified AOB table
    for (const auto& entry : kVerifiedTypeInfoAobs) {
        if (!entry.pattern) break;
        const auto scan = fc::scan::scan_module_unique(mod, entry.name, entry.pattern);
        if (scan.ok) {
            uintptr_t ptr_va = 0;
            uintptr_t head_va = 0;
            if (fc::scan::resolve_rip_rel(scan.address, entry.disp_offset, entry.instr_size, ptr_va) &&
                fc::mem::safe_read(ptr_va, head_va) &&
                measure_forward_chain(head_va, min_chain_len) >= min_chain_len) {
                out_catalog.discovery.found = true;
                out_catalog.discovery.method = "aob";
                out_catalog.discovery.first_type_info_va = head_va;
                out_catalog.discovery.first_type_info_ptr_va = ptr_va;
                out_catalog.discovery.first_type_info_ptr_rva = ptr_va - mod.image_base;
                return walk_typeinfo_list(head_va, out_catalog);
            }
        }
    }

    // Step 2: Live in-process M0 discovery probe
    if (!discover_in_memory_range(mod.image_base, mod.size_of_image, out_catalog, anchor_names, min_chain_len)) {
        return false;
    }

    if (out_catalog.discovery.first_type_info_va != 0) {
        // Check all candidate global pointers holding first_type_info_va and prefer one with executable code refs
        const auto all_readable = fc::mem::query_regions(mod.image_base, mod.size_of_image, false);
        std::unordered_set<uintptr_t> head_set{out_catalog.discovery.first_type_info_va};
        const auto head_refs = find_qword_refs(all_readable, head_set);
        fc::log::info("typeinfo", "head pointer candidates found", {
            {"count", std::to_string(head_refs.size())}
        });
        for (size_t i = 0; i < head_refs.size() && i < 8; ++i) {
            const uintptr_t ref_va = head_refs[i];
            if (ref_va < mod.image_base || ref_va >= mod.image_base + mod.size_of_image) continue;
            auto crefs = find_rip_rel_code_refs(mod, ref_va);
            fc::log::info("typeinfo", "checked head pointer candidate", {
                {"ptr_rva", hex_u64_plain(ref_va - mod.image_base)},
                {"code_refs", std::to_string(crefs.size())}
            });
            if (!crefs.empty()) {
                out_catalog.discovery.first_type_info_ptr_va = ref_va;
                out_catalog.discovery.first_type_info_ptr_rva = ref_va - mod.image_base;
                out_catalog.discovery.code_refs = std::move(crefs);
                break;
            }
        }
        if (out_catalog.discovery.first_type_info_ptr_rva == 0 &&
            out_catalog.discovery.first_type_info_ptr_va >= mod.image_base &&
            out_catalog.discovery.first_type_info_ptr_va < mod.image_base + mod.size_of_image) {
            out_catalog.discovery.first_type_info_ptr_rva =
                out_catalog.discovery.first_type_info_ptr_va - mod.image_base;
        }
    }

    fc::log::info("typeinfo", "TypeInfo catalog built", {
        {"method", out_catalog.discovery.method},
        {"count", std::to_string(out_catalog.types.size())},
        {"head_va", hex_u64_plain(out_catalog.discovery.first_type_info_va)},
        {"global_ptr_rva", hex_u64_plain(out_catalog.discovery.first_type_info_ptr_rva)},
        {"code_refs", std::to_string(out_catalog.discovery.code_refs.size())}
    });

    for (const auto& cref : out_catalog.discovery.code_refs) {
        fc::log::info("typeinfo", "FirstTypeInfo code ref candidate", {
            {"instr_rva", hex_u64_plain(cref.instr_rva)},
            {"bytes", cref.bytes_hex}
        });
    }

    return true;
}

bool dump_catalog_to_json(const TypeInfoCatalog& catalog,
                          const fc::pe::ModuleFingerprint* mod,
                          const std::wstring& output_path) {
    std::error_code ec;
    std::filesystem::path p(output_path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }

    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }

    ofs << "{\n";
    if (mod) {
        ofs << "  \"module\": {\n"
            << "    \"name\": " << fc::json::quote(mod->module_name) << ",\n"
            << "    \"path\": " << fc::json::quote(mod->file_path_utf8) << ",\n"
            << "    \"file_size\": " << mod->file_size << ",\n"
            << "    \"sha256\": " << fc::json::quote(mod->sha256_hex) << ",\n"
            << "    \"image_base\": " << fc::json::hex_u64(mod->image_base) << ",\n"
            << "    \"size_of_image\": " << fc::json::hex_u64(mod->size_of_image) << ",\n"
            << "    \"time_date_stamp\": " << fc::json::hex_u64(mod->time_date_stamp) << "\n"
            << "  },\n";
    }

    ofs << "  \"discovery\": {\n"
        << "    \"found\": " << (catalog.discovery.found ? "true" : "false") << ",\n"
        << "    \"method\": " << fc::json::quote(catalog.discovery.method) << ",\n"
        << "    \"first_type_info_va\": " << fc::json::hex_u64(catalog.discovery.first_type_info_va) << ",\n"
        << "    \"first_type_info_ptr_va\": " << fc::json::hex_u64(catalog.discovery.first_type_info_ptr_va) << ",\n"
        << "    \"first_type_info_ptr_rva\": " << fc::json::hex_u64(catalog.discovery.first_type_info_ptr_rva) << ",\n"
        << "    \"sample_class_name\": " << fc::json::quote(catalog.discovery.sample_class_name) << ",\n"
        << "    \"sample_typeinfo_hex\": " << fc::json::quote(catalog.discovery.sample_typeinfo_hex) << ",\n"
        << "    \"sample_infodata_hex\": " << fc::json::quote(catalog.discovery.sample_infodata_hex) << ",\n"
        << "    \"code_refs\": [";

    for (size_t i = 0; i < catalog.discovery.code_refs.size(); ++i) {
        const auto& r = catalog.discovery.code_refs[i];
        ofs << (i == 0 ? "\n" : ",\n")
            << "      {\"instr_rva\": " << fc::json::hex_u64(r.instr_rva)
            << ", \"target_rva\": " << fc::json::hex_u64(r.target_rva)
            << ", \"bytes\": " << fc::json::quote(r.bytes_hex) << "}";
    }
    ofs << (catalog.discovery.code_refs.empty() ? "]\n" : "\n    ]\n")
        << "  },\n";

    ofs << "  \"key_classes\": {\n";
    static const char* kKeyClasses[] = {
        "ClientSoldierEntity",
        "ClientVehicleEntity",
        "StaticModelGroupEntityData",
        "SoldierWeaponUnlockAsset"
    };
    for (size_t i = 0; i < std::size(kKeyClasses); ++i) {
        const auto* te = catalog.find_by_name(kKeyClasses[i]);
        ofs << "    " << fc::json::quote(kKeyClasses[i]) << ": "
            << (te ? fc::json::hex_u64(te->type_info_va) : "null")
            << (i + 1 < std::size(kKeyClasses) ? ",\n" : "\n");
    }
    ofs << "  },\n";

    ofs << "  \"type_count\": " << catalog.types.size() << ",\n";
    ofs << "  \"types\": [\n";
    for (size_t i = 0; i < catalog.types.size(); ++i) {
        const auto& t = catalog.types[i];
        ofs << "    {"
            << "\"name\":" << fc::json::quote(t.name)
            << ",\"va\":" << fc::json::hex_u64(t.type_info_va)
            << ",\"data_va\":" << fc::json::hex_u64(t.info_data_va)
            << ",\"flags\":" << t.flags
            << ",\"basic_type\":" << t.basic_type
            << ",\"size\":" << t.total_size
            << ",\"align\":" << static_cast<unsigned>(t.alignment)
            << ",\"is_class\":" << (t.is_class ? "true" : "false");
        if (t.is_class) {
            ofs << ",\"class_id\":" << t.class_id
                << ",\"last_sub_class_id\":" << t.last_sub_class_id
                << ",\"super\":" << fc::json::quote(t.super_name)
                << ",\"default_instance\":" << fc::json::hex_u64(t.default_instance_va);
        }
        if (!t.fields.empty()) {
            ofs << ",\"fields\":[";
            for (size_t j = 0; j < t.fields.size(); ++j) {
                const auto& f = t.fields[j];
                ofs << (j == 0 ? "" : ",")
                    << "{\"name\":" << fc::json::quote(f.name)
                    << ",\"offset\":" << f.offset
                    << ",\"flags\":" << f.flags
                    << ",\"type\":" << fc::json::quote(f.field_type_name) << "}";
            }
            ofs << "]";
        }
        ofs << "}" << (i + 1 < catalog.types.size() ? ",\n" : "\n");
    }
    ofs << "  ]\n}\n";

    ofs.flush();
    return ofs.good();
}

} // namespace fc::bf1::rtti
