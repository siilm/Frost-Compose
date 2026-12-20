#pragma once

#include "core/pe_info.hpp"
#include "bf1/typeinfo/typeinfo_types.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fc::bf1::rtti {

struct FieldEntry {
    std::string name;
    uint16_t    flags = 0;
    uint16_t    offset = 0;
    uintptr_t   field_type_va = 0;
    std::string field_type_name;
};

struct TypeEntry {
    std::string             name;
    uintptr_t               type_info_va = 0;
    uintptr_t               info_data_va = 0;
    uintptr_t               next_va = 0;
    uint16_t                flags = 0;
    uint16_t                basic_type = 0;
    uint16_t                total_size = 0;
    uint16_t                alignment = 0;
    uint16_t                declared_field_count = 0;
    uint16_t                runtime_id = 0;

    // Populated when validated as ClassInfo
    bool                    is_class = false;
    uintptr_t               super_va = 0;
    std::string             super_name;
    uintptr_t               default_instance_va = 0;
    uint16_t                class_id = 0;
    uint16_t                last_sub_class_id = 0;
    std::vector<FieldEntry> fields;
};

struct CodeReferenceHit {
    uintptr_t   instr_va = 0;
    uint64_t    instr_rva = 0;
    uintptr_t   target_va = 0;
    uint64_t    target_rva = 0;
    std::string bytes_hex;
};

struct DiscoveryReport {
    bool                          found = false;
    std::string                   method; // "aob" or "live_probe" or "direct_head"
    uintptr_t                     first_type_info_va = 0;      // Head TypeInfo* value
    uintptr_t                     first_type_info_ptr_va = 0;  // Global variable holding Head TypeInfo*
    uint64_t                      first_type_info_ptr_rva = 0;
    std::vector<CodeReferenceHit> code_refs;
    std::string                   sample_class_name;
    std::string                   sample_typeinfo_hex;
    std::string                   sample_infodata_hex;
};

struct TypeInfoCatalog {
    DiscoveryReport                              discovery;
    std::vector<TypeEntry>                       types;
    std::unordered_map<std::string, size_t>      by_name;
    std::unordered_map<uint16_t, size_t>         by_class_id;

    const TypeEntry* find_by_name(std::string_view name) const;
    const TypeEntry* find_by_class_id(uint16_t class_id) const;
};

/*
 * Walks a Frostbite TypeInfo linked list starting at first_type_info_va.
 * Cycle-protected and safe_read-guarded; never dereferences raw pointers directly.
 */
bool walk_typeinfo_list(uintptr_t first_type_info_va,
                        TypeInfoCatalog& out_catalog,
                        size_t max_nodes = 100000);

/*
 * Lightweight probe of g_FirstTypeInfo global pointer & current node count via verified AOBs.
 * Used during startup on unpacked hosts (e.g. bf1_no_drm.exe 5161504) to verify CRT static
 * TypeInfo registration has stabilized before building the full reflection catalog.
 */
bool probe_typeinfo_list_state(const fc::pe::ModuleFingerprint& mod,
                               uintptr_t& out_ptr_va,
                               uintptr_t& out_head_va,
                               size_t& out_count,
                               size_t max_steps = 65536);

/*
 * Discovers FirstTypeInfo inside a loaded module (or explicit scan range for unit tests):
 * 1. Tries verified AOB patterns first (when registered).
 * 2. Falls back to M0 live discovery probe: locates known Frostbite anchor type names
 *    ("ClientSoldierEntity", "ClientVehicleEntity", "StaticModelGroupEntityData", "EntityData"),
 *    validates TypeInfo -> m_Next chain, walks backward to true list head, locates global pointer
 *    g_FirstTypeInfo, and records RIP-relative code references for AOB creation.
 */
bool discover_and_build_catalog(const fc::pe::ModuleFingerprint& mod,
                                TypeInfoCatalog& out_catalog,
                                const std::vector<std::string>& anchor_names = {},
                                size_t min_chain_len = 32);

/* Overload for synthetic in-memory range testing (no PE module needed). */
bool discover_in_memory_range(uintptr_t range_start,
                              size_t range_size,
                              TypeInfoCatalog& out_catalog,
                              const std::vector<std::string>& anchor_names,
                              size_t min_chain_len = 4);

/* Exports full RTTI catalog and discovery metadata to a UTF-8 JSON file. */
bool dump_catalog_to_json(const TypeInfoCatalog& catalog,
                          const fc::pe::ModuleFingerprint* mod,
                          const std::wstring& output_path);

} // namespace fc::bf1::rtti
