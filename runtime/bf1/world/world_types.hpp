#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace fc::bf1::world {

/*
 * BF1 (bf1_no_drm.exe 5161504) Frostbite 3 runtime offsets (see docs/reverse-engineering-notes.md).
 * All dynamic pointer traversals go through fc::mem::safe_read.
 */
struct VerifiedWorldOffsets {
    // ClientGameContext
    static constexpr size_t kCgcGameTime      = 0x28;
    static constexpr size_t kCgcClientLevel   = 0x30;
    static constexpr size_t kCgcPlayerManager = 0x68;

    // ClientLevel
    static constexpr size_t kLevelNamePtr     = 0x28;
    static constexpr size_t kLevelPhysicsMgr  = 0xB8;
    static constexpr size_t kLevelWorldRender = 0xC0;

    // ClientGameWorld
    static constexpr size_t kWorldId          = 0x28;
    static constexpr size_t kWorldRayCaster   = 0x30; // IPhysicsRayCaster base subobject (vtable[1] = PhysicsRayQuery)
    static constexpr size_t kWorldPhysicsMgr  = 0x50;

    // GameRenderer & RenderView
    static constexpr size_t kGrRenderView       = 0x60;   // RenderView* (points to GR + 0x90, HUD/UI view)
    static constexpr size_t kGrWorldRenderView  = 0x7720; // RenderView* (points to GR + 0x7750, 3D World view)
    static constexpr size_t kGrVtableEndFrame   = 3;      // vtable[3] (+0x18)
    static constexpr size_t kGrVtableRender     = 8;      // vtable[8] (+0x40)

    static constexpr size_t kRvLocalTransform = 0x00; // 4x4 camera-relative transform (1P offset)
    static constexpr size_t kRvWorldTransform = 0x40; // 4x4 true world-space camera transform (verified on MP_Amiens)
    static constexpr size_t kRvFovYAlt        = 0xE4; // float radians
    static constexpr size_t kRvFovY           = 0xE8; // float radians
    static constexpr size_t kRvNearPlane      = 0xEC; // float
    static constexpr size_t kRvFarPlane       = 0xF0; // float
    static constexpr size_t kRvViewMatrix     = 0x2A0;
    static constexpr size_t kRvViewMatrixT    = 0x2E0;
    static constexpr size_t kRvViewMatrixInv  = 0x320;
    static constexpr size_t kRvProjMatrix     = 0x420;
    static constexpr size_t kRvViewProj       = 0x460;

    // SpatialEntity / ClientControllableEntity / HealthComponent (verified on MP_Amiens)
    static constexpr size_t kEntityDataPtr           = 0x30;
    static constexpr size_t kSpatialVtableComputeBBox = 25;   // vtable[25] (+0xC8) ComputeBoundingBox(TransformAABB* out, >= 0x60 bytes 16B aligned)
    static constexpr size_t kControllableHealth      = 0x1D0; // HealthComponent*
    static constexpr size_t kHealthSoldierCur     = 0x20;  // float m_Health
    static constexpr size_t kHealthSoldierMax     = 0x24;  // float m_MaxHealth
    static constexpr size_t kHealthVehicleCur     = 0x40;  // float m_VehicleHealth
    static constexpr size_t kVehicleDataNamePtr   = 0x1D8; // const char* asset path
    static constexpr size_t kSoldierInlinePos     = 0x7E0; // fallback world position Vec3

    // Dx11Renderer & Dx11Screen
    static constexpr size_t kDxScreensBegin   = 0x820;
    static constexpr size_t kDxScreensEnd     = 0x828;
    static constexpr size_t kScreenResolution = 0x258; // uint32_t width, height
    static constexpr size_t kScreenSwapChain  = 0x278; // IDXGISwapChain*
};

struct alignas(16) Vec4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;
};
static_assert(sizeof(Vec4) == 16, "Vec4 must be 16 bytes");

struct alignas(16) Mat4 {
    float m[16]{};
};
static_assert(sizeof(Mat4) == 64, "Mat4 must be 64 bytes");

/* Frostbite 3 SpatialEntity::ComputeBoundingBox output (0x60 bytes + 0x20 safety guard). */
struct alignas(16) TransformAABB {
    Mat4    transform{};  // +0x00..0x3F
    Vec4    aabb_min{};   // +0x40..0x4F
    Vec4    aabb_max{};   // +0x50..0x5F
    uint8_t guard[0x20]{}; // +0x60..0x7F safety guard
};
static_assert(sizeof(TransformAABB) == 0x80, "TransformAABB size");

/* Frostbite 3 RayCastHit output structure (16-byte aligned, generous size for safety). */
struct alignas(16) RawRayCastHit {
    Vec4     position;      // +0x00
    Vec4     normal;        // +0x10
    uint64_t rigid_body;    // +0x20 PhysicsEntityBase*
    uint64_t material;      // +0x28 MaterialDecl
    uint32_t part;          // +0x30
    uint32_t bone;          // +0x34
    float    lambda;        // +0x38 [0..1] fraction along ray
    uint32_t pad_3c;        // +0x3C
    uint8_t  extra[0x40];   // +0x40..0x7F safety padding
};
static_assert(offsetof(RawRayCastHit, position) == 0x00, "RawRayCastHit::position");
static_assert(offsetof(RawRayCastHit, normal) == 0x10, "RawRayCastHit::normal");
static_assert(offsetof(RawRayCastHit, rigid_body) == 0x20, "RawRayCastHit::rigid_body");
static_assert(offsetof(RawRayCastHit, lambda) == 0x38, "RawRayCastHit::lambda");

/* Value-type snapshots (safe to copy across threads / IPC; never hold raw Entity* across frames). */
struct CameraSnapshot {
    bool      valid = false;
    uintptr_t render_view_va = 0;
    Mat4      transform{};
    float     pos[3]{0.0f, 0.0f, 0.0f};
    float     forward[3]{0.0f, 0.0f, -1.0f};
    float     right[3]{1.0f, 0.0f, 0.0f};
    float     up[3]{0.0f, 1.0f, 0.0f};
    float     fov_y_rad = 0.959931f;
    float     near_plane = 0.06f;
    float     far_plane = 20000.0f;
};

struct WorldStatusSnapshot {
    bool        singletons_resolved = false;
    uintptr_t   client_game_context_va = 0;
    uintptr_t   client_level_va = 0;
    uintptr_t   client_game_world_va = 0;
    uintptr_t   client_player_manager_va = 0;
    uintptr_t   game_renderer_va = 0;
    uintptr_t   dx_renderer_va = 0;
    uintptr_t   ray_caster_va = 0;
    std::string level_name;
    uint32_t    screen_width = 0;
    uint32_t    screen_height = 0;
    CameraSnapshot camera;
};

struct EntitySnapshot {
    uintptr_t   entity_va = 0;
    uintptr_t   entity_data_va = 0;
    std::string type_name;
    std::string data_type_name;
    std::string asset_name;
    bool        has_transform = false;
    float       position[3]{0.0f, 0.0f, 0.0f};
    Mat4        transform{};
    int32_t     team_id = -1;
    float       health = -1.0f;
    float       max_health = -1.0f;
    bool        alive = false;
};

struct RayCastSnapshot {
    bool        ok = false;
    bool        hit = false;
    float       from[3]{0.0f, 0.0f, 0.0f};
    float       to[3]{0.0f, 0.0f, 0.0f};
    float       hit_pos[3]{0.0f, 0.0f, 0.0f};
    float       hit_normal[3]{0.0f, 0.0f, 0.0f};
    float       distance = 0.0f;
    float       lambda = 1.0f;
    uint64_t    material = 0;
    uintptr_t   rigid_body_va = 0;
    uintptr_t   entity_va = 0;
    std::string entity_type_name;
    std::string entity_data_name;
};

} // namespace fc::bf1::world
