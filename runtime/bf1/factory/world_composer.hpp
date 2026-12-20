#pragma once

#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "bf1/world/world_service.hpp"
#include "core/pe_info.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace fc::bf1::factory {

/*
 * BF1 Frostbite 3 scene & mesh layout offsets (see docs/reverse-engineering-notes.md for 5161504 verification status).
 */
struct VerifiedFactoryOffsets {
    /* SpatialEntity / ClientGameComponentEntity common layout */
    static constexpr size_t kEntityFlags       = 0x18;   // uint32_t (bit 23 = active/visible, bit 21 = physics active)
    static constexpr size_t kEntityData        = 0x30;   // EntityData*
    static constexpr size_t kEntityPhysicsComp = 0x80;   // ClientPhysicsComponent*

    /* SpatialEntity / ClientGameComponentEntity vtable slots */
    static constexpr size_t kVtOnEvent         = 6;      // void __fastcall(void* this, const EntityEvent* ev)
    static constexpr size_t kVtComputeBBox     = 25;     // void __fastcall(void* this, TransformAABB* out)
    static constexpr size_t kVtGetTransform    = 26;     // void __fastcall(void* this, Mat4* out)
    static constexpr size_t kVtSetTransform    = 27;     // void __fastcall(void* this, const Mat4* mat)

    /* EntityEvent hashes verified in ClientStaticModelEntity/ClientBreakableModelEntity::vt[6] (0x14612FD40) */
    static constexpr uint32_t kEventIdDisable  = 0xF90216B1u; // Hide visual mesh & deactivate
    static constexpr uint32_t kEventIdEnable   = 0x8BA423E4u; // Show/re-register visual mesh & activate

    /* ClientStaticModelEntity / StaticModelEntityData */
    static constexpr size_t kStaticModelDataMesh     = 0x98;  // MeshAsset*
    static constexpr size_t kStaticModelMeshModel    = 0x168; // MeshModel* (+0x00 MeshAsset*, +0x08 MeshSet*, +0x10 Params)
    static constexpr size_t kStaticModelRenderHandle = 0x1C4; // uint32_t handle in WorldRenderScene (0xFFFFFFFF when hidden)

    /* ClientBreakableModelEntity / BreakableModelEntityData */
    static constexpr size_t kBreakableDataMesh       = 0xA0;  // MeshAsset*
    static constexpr size_t kBreakableMeshModel      = 0xD0;  // MeshModel* (+0x00 CompositeMeshAsset*, +0x08 MeshSet*)

    /* ClientDynamicModelEntity / DynamicModelEntityData */
    static constexpr size_t kDynamicDataMesh         = 0x90;  // MeshAsset*

    /* Asset / MeshModel */
    static constexpr size_t kAssetNamePtr            = 0x10;  // const char* Name
    static constexpr size_t kMeshModelAsset          = 0x00;  // MeshAsset*
    static constexpr size_t kMeshModelMeshSet        = 0x08;  // MeshSet*

    /* Server world (world_id = 1) unencrypted entity list offset on Server* ClassInfo */
    static constexpr size_t kServerClassInfoListHead = 0x80; // ClassInfo + ((1 + 3) << 5)
    static constexpr size_t kEntityListNodeOffset    = 0x50; // Node sits at entity + 0x50

    /* ClientPhysicsComponent (StaticModel / BreakableModel / StaticModelGroup / Server equivalents) */
    static constexpr size_t kPhysBodyHandles         = 0x30;  // uint32_t* body_handles
    static constexpr size_t kPhysManager             = 0x58;  // PhysicsManager*
    static constexpr size_t kPhysBodyCount           = 0x60;  // uint16_t body_count
    static constexpr size_t kPhysSmgMeshVecBegin     = 0x68;  // RigidMeshEntity** begin (on SMG PhysicsComponent)
    static constexpr size_t kPhysSmgMeshVecEnd       = 0x70;  // RigidMeshEntity** end
    static constexpr size_t kPhysVtAddToWorld        = 27;    // void __fastcall(void* phys_comp) -> enables/adds Havok collision only
    static constexpr size_t kPhysVtRemoveFromWorld   = 28;    // void __fastcall(void* phys_comp) -> disables/removes Havok collision only
    static constexpr size_t kPhysVtIsInWorld         = 30;    // bool __fastcall(void* phys_comp)
    static constexpr size_t kPhysVtDisableBodies     = 32;    // void __fastcall(void* phys_comp)
    static constexpr size_t kPhysVtEnableBodies      = 33;    // void __fastcall(void* phys_comp)

    /* RigidMeshEntity / CompositeMeshEntity inside StaticModelGroup */
    static constexpr size_t kRmeTransform            = 0x10;  // Mat4 world transform (+0x40 = translation)
    static constexpr size_t kRmeMeshModel            = 0x60;  // MeshModel* (+0x00 MeshSet*, +0x10 MeshAsset*)
    static constexpr size_t kRmeMeshModelAsset       = 0x10;  // MeshAsset* inside SMG MeshModel
};

struct alignas(8) EntityEvent {
    uint64_t pad0 = 0;
    uint32_t event_id = 0;
    uint32_t pad1 = 0;
};

enum class RuleAction {
    Delete = 0,
    ReplaceMesh = 1,
    Move = 2,
    DisableCollision = 3
};

struct WorldRule {
    uint64_t    id = 0;
    RuleAction  action = RuleAction::Delete;
    std::string entity_class = "*";      // "ClientStaticModelEntity", "ClientBreakableModelEntity", or "*"
    std::string match_asset;             // Case-insensitive substring on MeshAsset name (or exact VA hex if prefixed "0x")
    bool        has_bounds = false;
    float       center[3] = {0.0f, 0.0f, 0.0f};
    float       radius = 0.0f;

    /* For ReplaceMesh (bundle-safe: resolved from active level's loaded MeshModels) */
    std::string replace_asset;

    /* For Move / optional post-replace offset */
    bool        has_offset = false;
    float       offset[3] = {0.0f, 0.0f, 0.0f};
    bool        has_target_pos = false;
    float       target_pos[3] = {0.0f, 0.0f, 0.0f};
};

struct NearbySceneObject {
    uintptr_t   entity_va = 0;
    std::string entity_class;
    std::string asset_name;
    float       pos[3] = {0.0f, 0.0f, 0.0f};
    float       distance = 0.0f;
    bool        active = true;
    bool        has_physics = false;
    bool        physics_in_world = false;
    uintptr_t   mesh_model_va = 0;
    int32_t     group_index = -1; // >= 0 for StaticModelGroup RigidMeshEntity sub-instances
};

struct LoadedMeshEntry {
    std::string asset_name;
    std::string entity_class;
    uintptr_t   mesh_model_va = 0;
    uintptr_t   mesh_asset_va = 0;
    uint32_t    instance_count = 0;
};

struct MutatedEntityRecord {
    uintptr_t             entity_va = 0;
    uintptr_t             paired_server_va = 0;
    std::string           entity_class;
    std::string           orig_asset_name;
    uintptr_t             orig_mesh_model_va = 0;
    fc::bf1::world::Mat4  orig_transform{};
    bool                  has_orig_transform = false;
    bool                  was_active = true;
    bool                  physics_moved = false;
    bool                  hidden = false;
    bool                  mesh_swapped = false;
    bool                  collision_disabled = false;
};

struct ApplyRulesSummary {
    uint32_t rules_evaluated = 0;
    uint32_t entities_matched = 0;
    uint32_t entities_deleted = 0;
    uint32_t entities_replaced = 0;
    uint32_t entities_moved = 0;
    uint32_t entities_collision_disabled = 0;
    uint32_t bundle_misses = 0;
};

/*
 * BF1 World Composer (Level 2 Section 3.4):
 * - Depends ONLY on core/, typeinfo/, and read-only world/ (strict DAG compliance).
 * - Inspects nearby scene objects & resident MeshModel assets in the active level bundle.
 * - Executes declarative Delete (visual + Havok physics parity), ReplaceMesh (bundle-safe),
 *   and Move rules on the engine thread, recording full reversible state for clean restore.
 * - Tracks level transitions so rules re-apply cleanly on map reload without dangling pointers.
 */
class RuleSettleTimer {
public:
    void reset(uint64_t now, bool available) { due_ = available ? now + 2000 : 0; }
    bool consume(uint64_t now, bool ready) {
        if (!due_ || now < due_ || !ready) return false;
        due_ = 0;
        return true;
    }
private:
    uint64_t due_ = 0;
};

class WorldComposer {
public:
    WorldComposer() = default;
    ~WorldComposer() = default;

    WorldComposer(const WorldComposer&) = delete;
    WorldComposer& operator=(const WorldComposer&) = delete;

    bool init(const fc::pe::ModuleFingerprint& mod, const fc::bf1::world::WorldService* world);
    void shutdown();

    /* Pure rule matching helpers (unit-testable without live BF1). */
    static bool matches_rule(const WorldRule& rule,
                             std::string_view entity_class,
                             std::string_view asset_name,
                             uintptr_t entity_va,
                             const float pos[3]);
    static std::string action_to_string(RuleAction a);
    static bool parse_action(std::string_view s, RuleAction& out);

    /* Declarative rule management (thread-safe). */
    uint64_t add_rule(WorldRule rule);
    bool remove_rule(uint64_t rule_id);
    void clear_rules();
    std::vector<WorldRule> list_rules() const;
    size_t mutated_count() const;

    /*
     * Engine-thread ONLY operations:
     * MUST be invoked via EngineCommandQueue or engine frame callback!
     */
    std::vector<NearbySceneObject> inspect_nearby_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        const float origin[3],
        float radius,
        bool include_smg_instances = true,
        size_t max_results = 64) const;

    std::vector<LoadedMeshEntry> list_loaded_meshes_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        std::string_view filter_substr = "",
        size_t max_results = 128) const;

    ApplyRulesSummary apply_rules_on_engine_thread(const fc::bf1::rtti::TypeInfoCatalog& catalog);
    uint32_t restore_all_on_engine_thread();

    void on_level_check_engine_thread(const fc::bf1::rtti::TypeInfoCatalog* catalog,
                                      bool changed, uint64_t now_ms);

private:
    bool is_module_vtable(uintptr_t vtable_va) const noexcept;
    std::string read_asset_name(uintptr_t mesh_asset_va) const;
    std::string read_entity_mesh_name(uintptr_t entity_va, std::string_view entity_class, uintptr_t& out_mesh_model_va) const;

    bool read_entity_transform(uintptr_t entity_va, fc::bf1::world::Mat4& out_mat) const;
    bool write_entity_transform(uintptr_t entity_va, const fc::bf1::world::Mat4& mat) const;
    bool send_entity_event(uintptr_t entity_va, uint32_t event_id) const;
    bool is_entity_active(uintptr_t entity_va) const;
    bool is_physics_in_world(uintptr_t entity_va, bool& out_has_physics) const;
    bool set_physics_collision_enabled(uintptr_t entity_va, bool enabled) const;
    uintptr_t find_paired_server_entity(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                        std::string_view client_class,
                                        uintptr_t client_entity_va,
                                        const float client_pos[3]) const;

    MutatedEntityRecord& get_or_record_original(uintptr_t entity_va,
                                                uintptr_t paired_server_va,
                                                std::string_view entity_class,
                                                std::string_view asset_name,
                                                uintptr_t mesh_model_va);

    bool delete_entity_engine_thread(uintptr_t entity_va,
                                     uintptr_t paired_server_va,
                                     std::string_view entity_class,
                                     std::string_view asset_name,
                                     uintptr_t mesh_model_va);
    bool disable_collision_engine_thread(uintptr_t entity_va,
                                         uintptr_t paired_server_va,
                                         std::string_view entity_class,
                                         std::string_view asset_name,
                                         uintptr_t mesh_model_va);
    bool replace_mesh_engine_thread(uintptr_t entity_va,
                                    uintptr_t paired_server_va,
                                    std::string_view entity_class,
                                    std::string_view asset_name,
                                    uintptr_t cur_mesh_model_va,
                                    uintptr_t target_mesh_model_va);
    bool move_entity_engine_thread(uintptr_t entity_va,
                                   uintptr_t paired_server_va,
                                   std::string_view entity_class,
                                   std::string_view asset_name,
                                   uintptr_t mesh_model_va,
                                   const WorldRule& rule);

    const fc::bf1::world::WorldService* world_ = nullptr;
    uintptr_t                           mod_base_ = 0;
    size_t                              mod_size_ = 0;
    bool                                ready_ = false;

    mutable std::mutex                  mu_;
    uint64_t                            next_rule_id_ = 1;
    std::vector<WorldRule>              rules_;
    std::vector<MutatedEntityRecord>    mutated_;
    uintptr_t                           last_level_va_ = 0;
    RuleSettleTimer                     settle_;
};

} // namespace fc::bf1::factory
