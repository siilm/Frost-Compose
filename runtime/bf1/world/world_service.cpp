#include "bf1/world/world_service.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/pattern_scanner.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace fc::bf1::world {

namespace {

std::string hex_va(uintptr_t v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

#pragma pack(push, 1)
struct RawEntityIterator {
    uint64_t game_world;
    uint64_t first_enc;
    uint64_t data_or_key;
    uint64_t current_key;
    uint8_t  flag;
    uint8_t  pad[7];
};
#pragma pack(pop)
static_assert(sizeof(RawEntityIterator) == 0x28, "RawEntityIterator size");

using EntityIterNextFn = uintptr_t(__fastcall*)(RawEntityIterator* iter);
using PhysicsRayQueryFn = bool(__fastcall*)(void* ray_caster,
                                            const char* identifier,
                                            const Vec4* from,
                                            const Vec4* to,
                                            RawRayCastHit* hit,
                                            int32_t flags,
                                            void* excluded);

bool read_typeinfo_name_safe(uintptr_t type_info_va, std::string& out_name) {
    uintptr_t info_data_va = 0;
    uintptr_t name_ptr = 0;
    if (!fc::mem::safe_read(type_info_va, info_data_va) || !fc::mem::is_canonical_user_ptr(info_data_va)) {
        return false;
    }
    if (!fc::mem::safe_read(info_data_va, name_ptr) || !fc::mem::is_canonical_user_ptr(name_ptr)) {
        return false;
    }
    return fc::mem::safe_read_cstr(name_ptr, out_name, 160) && !out_name.empty();
}

} // namespace

bool WorldService::init(const fc::pe::ModuleFingerprint& mod) {
    shutdown();
    mod_base_ = mod.image_base;
    mod_size_ = mod.size_of_image;
    if (mod_base_ == 0 || mod_size_ == 0) {
        return false;
    }

    // Verified unique AOBs on BF1OFFLINE.exe (TimeDateStamp=0x5B92A7FA, documented in docs/reverse-engineering-notes.md)
    const auto r_cgc = fc::scan::scan_module_unique(
        mod, "ClientGameContext",
        "48 8B 05 ? ? ? ? 48 85 C0 48 8D 48 08 75 03 49 8B CF E8");
    if (r_cgc.ok) {
        fc::scan::resolve_rip_rel(r_cgc.address, 3, 7, singletons_.g_client_game_context_ptr);
    }

    const auto r_gw = fc::scan::scan_module_unique(
        mod, "ClientGameWorld",
        "48 8B 0D ? ? ? ? E8 ? ? ? ? 4D 89 AE A0 03 00 00 41 C7 86 68 03");
    if (r_gw.ok) {
        fc::scan::resolve_rip_rel(r_gw.address, 3, 7, singletons_.g_client_game_world_ptr);
    }

    const auto r_gr = fc::scan::scan_module_unique(
        mod, "GameRenderer",
        "48 8B 0D ? ? ? ? 48 8B 01 FF 90 A0 00 00 00 48 8D 98 60 04 00 00");
    if (r_gr.ok) {
        fc::scan::resolve_rip_rel(r_gr.address, 3, 7, singletons_.g_game_renderer_ptr);
    }

    const auto r_dx = fc::scan::scan_module_unique(
        mod, "DxRenderer",
        "4C 8B 0D ? ? ? ? 45 33 C0 49 8B 89 28 08 00 00 49 2B 89 20 08 00 00");
    if (r_dx.ok) {
        fc::scan::resolve_rip_rel(r_dx.address, 3, 7, singletons_.g_dx_renderer_ptr);
    }

    const auto r_next = fc::scan::scan_module_unique(
        mod, "EntityIterator_Next",
        "48 89 4C 24 38 48 8D 4C 24 30 4C 89 64 24 48 48 89 44 24 40 44 88 64 24 50 E8 ? ? ? ? 48 8B F0 48 85 C0 0F 84 3C 01 00 00");
    if (r_next.ok) {
        fc::scan::resolve_rip_rel(r_next.address, 26, 30, singletons_.fn_entity_iterator_next);
    }

    const auto r_rv_upd = fc::scan::scan_module_unique(
        mod, "RenderView_CopyToWorldView",
        "00 00 48 81 C1 E0 00 00 00 48 8D 95 40 01 00 00 E8 ? ? ? ? 49 8B 04 24 49 8B 8C 06 70 31 00 00 48 81 C1");
    if (r_rv_upd.ok) {
        fc::scan::resolve_rip_rel(r_rv_upd.address, 17, 21, singletons_.stub_render_view_update);
    }

    ready_ = (singletons_.g_client_game_context_ptr != 0 || singletons_.g_game_renderer_ptr != 0);

    fc::log::info("world", "world singletons resolution finished", {
        {"ready", ready_ ? "true" : "false"},
        {"cgc_rva", singletons_.g_client_game_context_ptr ? hex_va(singletons_.g_client_game_context_ptr - mod_base_) : "0x0"},
        {"gw_rva", singletons_.g_client_game_world_ptr ? hex_va(singletons_.g_client_game_world_ptr - mod_base_) : "0x0"},
        {"gr_rva", singletons_.g_game_renderer_ptr ? hex_va(singletons_.g_game_renderer_ptr - mod_base_) : "0x0"},
        {"dx_rva", singletons_.g_dx_renderer_ptr ? hex_va(singletons_.g_dx_renderer_ptr - mod_base_) : "0x0"},
        {"iter_next_rva", singletons_.fn_entity_iterator_next ? hex_va(singletons_.fn_entity_iterator_next - mod_base_) : "0x0"},
        {"rv_update_rva", singletons_.stub_render_view_update ? hex_va(singletons_.stub_render_view_update - mod_base_) : "0x0"}
    });

    return ready_;
}

void WorldService::shutdown() {
    ready_ = false;
    singletons_ = ResolvedSingletons{};
}

uintptr_t WorldService::get_client_game_context() const {
    if (!singletons_.g_client_game_context_ptr) return 0;
    uintptr_t v = 0;
    return (fc::mem::safe_read(singletons_.g_client_game_context_ptr, v) && fc::mem::is_canonical_user_ptr(v)) ? v : 0;
}

uintptr_t WorldService::get_client_level() const {
    const uintptr_t cgc = get_client_game_context();
    if (!cgc) return 0;
    uintptr_t v = 0;
    return (fc::mem::safe_read(cgc + VerifiedWorldOffsets::kCgcClientLevel, v) && fc::mem::is_canonical_user_ptr(v)) ? v : 0;
}

uintptr_t WorldService::get_client_game_world() const {
    if (!singletons_.g_client_game_world_ptr) return 0;
    uintptr_t v = 0;
    return (fc::mem::safe_read(singletons_.g_client_game_world_ptr, v) && fc::mem::is_canonical_user_ptr(v)) ? v : 0;
}

uintptr_t WorldService::get_game_renderer() const {
    if (!singletons_.g_game_renderer_ptr) return 0;
    uintptr_t v = 0;
    return (fc::mem::safe_read(singletons_.g_game_renderer_ptr, v) && fc::mem::is_canonical_user_ptr(v)) ? v : 0;
}

uintptr_t WorldService::get_render_view() const {
    const uintptr_t gr = get_game_renderer();
    if (!gr) return 0;
    uintptr_t rv = 0;
    return (fc::mem::safe_read(gr + VerifiedWorldOffsets::kGrRenderView, rv) && fc::mem::is_canonical_user_ptr(rv)) ? rv : 0;
}

uintptr_t WorldService::get_dx_renderer() const {
    if (!singletons_.g_dx_renderer_ptr) return 0;
    uintptr_t v = 0;
    return (fc::mem::safe_read(singletons_.g_dx_renderer_ptr, v) && fc::mem::is_canonical_user_ptr(v)) ? v : 0;
}

uintptr_t WorldService::get_ray_caster() const {
    const uintptr_t gw = get_client_game_world();
    if (!gw) return 0;
    const uintptr_t rc = gw + VerifiedWorldOffsets::kWorldRayCaster;
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(rc, vt) || vt < mod_base_ || vt >= mod_base_ + mod_size_) {
        return 0;
    }
    return rc;
}

CameraSnapshot WorldService::read_camera_snapshot() const {
    CameraSnapshot snap{};
    const uintptr_t rv = get_render_view();
    if (!rv) return snap;

    Mat4 mat{};
    if (!fc::mem::safe_read(rv + VerifiedWorldOffsets::kRvWorldTransform, mat)) {
        return snap;
    }

    snap.valid = true;
    snap.render_view_va = rv;
    snap.transform = mat;
    snap.right[0] = mat.m[0];   snap.right[1] = mat.m[1];   snap.right[2] = mat.m[2];
    snap.up[0]    = mat.m[4];   snap.up[1]    = mat.m[5];   snap.up[2]    = mat.m[6];
    // Frostbite camera looks along -Z (Back vector is row 2, so Forward = -row 2)
    snap.forward[0] = -mat.m[8]; snap.forward[1] = -mat.m[9]; snap.forward[2] = -mat.m[10];
    snap.pos[0]   = mat.m[12];  snap.pos[1]   = mat.m[13];  snap.pos[2]   = mat.m[14];

    fc::mem::safe_read(rv + VerifiedWorldOffsets::kRvFovY, snap.fov_y_rad);
    fc::mem::safe_read(rv + VerifiedWorldOffsets::kRvNearPlane, snap.near_plane);
    fc::mem::safe_read(rv + VerifiedWorldOffsets::kRvFarPlane, snap.far_plane);
    return snap;
}

WorldStatusSnapshot WorldService::read_world_status() const {
    WorldStatusSnapshot st{};
    st.singletons_resolved = ready_;
    st.client_game_context_va = get_client_game_context();
    st.client_level_va = get_client_level();
    st.client_game_world_va = get_client_game_world();
    st.game_renderer_va = get_game_renderer();
    st.dx_renderer_va = get_dx_renderer();
    st.ray_caster_va = get_ray_caster();

    if (st.client_game_context_va) {
        uintptr_t pm = 0;
        if (fc::mem::safe_read(st.client_game_context_va + VerifiedWorldOffsets::kCgcPlayerManager, pm) &&
            fc::mem::is_canonical_user_ptr(pm)) {
            st.client_player_manager_va = pm;
        }
    }

    if (st.client_level_va) {
        uintptr_t name_ptr = 0;
        if (fc::mem::safe_read(st.client_level_va + VerifiedWorldOffsets::kLevelNamePtr, name_ptr)) {
            fc::mem::safe_read_cstr(name_ptr, st.level_name, 160);
        }
    }

    if (st.dx_renderer_va) {
        uintptr_t scr_begin = 0;
        if (fc::mem::safe_read(st.dx_renderer_va + VerifiedWorldOffsets::kDxScreensBegin, scr_begin) &&
            fc::mem::is_canonical_user_ptr(scr_begin)) {
            uint32_t res[2]{};
            if (fc::mem::safe_read(scr_begin + VerifiedWorldOffsets::kScreenResolution, res)) {
                st.screen_width = res[0];
                st.screen_height = res[1];
            }
        }
    }

    st.camera = read_camera_snapshot();
    return st;
}

std::string WorldService::resolve_object_type_name(uintptr_t obj_va) const {
    if (!fc::mem::is_canonical_user_ptr(obj_va)) return {};
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(obj_va, vt) || vt < mod_base_ || vt >= mod_base_ + mod_size_) {
        return {};
    }
    uintptr_t fn_get_type = 0;
    if (!fc::mem::safe_read(vt, fn_get_type) || fn_get_type < mod_base_ || fn_get_type >= mod_base_ + mod_size_) {
        return {};
    }
    using GetTypeFn = uintptr_t(__fastcall*)(void*);
    const uintptr_t ti = reinterpret_cast<GetTypeFn>(fn_get_type)(reinterpret_cast<void*>(obj_va));
    if (!fc::mem::is_canonical_user_ptr(ti)) return {};
    std::string name;
    if (read_typeinfo_name_safe(ti, name)) {
        return name;
    }
    return {};
}

namespace {

bool is_subclass_of(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                    const fc::bf1::rtti::TypeEntry* entry,
                    std::string_view ancestor_name) {
    const fc::bf1::rtti::TypeEntry* cur = entry;
    for (int depth = 0; cur && depth < 32; ++depth) {
        if (cur->name == ancestor_name) return true;
        if (cur->super_name.empty()) break;
        cur = catalog.find_by_name(cur->super_name);
    }
    return false;
}

} // namespace

std::vector<EntitySnapshot> WorldService::enumerate_entities_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    std::string_view class_name,
    size_t max_entities) const {
    std::vector<EntitySnapshot> out;
    if (!singletons_.fn_entity_iterator_next) return out;

    const uintptr_t gw = get_client_game_world();
    if (!gw) return out;

    const auto* type_entry = catalog.find_by_name(class_name);
    if (!type_entry || !type_entry->is_class) return out;

    // Only Entity subclasses have EntityClassInfo list heads at ClassInfo + ((world_id + 3) << 5).
    // Components / DataContainers are only 0x50 bytes and reading +0x60 reads adjacent memory!
    if (!is_subclass_of(catalog, type_entry, "Entity")) {
        fc::log::warn("world", "refusing EntityIterator on non-Entity class", {
            {"class", std::string(class_name)},
            {"super", type_entry->super_name}
        });
        return out;
    }
    const bool is_spatial = is_subclass_of(catalog, type_entry, "SpatialEntity");

    int32_t world_id = 0;
    if (!fc::mem::safe_read(gw + VerifiedWorldOffsets::kWorldId, world_id)) {
        return out;
    }
    if (world_id < -2 || world_id > 8) return out;

    // Exact GetEntityList(ClassInfo*, GameWorld*) formula verified at 0x145BEAA70:
    //   entity_list = class_info + ((world_id + 3) << 5)
    const uintptr_t list_va = type_entry->type_info_va + (static_cast<uintptr_t>(world_id + 3) << 5);
    uint64_t first_enc = 0;
    uint64_t data_key = 0;
    if (!fc::mem::safe_read(list_va, first_enc) || !fc::mem::safe_read(list_va + 8, data_key)) {
        return out;
    }
    if (first_enc == 0) {
        return out;
    }

    RawEntityIterator iter{};
    iter.game_world = gw;
    iter.first_enc = first_enc;
    iter.data_or_key = data_key;
    iter.current_key = 0;
    iter.flag = 0;

    auto next_fn = reinterpret_cast<EntityIterNextFn>(singletons_.fn_entity_iterator_next);
    while (out.size() < max_entities) {
        const uintptr_t ent_va = next_fn(&iter);
        if (!fc::mem::is_canonical_user_ptr(ent_va)) {
            break;
        }

        EntitySnapshot snap{};
        snap.entity_va = ent_va;
        snap.type_name = resolve_object_type_name(ent_va);
        if (snap.type_name.empty()) {
            snap.type_name = std::string(class_name);
        }

        // Frostbite Entity::m_pData at +0x30 (verified via ITypedObject::GetType)
        uintptr_t data_va = 0;
        if (fc::mem::safe_read(ent_va + VerifiedWorldOffsets::kEntityDataPtr, data_va) &&
            fc::mem::is_canonical_user_ptr(data_va)) {
            std::string dname = resolve_object_type_name(data_va);
            if (!dname.empty()) {
                snap.entity_data_va = data_va;
                snap.data_type_name = std::move(dname);
                if (snap.data_type_name == "VehicleEntityData") {
                    uintptr_t asset_ptr = 0;
                    if (fc::mem::safe_read(data_va + VerifiedWorldOffsets::kVehicleDataNamePtr, asset_ptr)) {
                        fc::mem::safe_read_cstr(asset_ptr, snap.asset_name, 160);
                    }
                }
            }
        }

        // SpatialEntity::ComputeBoundingBox(TransformAABB* out) at vtable[25] (+0xC8).
        // Only invoke on verified SpatialEntity subclasses; writes 0x60 bytes via movaps.
        uintptr_t vt = 0;
        uintptr_t fn_bbox = 0;
        if (is_spatial &&
            fc::mem::safe_read(ent_va, vt) && vt >= mod_base_ && vt < mod_base_ + mod_size_ &&
            fc::mem::safe_read(vt + VerifiedWorldOffsets::kSpatialVtableComputeBBox * sizeof(uintptr_t), fn_bbox) &&
            fn_bbox >= mod_base_ && fn_bbox < mod_base_ + mod_size_) {
            using ComputeBBoxFn = void(__fastcall*)(void*, TransformAABB*);
            alignas(16) TransformAABB box{};
            reinterpret_cast<ComputeBBoxFn>(fn_bbox)(reinterpret_cast<void*>(ent_va), &box);
            if (std::isfinite(box.transform.m[12]) && std::isfinite(box.transform.m[13]) && std::isfinite(box.transform.m[14])) {
                snap.has_transform = true;
                snap.transform = box.transform;
                snap.position[0] = box.transform.m[12];
                snap.position[1] = box.transform.m[13];
                snap.position[2] = box.transform.m[14];
            }
        }

        // HealthComponent* at +0x1D0 (verified on ClientSoldierEntity & ClientVehicleEntity)
        if (snap.type_name == "ClientSoldierEntity" || snap.type_name == "ClientVehicleEntity") {
            uintptr_t hc_va = 0;
            uintptr_t hc_vt = 0;
            if (fc::mem::safe_read(ent_va + VerifiedWorldOffsets::kControllableHealth, hc_va) &&
                fc::mem::is_canonical_user_ptr(hc_va) &&
                fc::mem::safe_read(hc_va, hc_vt) &&
                hc_vt >= mod_base_ && hc_vt < mod_base_ + mod_size_) {
                if (snap.type_name == "ClientSoldierEntity") {
                    float h = -1.0f, mh = -1.0f;
                    if (fc::mem::safe_read(hc_va + VerifiedWorldOffsets::kHealthSoldierCur, h) &&
                        fc::mem::safe_read(hc_va + VerifiedWorldOffsets::kHealthSoldierMax, mh) &&
                        std::isfinite(h) && std::isfinite(mh) && mh > 0.0f && mh <= 10000.0f) {
                        snap.health = h;
                        snap.max_health = mh;
                        snap.alive = (h > 0.0f);
                    }
                } else {
                    float vh = -1.0f;
                    if (fc::mem::safe_read(hc_va + VerifiedWorldOffsets::kHealthVehicleCur, vh) &&
                        std::isfinite(vh) && vh >= 0.0f && vh <= 50000.0f) {
                        snap.health = vh;
                        snap.max_health = vh;
                        snap.alive = (vh > 0.0f);
                    }
                }
            }
        }

        out.push_back(std::move(snap));
    }

    return out;
}

RayCastSnapshot WorldService::raycast_on_engine_thread(const float from[3],
                                                       const float to[3],
                                                       int32_t flags) const {
    RayCastSnapshot res{};
    res.from[0] = from[0]; res.from[1] = from[1]; res.from[2] = from[2];
    res.to[0] = to[0];     res.to[1] = to[1];     res.to[2] = to[2];

    const uintptr_t rc = get_ray_caster();
    if (!rc) return res;

    uintptr_t vt = 0;
    uintptr_t fn_addr = 0;
    if (!fc::mem::safe_read(rc, vt) || vt < mod_base_ || vt >= mod_base_ + mod_size_) {
        return res;
    }
    // Verified: IPhysicsRayCaster::vtable[1] (+0x08) = PhysicsRayQuery
    if (!fc::mem::safe_read(vt + sizeof(uintptr_t), fn_addr) ||
        fn_addr < mod_base_ || fn_addr >= mod_base_ + mod_size_) {
        return res;
    }

    alignas(16) Vec4 v_from{from[0], from[1], from[2], 0.0f};
    alignas(16) Vec4 v_to{to[0], to[1], to[2], 0.0f};
    alignas(16) RawRayCastHit raw_hit{};
    raw_hit.lambda = 1.0f;

    auto query_fn = reinterpret_cast<PhysicsRayQueryFn>(fn_addr);
    const bool hit = query_fn(reinterpret_cast<void*>(rc), "FrostCompose::RayQuery",
                              &v_from, &v_to, &raw_hit, flags, nullptr);

    res.ok = true;
    res.hit = hit;
    if (hit) {
        res.hit_pos[0] = raw_hit.position.x;
        res.hit_pos[1] = raw_hit.position.y;
        res.hit_pos[2] = raw_hit.position.z;
        res.hit_normal[0] = raw_hit.normal.x;
        res.hit_normal[1] = raw_hit.normal.y;
        res.hit_normal[2] = raw_hit.normal.z;
        res.lambda = raw_hit.lambda;
        res.material = raw_hit.rigid_body; // +0x20 observed as MaterialDecl on BF1

        const float dx = res.hit_pos[0] - from[0];
        const float dy = res.hit_pos[1] - from[1];
        const float dz = res.hit_pos[2] - from[2];
        res.distance = std::sqrt(dx * dx + dy * dy + dz * dz);

        // Inspect candidate pointer slots in raw_hit (+0x20..+0x78) for PhysicsEntityBase* without per-frame log spam.
        const uint8_t* raw_bytes = reinterpret_cast<const uint8_t*>(&raw_hit);
        for (size_t off = 0x20; off + 8 <= sizeof(raw_hit); off += 8) {
            uintptr_t q = 0;
            std::memcpy(&q, raw_bytes + off, 8);
            if (q <= 0x40000000ULL || !fc::mem::is_canonical_user_ptr(q) || (q & 7) != 0) continue;
            if (q >= mod_base_ && q < mod_base_ + mod_size_) continue;
            uintptr_t qvt = 0;
            if (res.rigid_body_va == 0 && fc::mem::safe_read(q, qvt) && qvt >= mod_base_ && qvt < mod_base_ + mod_size_) {
                res.rigid_body_va = q;
                res.entity_type_name = resolve_object_type_name(q);
                for (size_t eoff : {0x28u, 0x30u, 0x40u, 0x58u, 0x60u, 0x68u, 0x70u, 0x78u, 0x80u, 0x88u, 0x90u}) {
                    uintptr_t cand = 0;
                    if (fc::mem::safe_read(q + eoff, cand) && cand > 0x40000000ULL &&
                        fc::mem::is_canonical_user_ptr(cand) && (cand & 7) == 0) {
                        std::string cname = resolve_object_type_name(cand);
                        if (!cname.empty()) {
                            res.entity_va = cand;
                            res.entity_data_name = std::move(cname);
                            break;
                        }
                    }
                }
            }
        }
    }
    return res;
}

RayCastSnapshot WorldService::raycast_from_camera_on_engine_thread(float max_distance, int32_t flags) const {
    const auto cam = read_camera_snapshot();
    if (!cam.valid) {
        return RayCastSnapshot{};
    }
    float to[3] = {
        cam.pos[0] + cam.forward[0] * max_distance,
        cam.pos[1] + cam.forward[1] * max_distance,
        cam.pos[2] + cam.forward[2] * max_distance
    };
    return raycast_on_engine_thread(cam.pos, to, flags);
}

bool WorldService::get_local_soldier_pos_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    float out_pos[3]) const {
    if (!ready_ || !out_pos || catalog.types.empty()) return false;
    const auto soldiers = enumerate_entities_on_engine_thread(catalog, "ClientSoldierEntity", 64);
    if (soldiers.empty()) return false;

    // Prefer an alive soldier; if multiple exist, pick the first alive soldier with a valid transform.
    // (In single-player/offline Amiens or solo sandbox there is 1 local soldier; in bot matches the
    // non-override RenderView camera sits right on the local soldier when not in FreeCam.)
    const auto cam = read_camera_snapshot();
    const EntitySnapshot* best = nullptr;
    float best_d2 = 1e30f;
    for (const auto& s : soldiers) {
        if (!s.has_transform) continue;
        if (!best) best = &s;
        if (s.alive && cam.valid) {
            const float dx = s.position[0] - cam.pos[0];
            const float dy = s.position[1] - cam.pos[1];
            const float dz = s.position[2] - cam.pos[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best_d2) {
                best_d2 = d2;
                best = &s;
            }
        }
    }
    if (!best) return false;
    out_pos[0] = best->position[0];
    out_pos[1] = best->position[1];
    out_pos[2] = best->position[2];
    return true;
}

} // namespace fc::bf1::world
