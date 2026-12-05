#include "bf1/factory/world_composer.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace fc::bf1::factory {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool contains_icase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    const std::string h = to_lower_ascii(haystack);
    const std::string n = to_lower_ascii(needle);
    return h.find(n) != std::string::npos;
}

bool parse_hex_va(std::string_view s, uintptr_t& out) {
    if (s.size() < 3 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return false;
    uint64_t v = 0;
    for (size_t i = 2; i < s.size(); ++i) {
        const char c = s[i];
        uint64_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(c - 'A' + 10);
        else return false;
        v = (v << 4) | d;
    }
    out = static_cast<uintptr_t>(v);
    return true;
}

std::string hex_va(uintptr_t va) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(va));
    return std::string(buf);
}

size_t mesh_model_offset_for_class(std::string_view cls) {
    if (cls == "ClientStaticModelEntity") return VerifiedFactoryOffsets::kStaticModelMeshModel;
    if (cls == "ClientBreakableModelEntity") return VerifiedFactoryOffsets::kBreakableMeshModel;
    return 0;
}

size_t data_mesh_offset_for_class(std::string_view cls) {
    if (cls == "ClientStaticModelEntity") return VerifiedFactoryOffsets::kStaticModelDataMesh;
    if (cls == "ClientBreakableModelEntity") return VerifiedFactoryOffsets::kBreakableDataMesh;
    if (cls == "ClientDynamicModelEntity") return VerifiedFactoryOffsets::kDynamicDataMesh;
    return 0;
}

} // namespace

bool WorldComposer::init(const fc::pe::ModuleFingerprint& mod, const fc::bf1::world::WorldService* world) {
    shutdown();
    if (!world || !world->is_ready() || mod.image_base == 0 || mod.size_of_image == 0) {
        return false;
    }
    world_ = world;
    mod_base_ = mod.image_base;
    mod_size_ = mod.size_of_image;
    ready_ = true;
    last_level_va_ = world_->get_client_level();
    level_settle_frames_ = 0;

    fc::log::info("factory", "WorldComposer initialized");
    return true;
}

void WorldComposer::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    ready_ = false;
    world_ = nullptr;
    mod_base_ = 0;
    mod_size_ = 0;
    last_level_va_ = 0;
    level_settle_frames_ = 0;
    mutated_.clear();
}

std::string WorldComposer::action_to_string(RuleAction a) {
    switch (a) {
        case RuleAction::Delete:           return "delete";
        case RuleAction::ReplaceMesh:      return "replace_mesh";
        case RuleAction::Move:             return "move";
        case RuleAction::DisableCollision: return "disable_collision";
    }
    return "delete";
}

bool WorldComposer::parse_action(std::string_view s, RuleAction& out) {
    const std::string low = to_lower_ascii(s);
    if (low == "delete" || low == "hide" || low == "remove") {
        out = RuleAction::Delete;
        return true;
    }
    if (low == "replace_mesh" || low == "replace" || low == "swap_mesh") {
        out = RuleAction::ReplaceMesh;
        return true;
    }
    if (low == "move" || low == "transform") {
        out = RuleAction::Move;
        return true;
    }
    if (low == "disable_collision" || low == "no_collision" || low == "remove_collision") {
        out = RuleAction::DisableCollision;
        return true;
    }
    return false;
}

bool WorldComposer::matches_rule(const WorldRule& rule,
                                 std::string_view entity_class,
                                 std::string_view asset_name,
                                 uintptr_t entity_va,
                                 const float pos[3]) {
    if (!rule.entity_class.empty() && rule.entity_class != "*") {
        if (to_lower_ascii(rule.entity_class) != to_lower_ascii(entity_class)) {
            return false;
        }
    }

    if (!rule.match_asset.empty()) {
        uintptr_t target_va = 0;
        if (parse_hex_va(rule.match_asset, target_va)) {
            if (entity_va != target_va) return false;
        } else if (!contains_icase(asset_name, rule.match_asset)) {
            return false;
        }
    }

    if (rule.has_bounds && rule.radius > 0.0f) {
        const float dx = pos[0] - rule.center[0];
        const float dy = pos[1] - rule.center[1];
        const float dz = pos[2] - rule.center[2];
        const float dist_sq = dx * dx + dy * dy + dz * dz;
        if (dist_sq > rule.radius * rule.radius) {
            return false;
        }
    }

    return true;
}

uint64_t WorldComposer::add_rule(WorldRule rule) {
    std::lock_guard<std::mutex> lk(mu_);
    rule.id = next_rule_id_++;
    const uint64_t id = rule.id;
    rules_.push_back(std::move(rule));
    return id;
}

bool WorldComposer::remove_rule(uint64_t rule_id) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto it = rules_.begin(); it != rules_.end(); ++it) {
        if (it->id == rule_id) {
            rules_.erase(it);
            return true;
        }
    }
    return false;
}

void WorldComposer::clear_rules() {
    std::lock_guard<std::mutex> lk(mu_);
    rules_.clear();
}

std::vector<WorldRule> WorldComposer::list_rules() const {
    std::lock_guard<std::mutex> lk(mu_);
    return rules_;
}

size_t WorldComposer::mutated_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return mutated_.size();
}

bool WorldComposer::is_module_vtable(uintptr_t vtable_va) const noexcept {
    return mod_base_ != 0 && vtable_va >= mod_base_ && vtable_va + 8 <= mod_base_ + mod_size_;
}

std::string WorldComposer::read_asset_name(uintptr_t mesh_asset_va) const {
    if (!fc::mem::is_canonical_user_ptr(mesh_asset_va)) return {};
    uintptr_t name_ptr = 0;
    if (!fc::mem::safe_read(mesh_asset_va + VerifiedFactoryOffsets::kAssetNamePtr, name_ptr) ||
        !fc::mem::is_canonical_user_ptr(name_ptr)) {
        return {};
    }
    std::string out;
    fc::mem::safe_read_cstr(name_ptr, out, 220);
    return out;
}

std::string WorldComposer::read_entity_mesh_name(uintptr_t entity_va,
                                                 std::string_view entity_class,
                                                 uintptr_t& out_mesh_model_va) const {
    out_mesh_model_va = 0;
    const size_t mm_off = mesh_model_offset_for_class(entity_class);
    if (mm_off != 0) {
        uintptr_t mm_va = 0;
        if (fc::mem::safe_read(entity_va + mm_off, mm_va) && fc::mem::is_canonical_user_ptr(mm_va)) {
            out_mesh_model_va = mm_va;
            uintptr_t mesh_asset_va = 0;
            if (fc::mem::safe_read(mm_va + VerifiedFactoryOffsets::kMeshModelAsset, mesh_asset_va)) {
                std::string nm = read_asset_name(mesh_asset_va);
                if (!nm.empty()) return nm;
            }
        }
    }

    const size_t data_off = data_mesh_offset_for_class(entity_class);
    if (data_off != 0) {
        uintptr_t data_va = 0;
        if (fc::mem::safe_read(entity_va + VerifiedFactoryOffsets::kEntityData, data_va) &&
            fc::mem::is_canonical_user_ptr(data_va)) {
            uintptr_t mesh_asset_va = 0;
            if (fc::mem::safe_read(data_va + data_off, mesh_asset_va)) {
                return read_asset_name(mesh_asset_va);
            }
        }
    }
    return {};
}

bool WorldComposer::is_entity_active(uintptr_t entity_va) const {
    uint32_t flags = 0;
    if (!fc::mem::safe_read(entity_va + VerifiedFactoryOffsets::kEntityFlags, flags)) {
        return false;
    }
    return ((flags >> 23) & 1u) != 0u;
}

bool WorldComposer::is_physics_in_world(uintptr_t entity_va, bool& out_has_physics) const {
    out_has_physics = false;
    uintptr_t pcomp = 0;
    if (!fc::mem::safe_read(entity_va + VerifiedFactoryOffsets::kEntityPhysicsComp, pcomp) ||
        !fc::mem::is_canonical_user_ptr(pcomp)) {
        return false;
    }
    uint16_t body_cnt = 0;
    if (!fc::mem::safe_read(pcomp + VerifiedFactoryOffsets::kPhysBodyCount, body_cnt) || body_cnt == 0) {
        return false;
    }
    out_has_physics = true;

    uintptr_t vt = 0;
    if (!fc::mem::safe_read(pcomp, vt) || !is_module_vtable(vt)) return false;
    uintptr_t fn_va = 0;
    if (!fc::mem::safe_read(vt + VerifiedFactoryOffsets::kPhysVtIsInWorld * sizeof(uintptr_t), fn_va) ||
        !is_module_vtable(fn_va)) {
        return false;
    }
    using IsInWorldFn = bool(__fastcall*)(void*);
    return reinterpret_cast<IsInWorldFn>(fn_va)(reinterpret_cast<void*>(pcomp));
}

bool WorldComposer::set_physics_collision_enabled(uintptr_t entity_va, bool enabled) const {
    uintptr_t pcomp = 0;
    if (!fc::mem::safe_read(entity_va + VerifiedFactoryOffsets::kEntityPhysicsComp, pcomp) ||
        !fc::mem::is_canonical_user_ptr(pcomp)) {
        return false;
    }
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(pcomp, vt) || !is_module_vtable(vt)) return false;

    // Verified from ClientPhysicsEntity::deactivatePhysics (0x145DB1550):
    // Disable collision = vt[32] (+0x100, hkpWorld remove) -> vt[28] (+0xE0, deactivate bodies/breakables).
    // Enable  collision = vt[27] (+0xD8, activate bodies/breakables) -> vt[33] (+0x108, hkpWorld add).
    const size_t first_slot  = enabled ? VerifiedFactoryOffsets::kPhysVtAddToWorld : VerifiedFactoryOffsets::kPhysVtDisableBodies;
    const size_t second_slot = enabled ? VerifiedFactoryOffsets::kPhysVtEnableBodies : VerifiedFactoryOffsets::kPhysVtRemoveFromWorld;

    uintptr_t fn1 = 0, fn2 = 0;
    if (!fc::mem::safe_read(vt + first_slot * sizeof(uintptr_t), fn1) || !is_module_vtable(fn1) ||
        !fc::mem::safe_read(vt + second_slot * sizeof(uintptr_t), fn2) || !is_module_vtable(fn2)) {
        return false;
    }
    using PhysToggleFn = void(__fastcall*)(void*);
    reinterpret_cast<PhysToggleFn>(fn1)(reinterpret_cast<void*>(pcomp));
    reinterpret_cast<PhysToggleFn>(fn2)(reinterpret_cast<void*>(pcomp));
    return true;
}

uintptr_t WorldComposer::find_paired_server_entity(const fc::bf1::rtti::TypeInfoCatalog& catalog,
                                                   std::string_view client_class,
                                                   uintptr_t client_entity_va,
                                                   const float client_pos[3]) const {
    std::string_view server_class;
    if (client_class == "ClientBreakableModelEntity") {
        server_class = "ServerBreakableModelEntity";
    } else if (client_class == "ClientStaticModelEntity") {
        server_class = "ServerStaticModelEntity";
    } else {
        return 0;
    }

    const auto* ti = catalog.find_by_name(server_class);
    if (!ti || !ti->is_class || ti->type_info_va == 0) return 0;

    uintptr_t client_data = 0;
    if (!fc::mem::safe_read(client_entity_va + VerifiedFactoryOffsets::kEntityData, client_data) ||
        !fc::mem::is_canonical_user_ptr(client_data)) {
        return 0;
    }

    uintptr_t node = 0;
    if (!fc::mem::safe_read(ti->type_info_va + VerifiedFactoryOffsets::kServerClassInfoListHead, node) ||
        !fc::mem::is_canonical_user_ptr(node) || (node & (1ULL << 63))) {
        return 0;
    }

    uintptr_t best_va = 0;
    float best_d2 = 0.25f; // within 0.5m exact match
    size_t steps = 0;
    while (fc::mem::is_canonical_user_ptr(node) && steps < 8192) {
        const uintptr_t ent = node - VerifiedFactoryOffsets::kEntityListNodeOffset;
        uintptr_t sdata = 0;
        if (fc::mem::safe_read(ent + VerifiedFactoryOffsets::kEntityData, sdata) && sdata == client_data) {
            fc::bf1::world::Mat4 smat{};
            if (read_entity_transform(ent, smat)) {
                const float dx = smat.m[12] - client_pos[0];
                const float dy = smat.m[13] - client_pos[1];
                const float dz = smat.m[14] - client_pos[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < best_d2) {
                    best_d2 = d2;
                    best_va = ent;
                    if (d2 < 1e-4f) break;
                }
            }
        }
        uintptr_t next = 0;
        if (!fc::mem::safe_read(node, next) || next == node || !fc::mem::is_canonical_user_ptr(next)) {
            break;
        }
        node = next;
        ++steps;
    }

    return best_va;
}

bool WorldComposer::read_entity_transform(uintptr_t entity_va, fc::bf1::world::Mat4& out_mat) const {
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(entity_va, vt) || !is_module_vtable(vt)) return false;
    uintptr_t fn_va = 0;
    if (!fc::mem::safe_read(vt + VerifiedFactoryOffsets::kVtGetTransform * sizeof(uintptr_t), fn_va) ||
        !is_module_vtable(fn_va)) {
        return false;
    }
    alignas(16) fc::bf1::world::Mat4 tmp{};
    using GetTransformFn = void(__fastcall*)(void*, void*);
    reinterpret_cast<GetTransformFn>(fn_va)(reinterpret_cast<void*>(entity_va), &tmp);
    out_mat = tmp;
    return true;
}

bool WorldComposer::write_entity_transform(uintptr_t entity_va, const fc::bf1::world::Mat4& mat) const {
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(entity_va, vt) || !is_module_vtable(vt)) return false;
    uintptr_t fn_va = 0;
    if (!fc::mem::safe_read(vt + VerifiedFactoryOffsets::kVtSetTransform * sizeof(uintptr_t), fn_va) ||
        !is_module_vtable(fn_va)) {
        return false;
    }
    alignas(16) fc::bf1::world::Mat4 aligned_mat = mat;
    using SetTransformFn = void(__fastcall*)(void*, const void*);
    reinterpret_cast<SetTransformFn>(fn_va)(reinterpret_cast<void*>(entity_va), &aligned_mat);
    return true;
}

bool WorldComposer::send_entity_event(uintptr_t entity_va, uint32_t event_id) const {
    uintptr_t vt = 0;
    if (!fc::mem::safe_read(entity_va, vt) || !is_module_vtable(vt)) return false;
    uintptr_t fn_va = 0;
    if (!fc::mem::safe_read(vt + VerifiedFactoryOffsets::kVtOnEvent * sizeof(uintptr_t), fn_va) ||
        !is_module_vtable(fn_va)) {
        return false;
    }
    EntityEvent ev{};
    ev.event_id = event_id;
    using OnEventFn = void(__fastcall*)(void*, const EntityEvent*);
    reinterpret_cast<OnEventFn>(fn_va)(reinterpret_cast<void*>(entity_va), &ev);
    return true;
}

std::vector<NearbySceneObject> WorldComposer::inspect_nearby_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    const float origin[3],
    float radius,
    bool include_smg_instances,
    size_t max_results) const {

    std::vector<NearbySceneObject> out;
    if (!ready_ || !world_ || radius <= 0.0f) return out;
    const float radius_sq = radius * radius;

    const char* classes[] = {
        "ClientStaticModelEntity",
        "ClientBreakableModelEntity",
        "ClientDynamicModelEntity"
    };

    for (const char* cls : classes) {
        const auto ents = world_->enumerate_entities_on_engine_thread(catalog, cls, 4096);
        for (const auto& e : ents) {
            if (!e.has_transform) continue;
            const float dx = e.position[0] - origin[0];
            const float dy = e.position[1] - origin[1];
            const float dz = e.position[2] - origin[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 > radius_sq) continue;

            NearbySceneObject item{};
            item.entity_va = e.entity_va;
            item.entity_class = cls;
            item.asset_name = read_entity_mesh_name(e.entity_va, cls, item.mesh_model_va);
            item.pos[0] = e.position[0];
            item.pos[1] = e.position[1];
            item.pos[2] = e.position[2];
            item.distance = std::sqrt(d2);
            item.active = is_entity_active(e.entity_va);
            item.physics_in_world = is_physics_in_world(e.entity_va, item.has_physics);
            out.push_back(std::move(item));
        }
    }

    if (include_smg_instances) {
        const auto smgs = world_->enumerate_entities_on_engine_thread(catalog, "ClientStaticModelGroupEntity", 1024);
        for (const auto& g : smgs) {
            uintptr_t pcomp = 0;
            if (!fc::mem::safe_read(g.entity_va + VerifiedFactoryOffsets::kEntityPhysicsComp, pcomp) ||
                !fc::mem::is_canonical_user_ptr(pcomp)) {
                continue;
            }
            uintptr_t vec_begin = 0, vec_end = 0;
            if (!fc::mem::safe_read(pcomp + VerifiedFactoryOffsets::kPhysSmgMeshVecBegin, vec_begin) ||
                !fc::mem::safe_read(pcomp + VerifiedFactoryOffsets::kPhysSmgMeshVecEnd, vec_end) ||
                !fc::mem::is_canonical_user_ptr(vec_begin) || vec_end <= vec_begin) {
                continue;
            }
            const size_t cnt = (vec_end - vec_begin) / sizeof(uintptr_t);
            if (cnt == 0 || cnt > 20000) continue;

            for (size_t idx = 0; idx < cnt; ++idx) {
                uintptr_t rme = 0;
                if (!fc::mem::safe_read(vec_begin + idx * sizeof(uintptr_t), rme) ||
                    !fc::mem::is_canonical_user_ptr(rme)) {
                    continue;
                }
                float pos[3]{};
                if (!fc::mem::safe_read_bytes(rme + VerifiedFactoryOffsets::kRmeTransform + 0x30, pos, sizeof(pos))) {
                    continue;
                }
                const float dx = pos[0] - origin[0];
                const float dy = pos[1] - origin[1];
                const float dz = pos[2] - origin[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > radius_sq) continue;

                uintptr_t mm = 0, ma = 0;
                std::string mname;
                if (fc::mem::safe_read(rme + VerifiedFactoryOffsets::kRmeMeshModel, mm) &&
                    fc::mem::is_canonical_user_ptr(mm) &&
                    fc::mem::safe_read(mm + VerifiedFactoryOffsets::kRmeMeshModelAsset, ma)) {
                    mname = read_asset_name(ma);
                }

                NearbySceneObject item{};
                item.entity_va = g.entity_va;
                item.entity_class = "ClientStaticModelGroupEntity";
                item.asset_name = std::move(mname);
                item.pos[0] = pos[0];
                item.pos[1] = pos[1];
                item.pos[2] = pos[2];
                item.distance = std::sqrt(d2);
                item.active = true;
                item.has_physics = true;
                item.physics_in_world = true;
                item.mesh_model_va = mm;
                item.group_index = static_cast<int32_t>(idx);
                out.push_back(std::move(item));
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const NearbySceneObject& a, const NearbySceneObject& b) {
        return a.distance < b.distance;
    });
    if (out.size() > max_results) {
        out.resize(max_results);
    }
    return out;
}

std::vector<LoadedMeshEntry> WorldComposer::list_loaded_meshes_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    std::string_view filter_substr,
    size_t max_results) const {

    std::vector<LoadedMeshEntry> out;
    if (!ready_ || !world_) return out;

    std::unordered_map<std::string, size_t> dedup;
    const char* classes[] = {"ClientStaticModelEntity", "ClientBreakableModelEntity"};

    for (const char* cls : classes) {
        const auto ents = world_->enumerate_entities_on_engine_thread(catalog, cls, 4096);
        for (const auto& e : ents) {
            uintptr_t mm_va = 0;
            std::string name = read_entity_mesh_name(e.entity_va, cls, mm_va);
            if (name.empty() || mm_va == 0) continue;
            if (!contains_icase(name, filter_substr)) continue;

            const std::string key = std::string(cls) + "|" + name;
            auto it = dedup.find(key);
            if (it != dedup.end()) {
                out[it->second].instance_count++;
                continue;
            }

            uintptr_t ma_va = 0;
            fc::mem::safe_read(mm_va + VerifiedFactoryOffsets::kMeshModelAsset, ma_va);

            LoadedMeshEntry entry{};
            entry.asset_name = std::move(name);
            entry.entity_class = cls;
            entry.mesh_model_va = mm_va;
            entry.mesh_asset_va = ma_va;
            entry.instance_count = 1;
            dedup.emplace(key, out.size());
            out.push_back(std::move(entry));
        }
    }

    std::sort(out.begin(), out.end(), [](const LoadedMeshEntry& a, const LoadedMeshEntry& b) {
        return a.asset_name < b.asset_name;
    });
    if (out.size() > max_results) {
        out.resize(max_results);
    }
    return out;
}

MutatedEntityRecord& WorldComposer::get_or_record_original(uintptr_t entity_va,
                                                           uintptr_t paired_server_va,
                                                           std::string_view entity_class,
                                                           std::string_view asset_name,
                                                           uintptr_t mesh_model_va) {
    for (auto& rec : mutated_) {
        if (rec.entity_va == entity_va) {
            if (rec.paired_server_va == 0 && paired_server_va != 0) {
                rec.paired_server_va = paired_server_va;
            }
            return rec;
        }
    }

    MutatedEntityRecord rec{};
    rec.entity_va = entity_va;
    rec.paired_server_va = paired_server_va;
    rec.entity_class = std::string(entity_class);
    rec.orig_asset_name = std::string(asset_name);
    rec.orig_mesh_model_va = mesh_model_va;
    rec.was_active = is_entity_active(entity_va);
    rec.has_orig_transform = read_entity_transform(entity_va, rec.orig_transform);
    mutated_.push_back(std::move(rec));
    return mutated_.back();
}

bool WorldComposer::delete_entity_engine_thread(uintptr_t entity_va,
                                                uintptr_t paired_server_va,
                                                std::string_view entity_class,
                                                std::string_view asset_name,
                                                uintptr_t mesh_model_va) {
    MutatedEntityRecord& rec = get_or_record_original(entity_va, paired_server_va, entity_class, asset_name, mesh_model_va);
    if (rec.hidden) {
        return true;
    }

    // Native EventId_Disable (0xF90216B1) cleanly unregisters BOTH the visual MeshModel
    // from WorldRenderScene AND the Client Havok physics bodies. If a local Server* twin
    // exists (offline/listen server), also disable its Server Havok collision to prevent rubber-banding.
    bool has_phys = false;
    is_physics_in_world(entity_va, has_phys);

    if (!send_entity_event(entity_va, VerifiedFactoryOffsets::kEventIdDisable)) {
        return false;
    }

    bool server_synced = false;
    if (rec.paired_server_va != 0) {
        server_synced = set_physics_collision_enabled(rec.paired_server_va, false);
    }

    rec.hidden = true;
    fc::log::info("factory", "deleted entity (Client visual+physics + Server physics parity)", {
        {"va", hex_va(entity_va)},
        {"server_va", hex_va(rec.paired_server_va)},
        {"server_synced", server_synced ? "true" : "false"},
        {"class", std::string(entity_class)},
        {"asset", std::string(asset_name)},
        {"has_physics", has_phys ? "true" : "false"}
    });
    return true;
}

bool WorldComposer::disable_collision_engine_thread(uintptr_t entity_va,
                                                    uintptr_t paired_server_va,
                                                    std::string_view entity_class,
                                                    std::string_view asset_name,
                                                    uintptr_t mesh_model_va) {
    MutatedEntityRecord& rec = get_or_record_original(entity_va, paired_server_va, entity_class, asset_name, mesh_model_va);
    if (rec.collision_disabled) {
        return true;
    }
    if (!set_physics_collision_enabled(entity_va, false)) {
        return false;
    }
    bool server_synced = false;
    if (rec.paired_server_va != 0) {
        server_synced = set_physics_collision_enabled(rec.paired_server_va, false);
    }
    rec.collision_disabled = true;
    fc::log::info("factory", "disabled Havok collision only (Client + Server, visual mesh preserved)", {
        {"va", hex_va(entity_va)},
        {"server_va", hex_va(rec.paired_server_va)},
        {"server_synced", server_synced ? "true" : "false"},
        {"class", std::string(entity_class)},
        {"asset", std::string(asset_name)}
    });
    return true;
}

bool WorldComposer::replace_mesh_engine_thread(uintptr_t entity_va,
                                               uintptr_t paired_server_va,
                                               std::string_view entity_class,
                                               std::string_view asset_name,
                                               uintptr_t cur_mesh_model_va,
                                               uintptr_t target_mesh_model_va) {
    const size_t mm_off = mesh_model_offset_for_class(entity_class);
    if (mm_off == 0 || !fc::mem::is_canonical_user_ptr(target_mesh_model_va)) {
        return false;
    }

    MutatedEntityRecord& rec = get_or_record_original(entity_va, paired_server_va, entity_class, asset_name, cur_mesh_model_va);

    // 1. Disable cleanly removes the current MeshSet render handle from WorldRenderScene.
    if (is_entity_active(entity_va)) {
        send_entity_event(entity_va, VerifiedFactoryOffsets::kEventIdDisable);
    }

    // 2. Swap MeshModel* (pointing to a resident MeshAsset + MeshSet in the active level bundle).
    *reinterpret_cast<uintptr_t*>(entity_va + mm_off) = target_mesh_model_va;
    rec.mesh_swapped = true;

    // 3. Re-enable triggers vt[46], which reads [entity + mm_off] and registers the replacement MeshSet.
    send_entity_event(entity_va, VerifiedFactoryOffsets::kEventIdEnable);
    rec.hidden = false;

    fc::log::info("factory", "replaced entity MeshModel live", {
        {"va", hex_va(entity_va)},
        {"class", std::string(entity_class)},
        {"orig_asset", std::string(asset_name)},
        {"new_mesh_model", hex_va(target_mesh_model_va)}
    });
    return true;
}

bool WorldComposer::move_entity_engine_thread(uintptr_t entity_va,
                                              uintptr_t paired_server_va,
                                              std::string_view entity_class,
                                              std::string_view asset_name,
                                              uintptr_t mesh_model_va,
                                              const WorldRule& rule) {
    MutatedEntityRecord& rec = get_or_record_original(entity_va, paired_server_va, entity_class, asset_name, mesh_model_va);
    if (!rec.has_orig_transform) return false;

    fc::bf1::world::Mat4 next = rec.orig_transform;
    if (rule.has_target_pos) {
        next.m[12] = rule.target_pos[0];
        next.m[13] = rule.target_pos[1];
        next.m[14] = rule.target_pos[2];
    }
    if (rule.has_offset) {
        next.m[12] += rule.offset[0];
        next.m[13] += rule.offset[1];
        next.m[14] += rule.offset[2];
    }

    // Disable -> SetTransform -> Enable ensures both WorldRenderScene AND Havok static bodies
    // re-register cleanly at the new transform even when TeleportPhysicsOnTransformChanges == false.
    const bool was_active = is_entity_active(entity_va);
    if (was_active) {
        send_entity_event(entity_va, VerifiedFactoryOffsets::kEventIdDisable);
    }
    const bool ok = write_entity_transform(entity_va, next);
    if (was_active) {
        send_entity_event(entity_va, VerifiedFactoryOffsets::kEventIdEnable);
    }
    if (!ok) {
        return false;
    }

    if (rec.paired_server_va != 0) {
        set_physics_collision_enabled(rec.paired_server_va, false);
        write_entity_transform(rec.paired_server_va, next);
        set_physics_collision_enabled(rec.paired_server_va, true);
    }

    rec.physics_moved = true;
    fc::log::info("factory", "moved entity transform (Client + Server physics parity)", {
        {"va", hex_va(entity_va)},
        {"server_va", hex_va(rec.paired_server_va)},
        {"class", std::string(entity_class)},
        {"asset", std::string(asset_name)}
    });
    return true;
}

ApplyRulesSummary WorldComposer::apply_rules_on_engine_thread(const fc::bf1::rtti::TypeInfoCatalog& catalog) {
    ApplyRulesSummary sum{};
    if (!ready_ || !world_) return sum;

    std::vector<WorldRule> rules_copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        rules_copy = rules_;
    }
    if (rules_copy.empty()) return sum;

    // Pre-fetch resident MeshModels so ReplaceMesh rules obey the bundle safety invariant.
    const auto resident_meshes = list_loaded_meshes_on_engine_thread(catalog, "", 2048);

    const char* supported_classes[] = {
        "ClientStaticModelEntity",
        "ClientBreakableModelEntity"
    };

    for (const auto& rule : rules_copy) {
        sum.rules_evaluated++;

        for (const char* cls : supported_classes) {
            if (!rule.entity_class.empty() && rule.entity_class != "*" &&
                to_lower_ascii(rule.entity_class) != to_lower_ascii(cls)) {
                continue;
            }

            // Resolve bundle-safe target MeshModel for ReplaceMesh (same class ABI layout)
            uintptr_t target_mm_va = 0;
            if (rule.action == RuleAction::ReplaceMesh) {
                for (const auto& m : resident_meshes) {
                    if (m.entity_class == cls && contains_icase(m.asset_name, rule.replace_asset)) {
                        target_mm_va = m.mesh_model_va;
                        break;
                    }
                }
                if (target_mm_va == 0) {
                    sum.bundle_misses++;
                    fc::log::warn("factory", "ReplaceMesh skipped: target asset not loaded in active level bundle", {
                        {"rule_id", std::to_string(rule.id)},
                        {"class", cls},
                        {"replace_asset", rule.replace_asset}
                    });
                    continue;
                }
            }

            const auto ents = world_->enumerate_entities_on_engine_thread(catalog, cls, 4096);
            for (const auto& e : ents) {
                if (!e.has_transform) continue;

                uintptr_t mm_va = 0;
                std::string asset_name = read_entity_mesh_name(e.entity_va, cls, mm_va);

                // If entity was already mutated previously, match against its original asset name & position
                float match_pos[3] = {e.position[0], e.position[1], e.position[2]};
                std::string match_name = asset_name;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (const auto& rec : mutated_) {
                        if (rec.entity_va == e.entity_va) {
                            match_name = rec.orig_asset_name;
                            if (rec.has_orig_transform) {
                                match_pos[0] = rec.orig_transform.m[12];
                                match_pos[1] = rec.orig_transform.m[13];
                                match_pos[2] = rec.orig_transform.m[14];
                            }
                            break;
                        }
                    }
                }

                if (!matches_rule(rule, cls, match_name, e.entity_va, match_pos)) {
                    continue;
                }

                sum.entities_matched++;
                const uintptr_t paired_server = find_paired_server_entity(catalog, cls, e.entity_va, match_pos);

                std::lock_guard<std::mutex> lk(mu_);
                if (rule.action == RuleAction::Delete) {
                    if (delete_entity_engine_thread(e.entity_va, paired_server, cls, match_name, mm_va)) {
                        sum.entities_deleted++;
                    }
                } else if (rule.action == RuleAction::ReplaceMesh) {
                    if (replace_mesh_engine_thread(e.entity_va, paired_server, cls, match_name, mm_va, target_mm_va)) {
                        sum.entities_replaced++;
                        if (rule.has_offset || rule.has_target_pos) {
                            move_entity_engine_thread(e.entity_va, paired_server, cls, match_name, mm_va, rule);
                        }
                    }
                } else if (rule.action == RuleAction::Move) {
                    if (move_entity_engine_thread(e.entity_va, paired_server, cls, match_name, mm_va, rule)) {
                        sum.entities_moved++;
                    }
                } else if (rule.action == RuleAction::DisableCollision) {
                    if (disable_collision_engine_thread(e.entity_va, paired_server, cls, match_name, mm_va)) {
                        sum.entities_collision_disabled++;
                    }
                }
            }
        }
    }

    return sum;
}

uint32_t WorldComposer::restore_all_on_engine_thread() {
    if (!ready_) return 0;

    std::vector<MutatedEntityRecord> to_restore;
    {
        std::lock_guard<std::mutex> lk(mu_);
        to_restore.swap(mutated_);
    }

    uint32_t restored = 0;
    for (auto it = to_restore.rbegin(); it != to_restore.rend(); ++it) {
        const auto& rec = *it;
        if (!fc::mem::is_canonical_user_ptr(rec.entity_va)) continue;
        uintptr_t vt = 0;
        if (!fc::mem::safe_read(rec.entity_va, vt) || !is_module_vtable(vt)) continue;

        // Disable first so transform + MeshModel + collision restoration applies atomically before Enable re-adds visual & Havok physics.
        const bool need_reinit = rec.mesh_swapped || rec.physics_moved || rec.hidden || rec.collision_disabled;
        if (need_reinit && is_entity_active(rec.entity_va)) {
            send_entity_event(rec.entity_va, VerifiedFactoryOffsets::kEventIdDisable);
        }

        const size_t mm_off = mesh_model_offset_for_class(rec.entity_class);
        if (rec.mesh_swapped && mm_off != 0 && fc::mem::is_canonical_user_ptr(rec.orig_mesh_model_va)) {
            *reinterpret_cast<uintptr_t*>(rec.entity_va + mm_off) = rec.orig_mesh_model_va;
        }

        if (rec.physics_moved && rec.has_orig_transform) {
            write_entity_transform(rec.entity_va, rec.orig_transform);
        }

        if (need_reinit && rec.was_active) {
            send_entity_event(rec.entity_va, VerifiedFactoryOffsets::kEventIdEnable);
        }

        if (rec.paired_server_va != 0 && (rec.hidden || rec.collision_disabled || rec.physics_moved)) {
            if (rec.physics_moved && rec.has_orig_transform) {
                write_entity_transform(rec.paired_server_va, rec.orig_transform);
            }
            set_physics_collision_enabled(rec.paired_server_va, true);
        }

        restored++;
    }

    if (restored > 0) {
        fc::log::info("factory", "restored mutated entities", {{"count", std::to_string(restored)}});
    }
    return restored;
}

void WorldComposer::on_level_check_engine_thread(const fc::bf1::rtti::TypeInfoCatalog* catalog) {
    if (!ready_ || !world_) return;

    const uintptr_t cur_level = world_->get_client_level();
    bool has_rules = false;
    bool level_changed = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        has_rules = !rules_.empty();
        if (cur_level != last_level_va_) {
            // Level transitioned: discard pointers from previous level immediately (never dereference old level!)
            mutated_.clear();
            last_level_va_ = cur_level;
            level_settle_frames_ = (cur_level != 0 && has_rules) ? 120u : 0u;
            level_changed = true;
        } else if (level_settle_frames_ > 0) {
            --level_settle_frames_;
            if (level_settle_frames_ == 0 && cur_level != 0 && has_rules && catalog && !catalog->types.empty()) {
                // Unlock before calling apply_rules_on_engine_thread
                level_changed = false;
            } else {
                return;
            }
        } else {
            return;
        }
    }

    if (level_changed) {
        fc::log::info("factory", "level transition detected; cleared stale mutation records");
        return;
    }

    // Settle countdown reached 0 on newly loaded level -> auto-apply declarative rules!
    if (catalog && !catalog->types.empty()) {
        const auto sum = apply_rules_on_engine_thread(*catalog);
        fc::log::info("factory", "auto-applied declarative rules on newly loaded level", {
            {"rules", std::to_string(sum.rules_evaluated)},
            {"matched", std::to_string(sum.entities_matched)},
            {"deleted", std::to_string(sum.entities_deleted)},
            {"replaced", std::to_string(sum.entities_replaced)},
            {"moved", std::to_string(sum.entities_moved)}
        });
    }
}

} // namespace fc::bf1::factory
