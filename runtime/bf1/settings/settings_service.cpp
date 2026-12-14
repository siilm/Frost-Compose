#include "bf1/settings/settings_service.hpp"

#include "core/json_mini.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"

#include <algorithm>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <unordered_set>

namespace fc::bf1::settings {

namespace {

// Verified unique AOB on bf1_no_drm.exe (build 5161504, RVA 0x2ED177, match_count == 1):
//   +00: 48 8D 15 ?? ?? ?? ??   lea rdx, [ServerSettings_TypeInfo]
//   +07: 48 8B 0D ?? ?? ?? ??   mov rcx, [g_SettingsManager]
//   +14: E8 ?? ?? ?? ??         call SettingsManager::getSettings
//   +19: 48 89 05 ?? ?? ?? ??   mov [cached_ServerSettings], rax
//   +26: 80 B8 42 01 00 00 00   cmp byte ptr [rax+0x142], 0
constexpr const char* kSettingsManagerAob =
    "48 8D 15 ? ? ? ? 48 8B 0D ? ? ? ? E8 ? ? ? ? 48 89 05 ? ? ? ? 80 B8 42 01 00 00 00";

// Verified g_SettingsManager eastl::hash_map<TypeInfo*, SystemSettings*> offsets (Phase 0):
constexpr uintptr_t kSmTypeMapBucketsOffset = 0xA8;
constexpr uintptr_t kSmTypeMapNBucketsOffset = 0xB0;
constexpr uintptr_t kSmTypeMapNElemsOffset   = 0xB4;

constexpr uint32_t kMaxReasonableBuckets = 16384u;
constexpr uint32_t kMaxChainNodesPerBucket = 64u;

std::string hex_u64(uint64_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return buf;
}

} // namespace

bool SettingsService::init(const fc::pe::ModuleFingerprint& mod) {
    shutdown();
    image_base_ = mod.image_base;

    const auto scan = fc::scan::scan_module_unique(mod, "SettingsManager_GetSettings", kSettingsManagerAob);
    if (!scan.ok) {
        fc::log::warn("settings", "SettingsManager_GetSettings AOB did not uniquely match", {
            {"match_count", std::to_string(scan.match_count)}
        });
        return false;
    }

    const uintptr_t site = scan.address;
    uintptr_t sm_global = 0;
    uintptr_t get_fn = 0;
    if (!fc::scan::resolve_rip_rel(site + 7, 3, 7, sm_global) ||
        !fc::scan::resolve_rip_rel(site + 14, 1, 5, get_fn)) {
        fc::log::error("settings", "failed to resolve SettingsManager RIP-relative targets");
        return false;
    }

    sm_global_ptr_va_ = sm_global;
    sm_global_ptr_rva_ = (sm_global >= mod.image_base) ? (sm_global - mod.image_base) : 0;
    get_settings_fn_va_ = get_fn;
    ready_ = true;

    fc::log::info("settings", "SettingsManager resolved via unique AOB", {
        {"site_rva", hex_u64(site - mod.image_base)},
        {"global_rva", hex_u64(sm_global_ptr_rva_)},
        {"get_fn_rva", hex_u64(get_fn >= mod.image_base ? (get_fn - mod.image_base) : 0)},
        {"instance", hex_u64(settings_manager_instance())}
    });
    return true;
}

void SettingsService::shutdown() {
    ready_ = false;
    image_base_ = 0;
    sm_global_ptr_va_ = 0;
    sm_global_ptr_rva_ = 0;
    get_settings_fn_va_ = 0;
}

uintptr_t SettingsService::settings_manager_instance() const {
    if (!ready_ || !sm_global_ptr_va_) return 0;
    uintptr_t sm = 0;
    if (!fc::mem::safe_read(sm_global_ptr_va_, sm) || !fc::mem::is_canonical_user_ptr(sm)) {
        return 0;
    }
    return sm;
}

bool SettingsService::list_settings(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                    std::vector<SettingsInstanceEntry>& out_entries) const {
    out_entries.clear();
    const uintptr_t sm = settings_manager_instance();
    if (!sm) return false;

    uintptr_t buckets = 0;
    uint32_t nbuckets = 0;
    if (!fc::mem::safe_read(sm + kSmTypeMapBucketsOffset, buckets) ||
        !fc::mem::safe_read(sm + kSmTypeMapNBucketsOffset, nbuckets)) {
        return false;
    }
    if (!fc::mem::is_canonical_user_ptr(buckets) || nbuckets == 0 || nbuckets > kMaxReasonableBuckets) {
        return false;
    }

    // Map TypeInfo VA -> TypeEntry* for O(1) lookup
    std::unordered_map<uintptr_t, const fc::bf1::rtti::TypeEntry*> by_va;
    by_va.reserve(catalog.types.size());
    for (const auto& t : catalog.types) {
        if (t.type_info_va) {
            by_va[t.type_info_va] = &t;
        }
    }

    std::unordered_set<uintptr_t> visited_nodes;
    for (uint32_t b = 0; b < nbuckets; ++b) {
        uintptr_t node = 0;
        if (!fc::mem::safe_read(buckets + static_cast<uintptr_t>(b) * sizeof(uintptr_t), node)) {
            continue;
        }
        uint32_t guard = 0;
        while (fc::mem::is_canonical_user_ptr(node) && guard++ < kMaxChainNodesPerBucket) {
            if (!visited_nodes.insert(node).second) break;

            uintptr_t ti_va = 0;
            uintptr_t inst_va = 0;
            uintptr_t next_va = 0;
            if (!fc::mem::safe_read(node + 0x00, ti_va) ||
                !fc::mem::safe_read(node + 0x08, inst_va) ||
                !fc::mem::safe_read(node + 0x10, next_va)) {
                break;
            }

            if (fc::mem::is_canonical_user_ptr(ti_va) && fc::mem::is_canonical_user_ptr(inst_va)) {
                SettingsInstanceEntry entry{};
                entry.type_info_va = ti_va;
                entry.instance_va = inst_va;

                auto it = by_va.find(ti_va);
                if (it != by_va.end()) {
                    entry.type_name = it->second->name;
                    entry.total_size = it->second->total_size;
                    entry.field_count = static_cast<uint16_t>(it->second->fields.size());
                } else {
                    uintptr_t info_va = 0;
                    uintptr_t name_va = 0;
                    if (fc::mem::safe_read(ti_va, info_va) &&
                        fc::mem::is_canonical_user_ptr(info_va) &&
                        fc::mem::safe_read(info_va, name_va)) {
                        fc::mem::safe_read_cstr(name_va, entry.type_name, 128);
                    }
                }
                if (!entry.type_name.empty()) {
                    out_entries.push_back(std::move(entry));
                }
            }
            node = next_va;
        }
    }

    std::sort(out_entries.begin(), out_entries.end(),
              [](const SettingsInstanceEntry& a, const SettingsInstanceEntry& b) {
                  return a.type_name < b.type_name;
              });
    return true;
}

bool SettingsService::find_settings(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                    std::string_view type_name,
                                    SettingsInstanceEntry& out_entry) const {
    out_entry = SettingsInstanceEntry{};
    if (type_name.empty()) return false;

    const auto* te = catalog.find_by_name(type_name);
    const uintptr_t target_ti_va = te ? te->type_info_va : 0;

    std::vector<SettingsInstanceEntry> all;
    if (!list_settings(catalog, all)) return false;

    for (const auto& e : all) {
        if ((target_ti_va != 0 && e.type_info_va == target_ti_va) || e.type_name == type_name) {
            out_entry = e;
            return true;
        }
    }
    return false;
}

bool SettingsService::inspect_settings_json(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                            std::string_view type_name,
                                            std::string& out_json,
                                            std::string& out_err) const {
    if (!ready_) {
        out_err = "SettingsManager is not initialized";
        return false;
    }

    SettingsInstanceEntry entry{};
    if (!find_settings(catalog, type_name, entry)) {
        out_err = "settings object not found: " + std::string(type_name);
        return false;
    }

    const auto* te = catalog.find_by_name(entry.type_name);
    if (!te) {
        out_err = "TypeInfo metadata not found for: " + entry.type_name;
        return false;
    }

    // Collect full field hierarchy (super -> derived)
    std::vector<const fc::bf1::rtti::TypeEntry*> chain;
    const fc::bf1::rtti::TypeEntry* cur = te;
    std::unordered_set<uintptr_t> seen;
    while (cur && seen.insert(cur->type_info_va).second && chain.size() < 16) {
        chain.push_back(cur);
        cur = cur->super_name.empty() ? nullptr : catalog.find_by_name(cur->super_name);
    }
    std::reverse(chain.begin(), chain.end());

    std::ostringstream oss;
    oss << "{\"name\":" << fc::json::quote(entry.type_name)
        << ",\"type_info_va\":" << fc::json::quote(hex_u64(entry.type_info_va))
        << ",\"instance_va\":" << fc::json::quote(hex_u64(entry.instance_va))
        << ",\"size\":" << te->total_size
        << ",\"fields\":[";

    bool first = true;
    for (const auto* cls : chain) {
        for (const auto& f : cls->fields) {
            const uintptr_t field_addr = entry.instance_va + f.offset;
            if (!first) oss << ",";
            first = false;

            oss << "{\"name\":" << fc::json::quote(f.name)
                << ",\"type\":" << fc::json::quote(f.field_type_name)
                << ",\"offset\":" << f.offset
                << ",\"value\":";

            if (f.field_type_name == "Boolean") {
                uint8_t v = 0;
                if (fc::mem::safe_read(field_addr, v)) {
                    oss << (v != 0 ? "true" : "false");
                } else {
                    oss << "null";
                }
            } else if (f.field_type_name == "Int32") {
                int32_t v = 0;
                if (fc::mem::safe_read(field_addr, v)) oss << v;
                else oss << "null";
            } else if (f.field_type_name == "Uint32") {
                uint32_t v = 0;
                if (fc::mem::safe_read(field_addr, v)) oss << v;
                else oss << "null";
            } else if (f.field_type_name == "Int16") {
                int16_t v = 0;
                if (fc::mem::safe_read(field_addr, v)) oss << v;
                else oss << "null";
            } else if (f.field_type_name == "Uint16") {
                uint16_t v = 0;
                if (fc::mem::safe_read(field_addr, v)) oss << v;
                else oss << "null";
            } else if (f.field_type_name == "Float32") {
                float v = 0.0f;
                if (fc::mem::safe_read(field_addr, v)) {
                    if (v == v && v > -1e30f && v < 1e30f) {
                        oss << std::fixed << std::setprecision(4) << v;
                    } else {
                        oss << "null";
                    }
                } else {
                    oss << "null";
                }
            } else if (f.field_type_name == "CString") {
                uintptr_t sp = 0;
                std::string s;
                if (fc::mem::safe_read(field_addr, sp)) {
                    if (sp == 0) {
                        oss << "\"\"";
                    } else if (fc::mem::safe_read_cstr(sp, s, 256)) {
                        oss << fc::json::quote(s);
                    } else {
                        oss << "null";
                    }
                } else {
                    oss << "null";
                }
            } else {
                // Unknown/enum/pointer: report raw 32-bit hex if readable
                uint32_t raw32 = 0;
                if (fc::mem::safe_read(field_addr, raw32)) {
                    oss << raw32;
                } else {
                    oss << "null";
                }
            }
            oss << "}";
        }
    }

    oss << "]}";
    out_json = oss.str();
    return true;
}

} // namespace fc::bf1::settings
