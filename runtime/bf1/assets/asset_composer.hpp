#pragma once

#include "../../core/pe_info.hpp"
#include "../typeinfo/typeinfo_types.hpp"
#include "../world/world_service.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fc::bf1::assets {

enum class AssetRuleKind : uint8_t {
    ReplaceWeapon = 0,
    ReplaceSoldierPart = 1,
    AddSoldierPart = 2,
};

struct LoadedMeshEntry {
    std::string name;
    std::string short_name;
    uintptr_t   mesh_set_va = 0;
    uintptr_t   variation_va = 0;
    uint32_t    name_hash = 0;
    uint32_t    mesh_type = 0;   // 0=Rigid, 1=Skinned, 2=Composite
    uint32_t    bone_count = 0;  // lod0 + 0xA4 (bones for Skinned, parts for Composite)
    uint32_t    lod_count = 0;
};

struct WeaponMeshSlotInfo {
    uint32_t    index = 0;
    uintptr_t   entry_va = 0;
    std::string mesh_name;
    uintptr_t   mesh_set_0 = 0;
    uintptr_t   mesh_set_1 = 0;
    uintptr_t   variation_0 = 0;
    uintptr_t   variation_1 = 0;
    uint32_t    mesh_type = 0;
    uint32_t    bone_count = 0;
    uint32_t    handle_0 = 0xFFFFFFFFu;
    uint32_t    handle_1 = 0xFFFFFFFFu;
};

struct SoldierWeaponInfo {
    uintptr_t                       weapon_va = 0;
    bool                            is_active = false;
    std::string                     name;
    std::string                     blueprint;
    std::vector<WeaponMeshSlotInfo> entries_1p;
    std::vector<WeaponMeshSlotInfo> entries_3p;
};

struct SoldierPartInfo {
    uint32_t    index = 0;
    uintptr_t   entry_va = 0;
    std::string asset_name;
    std::string mesh_name;
    uintptr_t   mesh_asset_va = 0;
    uintptr_t   mesh_set_va = 0;
    uintptr_t   variation_va = 0;
    uint32_t    mesh_type = 0;
    uint32_t    bone_count = 0;
    uint32_t    mesh_handle = 0xFFFFFFFFu;
};

struct SoldierAssetsSnapshot {
    uintptr_t                      soldier_va = 0;
    uintptr_t                      active_weapon_va = 0;
    uintptr_t                      customization_va = 0;
    uint32_t                       part_capacity = 0;
    uint32_t                       part_count = 0;
    std::vector<SoldierPartInfo>   parts;
    std::vector<SoldierWeaponInfo> weapons;
};

struct AssetRule {
    uint64_t      id = 0;
    AssetRuleKind kind = AssetRuleKind::ReplaceWeapon;
    std::string   match;       // weapon name/bp ("active" supported) OR soldier part substring
    int32_t       part_index = -1;
    std::string   view = "both"; // "1p" | "3p" | "both" (for ReplaceWeapon)
    std::string   target_mesh; // substring of LoadedMeshEntry::name
    bool          allow_cross_type = false;
};

struct AssetApplySummary {
    uint32_t weapons_replaced = 0;
    uint32_t parts_replaced = 0;
    uint32_t parts_added = 0;
    uint32_t target_misses = 0;
    uint32_t type_mismatches = 0;
};

// M3-L1 AssetComposer:
// Discovers BF1's global MeshSet registry & MeshVariationManager via AOB scan,
// inspects local soldier character parts and 1P/3P weapons, and performs
// reversible engine-thread mesh/variation replacements and part additions.
// Strict DAG: depends only on core/, typeinfo/, and read-only world/.
class AssetComposer {
public:
    bool init(const fc::pe::ModuleFingerprint& host_fp,
              fc::bf1::world::WorldService* world_service);
    void shutdown();

    bool is_ready() const noexcept { return ready_; }

    // Pure helpers (unit-testable without BF1 process)
    static bool        parse_rule_kind(const std::string& s, AssetRuleKind& out_kind);
    static const char* rule_kind_to_string(AssetRuleKind kind) noexcept;
    static const char* mesh_type_to_string(uint32_t mesh_type) noexcept;
    static bool        icase_contains(const std::string& haystack, const std::string& needle);
    static bool        is_root_level_bundle_path(const std::string& bundle_name);

    // Engine-thread read APIs
    std::vector<LoadedMeshEntry> list_loaded_meshes_on_engine_thread(
        const std::string& filter,
        size_t max_results) const;

    // L2 SuperBundle / On-Demand Bundle Loading APIs (safe to call from IPC worker thread;
    // never block the DX11 render thread while ResourceLoader streams GPU resources!).
    bool is_bundle_loader_ready() const noexcept {
        return resource_mgr_ptr_va_ != 0 && rm_load_bundle_va_ != 0 && rm_is_ticket_done_va_ != 0;
    }

    std::vector<std::string> list_registered_superbundles(const std::string& filter) const;
    std::vector<std::string> list_mounted_superbundles() const;

    bool mount_superbundle(const std::string& superbundle_name,
                           std::string& out_err);

    bool load_bundle_blocking(const std::string& bundle_name,
                              uint16_t compartment_id,
                              uint32_t timeout_ms,
                              bool allow_level_bundle,
                              uint32_t& out_ticket,
                              bool& out_completed,
                              std::string& out_err);

    bool find_loaded_mesh_on_engine_thread(
        const std::string& substr,
        LoadedMeshEntry& out_entry) const;

    bool inspect_soldier_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        SoldierAssetsSnapshot& out_snap) const;

    // Declarative rule management (thread-safe)
    uint64_t               add_rule(AssetRule rule);
    bool                   remove_rule(uint64_t rule_id);
    void                   clear_rules();
    std::vector<AssetRule> list_rules() const;

    // Engine-thread mutation APIs (reversible)
    bool replace_weapon_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        const std::string& weapon_match,
        const std::string& view,
        const std::string& target_mesh,
        bool allow_cross_type,
        uint32_t& out_slots_mutated,
        std::string& out_resolved_mesh,
        std::string& out_err);

    bool replace_soldier_part_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        const std::string& part_match,
        int32_t part_index,
        const std::string& target_mesh,
        bool allow_cross_type,
        uint32_t& out_parts_mutated,
        std::string& out_resolved_mesh,
        std::string& out_err);

    bool add_soldier_part_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        const std::string& target_mesh,
        bool allow_cross_type,
        uint32_t& out_new_index,
        std::string& out_resolved_mesh,
        std::string& out_err);

    AssetApplySummary apply_rules_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog);

    size_t restore_all_on_engine_thread();
    size_t mutated_count() const;

    // Called from frame callback on level change to clear stale addresses.
    void on_level_changed_engine_thread(const std::string& new_level_name);

private:
    struct OriginalWeaponEntry {
        uintptr_t variation_0 = 0;
        uintptr_t variation_1 = 0;
        uintptr_t mesh_set_0 = 0;
        uintptr_t mesh_set_1 = 0;
    };

    struct OriginalPartEntry {
        uintptr_t mesh_asset = 0;
        uintptr_t mesh_set = 0;
        uintptr_t variation = 0;
    };

    struct OriginalPartCount {
        uintptr_t cust_va = 0;
        uint32_t  original_count = 0;
    };

    bool      read_mesh_set_info(uintptr_t mesh_set_va, LoadedMeshEntry& out) const;
    uintptr_t lookup_variation_for_hash(uint32_t name_hash) const;

    fc::bf1::world::WorldService* world_service_ = nullptr;
    uintptr_t                     mesh_set_registry_ptr_va_ = 0; // &g_MeshSetRegistry (RVA 0x39E7080)
    uintptr_t                     variation_mgr_ptr_va_ = 0;     // &g_MeshVariationManager (RVA 0x39E6B90)
    uintptr_t                     resource_mgr_ptr_va_ = 0;      // &g_ResourceManager (RVA 0x3767478)
    uintptr_t                     rm_load_bundle_va_ = 0;        // ResourceManager::loadBundle (RVA 0x362600)
    uintptr_t                     rm_is_ticket_done_va_ = 0;     // ResourceManager::isTicketDone (RVA 0x3631F0)
    bool                          ready_ = false;

    mutable std::mutex            mu_;
    uint64_t                      next_rule_id_ = 1;
    std::vector<AssetRule>        rules_;
    std::string                   last_level_name_;

    std::unordered_map<uintptr_t, OriginalWeaponEntry> orig_weapon_entries_;
    std::unordered_map<uintptr_t, OriginalPartEntry>   orig_part_entries_;
    std::unordered_map<uintptr_t, OriginalPartCount>   orig_part_counts_;
};

} // namespace fc::bf1::assets
