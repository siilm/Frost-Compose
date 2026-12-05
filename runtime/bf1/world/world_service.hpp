#pragma once

#include "bf1/typeinfo/typeinfo_scanner.hpp"
#include "bf1/world/world_types.hpp"
#include "core/pe_info.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fc::bf1::world {

struct ResolvedSingletons {
    uintptr_t g_client_game_context_ptr = 0; // Address of global pointer variable
    uintptr_t g_client_game_world_ptr = 0;
    uintptr_t g_game_renderer_ptr = 0;
    uintptr_t g_dx_renderer_ptr = 0;
    uintptr_t fn_entity_iterator_next = 0;   // EntityIterator::Next(RawEntityIterator*)
    uintptr_t stub_render_view_update = 0;   // RenderView::updateFromViewParams(RenderView*, RenderViewDesc*) .link E9 stub
};

/*
 * BF1 World & Physics Observation Service (Level 2 Section 3.2):
 * - Resolves singletons via unique AOB patterns (fail-closed if ambiguous or missing).
 * - Dynamically resolves ClientGameContext -> ClientLevel -> GameWorld on each query
 *   (gracefully handles menus, map transitions, and round resets).
 * - Entity enumeration and PhysicsRayQuery MUST be invoked on the engine/game thread.
 */
class WorldService {
public:
    bool init(const fc::pe::ModuleFingerprint& mod);
    void shutdown();

    bool is_ready() const noexcept { return ready_; }
    const ResolvedSingletons& singletons() const noexcept { return singletons_; }

    /* Safe read-only live pointer accessors (re-evaluated dynamically, return 0 when unavailable). */
    uintptr_t get_client_game_context() const;
    uintptr_t get_client_level() const;
    uintptr_t get_client_game_world() const;
    uintptr_t get_game_renderer() const;
    uintptr_t get_render_view() const;
    uintptr_t get_dx_renderer() const;
    uintptr_t get_ray_caster() const;

    /* Safe read-only snapshots. */
    CameraSnapshot read_camera_snapshot() const;
    WorldStatusSnapshot read_world_status() const;

    /*
     * Engine-thread ONLY: enumerates all live entities matching class_name (via native
     * EntityIterator::Next, automatically handling BF1 ObfuscationMgr pointers).
     */
    std::vector<EntitySnapshot> enumerate_entities_on_engine_thread(
        const fc::bf1::rtti::TypeInfoCatalog& catalog,
        std::string_view class_name,
        size_t max_entities = 256) const;

    /*
     * Engine-thread ONLY: invokes IPhysicsRayCaster::PhysicsRayQuery (vtable[1]).
     * Default flags = 0x35 (CheckDetailMesh | DontCheckWater | DontCheckRagdoll | DontCheckCharacter off -> hits terrain/static/soldiers/vehicles).
     */
    RayCastSnapshot raycast_on_engine_thread(const float from[3],
                                             const float to[3],
                                             int32_t flags = 0x10) const;

    /* Engine-thread ONLY: casts ray straight forward from active RenderView camera. */
    RayCastSnapshot raycast_from_camera_on_engine_thread(float max_distance = 500.0f,
                                                         int32_t flags = 0x10) const;

    /* Engine-thread ONLY: returns local alive ClientSoldierEntity world coordinates. */
    bool get_local_soldier_pos_on_engine_thread(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                                float out_pos[3]) const;

    /* Safely resolves Frostbite ITypedObject::GetType() -> TypeInfoData::m_Name (validates vtable inside module). */
    std::string resolve_object_type_name(uintptr_t obj_va) const;

private:
    uintptr_t          mod_base_ = 0;
    size_t             mod_size_ = 0;
    bool               ready_ = false;
    ResolvedSingletons singletons_{};
};

} // namespace fc::bf1::world
