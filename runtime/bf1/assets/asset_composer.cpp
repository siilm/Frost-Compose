#include "asset_composer.hpp"

#include "../../core/log.hpp"
#include "../../core/pattern_scanner.hpp"
#include "../../core/memory.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace fc::bf1::assets {

namespace {

// Verified on BF1OFFLINE.exe (SHA256 60D78C35..., TimeDateStamp 0x5B92A7FA):
// 1. g_MeshSetRegistry (RVA 0x39E7080):
//    140F55663: 48 8B 05 <disp32>  mov rax, [g_MeshSetRegistry]
//               48 8B 48 10        mov rcx, [rax+0x10]
//               48 89 4D D7        mov [rbp-0x29], rcx
//               4D 8B 6C 24 28     mov r13, [r12+0x28]
//               49 63 44 24 30     movsxd rax, dword ptr [r12+0x30]
//               48 C1 E0 04        shl rax, 4
constexpr const char* kMeshSetRegistryPattern =
    "48 8B 05 ? ? ? ? 48 8B 48 10 48 89 4D D7 4D 8B 6C 24 28 49 63 44 24 30 48 C1 E0 04";

// 2. g_MeshVariationManager (RVA 0x39E6B90):
//    140F5C537: 48 8B 0D <disp32>  mov rcx, [g_MeshVariationManager]
//               83 F8 07           cmp eax, 7
//               41 0F 94 C4        sete r12b
//               48 85 C9           test rcx, rcx
//               74 05              je +5
//               E8 ...             call MeshVariationManager::Update
constexpr const char* kMeshVariationMgrPattern =
    "48 8B 0D ? ? ? ? 83 F8 07 41 0F 94 C4 48 85 C9 74 05 E8";

// 3. g_ResourceManager (RVA 0x3767478):
//    140365132: 4C 8B 3D <disp32>  mov r15, [g_ResourceManager]
//               49 8D 9F 00 63 02 00  lea rbx, [r15+0x26300]
//               48 8B CB           mov rcx, rbx
//               E8 ...             call Mutex::Lock
//               90                 nop
//               45 8B 87 A8        mov r8d, [r15+0x268A8]
constexpr const char* kResourceMgrPattern =
    "4C 8B 3D ? ? ? ? 49 8D 9F 00 63 02 00 48 8B CB E8 ? ? ? ? 90 45 8B 87 A8";

// 4. ResourceManager::loadBundle (RVA 0x362600) + ResourceManager::isTicketDone (RVA 0x3631F0):
//    1402EF4A8 callsite:
//      +36: E8 <rel32> call RM_loadBundle
//      +45: E8 <rel32> call RM_isTicketDone
constexpr const char* kRmLoadBundleCallsitePattern =
    "48 83 E0 FC 48 89 45 30 33 D2 89 5C 24 30 89 5C 24 28 48 89 5C 24 20 "
    "44 8D 4A 01 4C 8D 45 30 48 8D 4C 24 50 E8 ? ? ? ? 8B 4C 24 50 E8 ? ? ? ? 84 C0 75 19";

constexpr size_t kResourceMgrSuperBundleMgrOffset = 0x26360;
constexpr size_t kSbmNamesVecBeginOffset = 0x30;
constexpr size_t kSbmNamesVecEndOffset = 0x38;

constexpr size_t kSoldierActiveWeaponOffset = 0x6C0;
constexpr size_t kSoldierCustomizationOffset = 0x748;

constexpr size_t kWeaponDataOffset = 0x30;
constexpr size_t kWeaponDataNameOffset = 0x180;
constexpr size_t kWeaponDataBlueprintOffset = 0x1D0;
constexpr size_t kWeapon1PVecOffset = 0x90;
constexpr size_t kWeapon3PVecOffset = 0xB0;
constexpr size_t kWeaponMeshEntryStride = 0x58;

constexpr size_t kCustArrayOffset = 0x58;
constexpr size_t kCustCapOffset = 0x60;
constexpr size_t kCustCountOffset = 0x64;
constexpr size_t kCustEntryStride = 0x38;

constexpr size_t kAssetNamePtrOffset = 0x10;
constexpr size_t kMeshSetLayoutOffset = 0x20;
constexpr size_t kMeshSetLayoutLod0Offset = 0x20;
constexpr size_t kMeshSetLayoutFullNameOffset = 0x58;
constexpr size_t kMeshSetLayoutShortNameOffset = 0x60;
constexpr size_t kMeshSetLayoutNameHashOffset = 0x68;
constexpr size_t kMeshSetLayoutMeshTypeOffset = 0x6C;
constexpr size_t kMeshSetLayoutFlagsOffset = 0x88;
constexpr size_t kMeshSetLodBoneCountOffset = 0xA4;

std::string hex_va(uintptr_t va) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(va));
    return buf;
}

bool safe_write_bytes(uintptr_t addr, const void* data, size_t size) noexcept {
    if (!fc::mem::is_canonical_user_ptr(addr) || !data || size == 0) return false;
    SIZE_T written = 0;
    return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr), data, size, &written) != 0 &&
           written == size;
}

template <typename T>
bool safe_write(uintptr_t addr, const T& val) noexcept {
    return safe_write_bytes(addr, &val, sizeof(T));
}

std::string read_asset_name_safe(uintptr_t asset_va) {
    if (!fc::mem::is_canonical_user_ptr(asset_va)) return {};
    uintptr_t str_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(asset_va + kAssetNamePtrOffset, str_va)) return {};
    if (!fc::mem::is_canonical_user_ptr(str_va)) return {};
    std::string out;
    if (!fc::mem::safe_read_cstr(str_va, out, 200)) return {};
    return out;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

} // namespace

bool AssetComposer::parse_rule_kind(const std::string& s, AssetRuleKind& out_kind) {
    const std::string low = to_lower_ascii(s);
    if (low == "replace_weapon") {
        out_kind = AssetRuleKind::ReplaceWeapon;
        return true;
    }
    if (low == "replace_soldier_part" || low == "replace_part") {
        out_kind = AssetRuleKind::ReplaceSoldierPart;
        return true;
    }
    if (low == "add_soldier_part" || low == "add_part") {
        out_kind = AssetRuleKind::AddSoldierPart;
        return true;
    }
    return false;
}

const char* AssetComposer::rule_kind_to_string(AssetRuleKind kind) noexcept {
    switch (kind) {
        case AssetRuleKind::ReplaceWeapon:      return "replace_weapon";
        case AssetRuleKind::ReplaceSoldierPart: return "replace_soldier_part";
        case AssetRuleKind::AddSoldierPart:     return "add_soldier_part";
    }
    return "unknown";
}

const char* AssetComposer::mesh_type_to_string(uint32_t mesh_type) noexcept {
    switch (mesh_type) {
        case 0: return "Rigid";
        case 1: return "Skinned";
        case 2: return "Composite";
        default: return "Unknown";
    }
}

bool AssetComposer::icase_contains(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) ==
                   std::tolower(static_cast<unsigned char>(b));
        });
    return it != haystack.end();
}

bool AssetComposer::is_root_level_bundle_path(const std::string& bundle_name) {
    // Root level bundles (e.g. "xpack2/levels/mp/mp_tsaritsyn/mp_tsaritsyn" or "levels/mp/mp_amiens/mp_amiens")
    // end in "/<map>/<map>" under a "/levels/" path and contain LevelData/Terrain/Enlighten singletons
    // that conflict with an already-loaded active level.
    std::string low = to_lower_ascii(bundle_name);
    for (char& c : low) {
        if (c == '\\') c = '/';
    }
    if (low.find("levels/") == std::string::npos) return false;
    const size_t last_slash = low.rfind('/');
    if (last_slash == std::string::npos || last_slash == 0) return false;
    const size_t prev_slash = low.rfind('/', last_slash - 1);
    if (prev_slash == std::string::npos) return false;
    const std::string tail = low.substr(last_slash + 1);
    const std::string parent = low.substr(prev_slash + 1, last_slash - prev_slash - 1);
    return !tail.empty() && tail == parent;
}

bool AssetComposer::init(const fc::pe::ModuleFingerprint& host_fp,
                         fc::bf1::world::WorldService* world_service) {
    world_service_ = world_service;
    mesh_set_registry_ptr_va_ = 0;
    variation_mgr_ptr_va_ = 0;
    ready_ = false;

    if (!world_service_ || host_fp.image_base == 0) {
        return false;
    }

    auto resolve_rip = [&](const char* name, const char* pat) -> uintptr_t {
        const auto res = fc::scan::scan_module_unique(host_fp, name, pat);
        if (!res.ok) {
            return 0;
        }
        uintptr_t target = 0;
        if (!fc::scan::resolve_rip_rel(res.address, 3, 7, target)) {
            return 0;
        }
        return target;
    };

    mesh_set_registry_ptr_va_ = resolve_rip("g_MeshSetRegistry", kMeshSetRegistryPattern);
    variation_mgr_ptr_va_ = resolve_rip("g_MeshVariationManager", kMeshVariationMgrPattern);
    resource_mgr_ptr_va_ = resolve_rip("g_ResourceManager", kResourceMgrPattern);

    rm_load_bundle_va_ = 0;
    rm_is_ticket_done_va_ = 0;
    {
        const auto res = fc::scan::scan_module_unique(host_fp, "RM_loadBundle_callsite", kRmLoadBundleCallsitePattern);
        if (res.ok) {
            fc::scan::resolve_rip_rel(res.address + 36, 1, 5, rm_load_bundle_va_);
            fc::scan::resolve_rip_rel(res.address + 45, 1, 5, rm_is_ticket_done_va_);
        }
    }

    ready_ = (mesh_set_registry_ptr_va_ != 0 && variation_mgr_ptr_va_ != 0);

    fc::log::info("assets", "AssetComposer initialized", {
        {"ready", ready_ ? "true" : "false"},
        {"bundle_loader_ready", is_bundle_loader_ready() ? "true" : "false"},
        {"mesh_set_registry_rva", mesh_set_registry_ptr_va_
            ? hex_va(mesh_set_registry_ptr_va_ - host_fp.image_base) : "0x0"},
        {"variation_mgr_rva", variation_mgr_ptr_va_
            ? hex_va(variation_mgr_ptr_va_ - host_fp.image_base) : "0x0"},
        {"resource_mgr_rva", resource_mgr_ptr_va_
            ? hex_va(resource_mgr_ptr_va_ - host_fp.image_base) : "0x0"},
        {"rm_load_bundle_rva", rm_load_bundle_va_
            ? hex_va(rm_load_bundle_va_ - host_fp.image_base) : "0x0"},
        {"rm_is_ticket_done_rva", rm_is_ticket_done_va_
            ? hex_va(rm_is_ticket_done_va_ - host_fp.image_base) : "0x0"}
    });
    return ready_;
}

void AssetComposer::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    rules_.clear();
    orig_weapon_entries_.clear();
    orig_part_entries_.clear();
    orig_part_counts_.clear();
    ready_ = false;
}

bool AssetComposer::read_mesh_set_info(uintptr_t mesh_set_va, LoadedMeshEntry& out) const {
    if (!fc::mem::is_canonical_user_ptr(mesh_set_va)) return false;
    uintptr_t layout_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(mesh_set_va + kMeshSetLayoutOffset, layout_va)) return false;
    if (!fc::mem::is_canonical_user_ptr(layout_va)) return false;

    uintptr_t full_str = 0;
    uintptr_t short_str = 0;
    uint32_t name_hash = 0;
    uint32_t mesh_type = 0;
    uint64_t flags88 = 0;
    if (!fc::mem::safe_read<uintptr_t>(layout_va + kMeshSetLayoutFullNameOffset, full_str)) return false;
    if (!fc::mem::safe_read<uint32_t>(layout_va + kMeshSetLayoutNameHashOffset, name_hash)) return false;
    if (!fc::mem::safe_read<uint32_t>(layout_va + kMeshSetLayoutMeshTypeOffset, mesh_type)) return false;
    fc::mem::safe_read<uintptr_t>(layout_va + kMeshSetLayoutShortNameOffset, short_str);
    fc::mem::safe_read<uint64_t>(layout_va + kMeshSetLayoutFlagsOffset, flags88);

    std::string full_name;
    if (fc::mem::is_canonical_user_ptr(full_str)) {
        fc::mem::safe_read_cstr(full_str, full_name, 220);
    }
    if (full_name.empty()) return false;

    std::string short_name;
    if (fc::mem::is_canonical_user_ptr(short_str)) {
        fc::mem::safe_read_cstr(short_str, short_name, 160);
    }

    uint32_t bone_count = 0;
    uintptr_t lod0_va = 0;
    if (fc::mem::safe_read<uintptr_t>(layout_va + kMeshSetLayoutLod0Offset, lod0_va) &&
        fc::mem::is_canonical_user_ptr(lod0_va)) {
        fc::mem::safe_read<uint32_t>(lod0_va + kMeshSetLodBoneCountOffset, bone_count);
    }

    out.name = std::move(full_name);
    out.short_name = std::move(short_name);
    out.mesh_set_va = mesh_set_va;
    out.name_hash = name_hash;
    out.mesh_type = mesh_type;
    out.bone_count = bone_count;
    out.lod_count = static_cast<uint32_t>((flags88 >> 32) & 0xFFFFu);
    return true;
}

uintptr_t AssetComposer::lookup_variation_for_hash(uint32_t name_hash) const {
    if (!variation_mgr_ptr_va_ || name_hash == 0) return 0;

    uintptr_t mvm = 0;
    if (!fc::mem::safe_read<uintptr_t>(variation_mgr_ptr_va_, mvm) ||
        !fc::mem::is_canonical_user_ptr(mvm)) {
        return 0;
    }

    uintptr_t buckets_va = 0;
    uint32_t nbuckets = 0;
    if (!fc::mem::safe_read<uintptr_t>(mvm + 0x40, buckets_va) ||
        !fc::mem::safe_read<uint32_t>(mvm + 0x48, nbuckets) ||
        !fc::mem::is_canonical_user_ptr(buckets_va) ||
        nbuckets == 0 || nbuckets > 500000) {
        return 0;
    }

    // Fast path: eastl::hashtable bucket for default variation (var_hash == 0) uses key_lo % nbuckets.
    // Note: BF1 hashes the low 32 bits (variationHash) mod nbuckets (verified in 0x14694987b: mov r15d, [r9]; div nbuckets),
    // so bucket[0] contains all default variations (var_hash == 0)!
    uintptr_t first_fallback = 0;
    {
        uintptr_t node = 0;
        if (fc::mem::safe_read<uintptr_t>(buckets_va, node)) {
            uint32_t guard = 0;
            while (fc::mem::is_canonical_user_ptr(node) && guard++ < 4096) {
                uint64_t key = 0;
                uintptr_t var_ptr = 0;
                uintptr_t next_node = 0;
                if (!fc::mem::safe_read<uint64_t>(node + 0x00, key) ||
                    !fc::mem::safe_read<uintptr_t>(node + 0x08, var_ptr) ||
                    !fc::mem::safe_read<uintptr_t>(node + 0x18, next_node)) {
                    break;
                }
                const uint32_t hi = static_cast<uint32_t>((key >> 32) & 0xFFFFFFFFu);
                if (hi == name_hash && fc::mem::is_canonical_user_ptr(var_ptr)) {
                    return var_ptr; // Exact default (var_hash == 0) variation found in O(bucket[0])!
                }
                node = next_node;
            }
        }
    }

    // Fallback: some static props (e.g. streetlamps) only have non-zero variationHash entries.
    // Scan buckets until we find the first matching mesh name_hash.
    for (uint32_t bi = 1; bi < nbuckets; ++bi) {
        uintptr_t node = 0;
        if (!fc::mem::safe_read<uintptr_t>(buckets_va + static_cast<uintptr_t>(bi) * 8, node)) {
            continue;
        }
        uint32_t guard = 0;
        while (fc::mem::is_canonical_user_ptr(node) && guard++ < 64) {
            uint64_t key = 0;
            uintptr_t var_ptr = 0;
            uintptr_t next_node = 0;
            if (!fc::mem::safe_read<uint64_t>(node + 0x00, key) ||
                !fc::mem::safe_read<uintptr_t>(node + 0x08, var_ptr) ||
                !fc::mem::safe_read<uintptr_t>(node + 0x18, next_node)) {
                break;
            }
            const uint32_t hi = static_cast<uint32_t>((key >> 32) & 0xFFFFFFFFu);
            if (hi == name_hash && fc::mem::is_canonical_user_ptr(var_ptr)) {
                first_fallback = var_ptr;
                return first_fallback;
            }
            node = next_node;
        }
    }
    return first_fallback;
}

std::vector<LoadedMeshEntry> AssetComposer::list_loaded_meshes_on_engine_thread(
    const std::string& filter,
    size_t max_results) const {
    std::vector<LoadedMeshEntry> out;
    if (!ready_ || !mesh_set_registry_ptr_va_) return out;

    uintptr_t reg = 0;
    if (!fc::mem::safe_read<uintptr_t>(mesh_set_registry_ptr_va_, reg) ||
        !fc::mem::is_canonical_user_ptr(reg)) {
        return out;
    }

    uintptr_t vec_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(reg + 0x10, vec_va) ||
        !fc::mem::is_canonical_user_ptr(vec_va)) {
        return out;
    }

    uintptr_t begin_va = 0;
    uintptr_t end_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(vec_va + 0x00, begin_va) ||
        !fc::mem::safe_read<uintptr_t>(vec_va + 0x08, end_va) ||
        !fc::mem::is_canonical_user_ptr(begin_va) ||
        end_va < begin_va) {
        return out;
    }

    const size_t byte_len = static_cast<size_t>(end_va - begin_va);
    const size_t count = std::min<size_t>(byte_len / 0x18, 16384);
    if (max_results == 0) max_results = 100;

    for (size_t i = 0; i < count && out.size() < max_results; ++i) {
        const uintptr_t elem_va = begin_va + i * 0x18;
        uintptr_t mesh_set_va = 0;
        if (!fc::mem::safe_read<uintptr_t>(elem_va + 0x08, mesh_set_va) ||
            !fc::mem::is_canonical_user_ptr(mesh_set_va)) {
            continue;
        }

        LoadedMeshEntry entry{};
        if (!read_mesh_set_info(mesh_set_va, entry)) continue;
        if (!filter.empty() && !icase_contains(entry.name, filter)) continue;

        entry.variation_va = lookup_variation_for_hash(entry.name_hash);
        out.push_back(std::move(entry));
    }

    std::sort(out.begin(), out.end(), [](const LoadedMeshEntry& a, const LoadedMeshEntry& b) {
        return a.name < b.name;
    });
    return out;
}

bool AssetComposer::find_loaded_mesh_on_engine_thread(
    const std::string& substr,
    LoadedMeshEntry& out_entry) const {
    if (substr.empty()) return false;
    auto matches = list_loaded_meshes_on_engine_thread(substr, 64);
    if (matches.empty()) return false;

    // Prefer exact short_name or full_name match, then one with a valid variation_va.
    const std::string low = to_lower_ascii(substr);
    for (const auto& m : matches) {
        if ((to_lower_ascii(m.name) == low || to_lower_ascii(m.short_name) == low) &&
            m.variation_va != 0) {
            out_entry = m;
            return true;
        }
    }
    for (const auto& m : matches) {
        if (m.variation_va != 0) {
            out_entry = m;
            return true;
        }
    }
    out_entry = matches.front();
    return true;
}

bool AssetComposer::inspect_soldier_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    SoldierAssetsSnapshot& out_snap) const {
    out_snap = {};
    if (!world_service_ || !world_service_->is_ready()) return false;

    const auto soldiers = world_service_->enumerate_entities_on_engine_thread(
        catalog, "ClientSoldierEntity", 16);
    if (soldiers.empty()) return false;

    // Pick first alive soldier (in offline/local match, local player is ClientSoldierEntity[0]).
    uintptr_t sol_va = soldiers.front().entity_va;
    for (const auto& s : soldiers) {
        uintptr_t aw = 0;
        if (fc::mem::safe_read<uintptr_t>(s.entity_va + kSoldierActiveWeaponOffset, aw) &&
            fc::mem::is_canonical_user_ptr(aw)) {
            sol_va = s.entity_va;
            break;
        }
    }

    out_snap.soldier_va = sol_va;
    fc::mem::safe_read<uintptr_t>(sol_va + kSoldierActiveWeaponOffset, out_snap.active_weapon_va);
    fc::mem::safe_read<uintptr_t>(sol_va + kSoldierCustomizationOffset, out_snap.customization_va);

    // 1. Read ClientSoldierCustomizationComponent parts array
    if (fc::mem::is_canonical_user_ptr(out_snap.customization_va)) {
        uintptr_t arr_va = 0;
        uint32_t cap = 0;
        uint32_t cnt = 0;
        if (fc::mem::safe_read<uintptr_t>(out_snap.customization_va + kCustArrayOffset, arr_va) &&
            fc::mem::safe_read<uint32_t>(out_snap.customization_va + kCustCapOffset, cap) &&
            fc::mem::safe_read<uint32_t>(out_snap.customization_va + kCustCountOffset, cnt) &&
            fc::mem::is_canonical_user_ptr(arr_va) && cnt <= 64) {
            out_snap.part_capacity = cap;
            out_snap.part_count = cnt;
            for (uint32_t i = 0; i < cnt; ++i) {
                const uintptr_t entry_va = arr_va + static_cast<uintptr_t>(i) * kCustEntryStride;
                SoldierPartInfo p{};
                p.index = i;
                p.entry_va = entry_va;
                fc::mem::safe_read<uintptr_t>(entry_va + 0x00, p.mesh_asset_va);
                fc::mem::safe_read<uintptr_t>(entry_va + 0x08, p.mesh_set_va);
                fc::mem::safe_read<uintptr_t>(entry_va + 0x10, p.variation_va);
                fc::mem::safe_read<uint32_t>(entry_va + 0x30, p.mesh_handle);
                p.asset_name = read_asset_name_safe(p.mesh_asset_va);
                LoadedMeshEntry ms_info{};
                if (read_mesh_set_info(p.mesh_set_va, ms_info)) {
                    p.mesh_name = ms_info.name;
                    p.mesh_type = ms_info.mesh_type;
                    p.bone_count = ms_info.bone_count;
                }
                out_snap.parts.push_back(std::move(p));
            }
        }
    }

    // 2. Enumerate all ClientSoldierWeapon entities
    const auto weapons = world_service_->enumerate_entities_on_engine_thread(
        catalog, "ClientSoldierWeapon", 32);
    for (const auto& we : weapons) {
        SoldierWeaponInfo wi{};
        wi.weapon_va = we.entity_va;
        wi.is_active = (we.entity_va == out_snap.active_weapon_va);

        uintptr_t wdata = 0;
        if (fc::mem::safe_read<uintptr_t>(we.entity_va + kWeaponDataOffset, wdata) &&
            fc::mem::is_canonical_user_ptr(wdata)) {
            uintptr_t dg_str = 0;
            if (fc::mem::safe_read<uintptr_t>(wdata + kWeaponDataNameOffset, dg_str) &&
                fc::mem::is_canonical_user_ptr(dg_str)) {
                fc::mem::safe_read_cstr(dg_str, wi.name, 128);
            }
            uintptr_t bp_va = 0;
            if (fc::mem::safe_read<uintptr_t>(wdata + kWeaponDataBlueprintOffset, bp_va) &&
                fc::mem::is_canonical_user_ptr(bp_va)) {
                wi.blueprint = read_asset_name_safe(bp_va);
            }
        }

        auto read_vec = [&](size_t vec_off, std::vector<WeaponMeshSlotInfo>& dst) {
            uintptr_t b = 0, e = 0;
            if (!fc::mem::safe_read<uintptr_t>(we.entity_va + vec_off, b) ||
                !fc::mem::safe_read<uintptr_t>(we.entity_va + vec_off + 8, e) ||
                !fc::mem::is_canonical_user_ptr(b) || e < b) {
                return;
            }
            const size_t sz = static_cast<size_t>(e - b);
            if (sz > 0x4000 || (sz % kWeaponMeshEntryStride) != 0) return;
            const uint32_t cnt = static_cast<uint32_t>(sz / kWeaponMeshEntryStride);
            for (uint32_t i = 0; i < cnt; ++i) {
                const uintptr_t entry_va = b + static_cast<uintptr_t>(i) * kWeaponMeshEntryStride;
                WeaponMeshSlotInfo slot{};
                slot.index = i;
                slot.entry_va = entry_va;
                fc::mem::safe_read<uintptr_t>(entry_va + 0x28, slot.variation_0);
                fc::mem::safe_read<uintptr_t>(entry_va + 0x30, slot.variation_1);
                fc::mem::safe_read<uintptr_t>(entry_va + 0x38, slot.mesh_set_0);
                fc::mem::safe_read<uintptr_t>(entry_va + 0x40, slot.mesh_set_1);
                fc::mem::safe_read<uint32_t>(entry_va + 0x48, slot.handle_0);
                fc::mem::safe_read<uint32_t>(entry_va + 0x4C, slot.handle_1);
                LoadedMeshEntry ms_info{};
                if (read_mesh_set_info(slot.mesh_set_0, ms_info)) {
                    slot.mesh_name = ms_info.name;
                    slot.mesh_type = ms_info.mesh_type;
                    slot.bone_count = ms_info.bone_count;
                }
                dst.push_back(std::move(slot));
            }
        };

        read_vec(kWeapon1PVecOffset, wi.entries_1p);
        read_vec(kWeapon3PVecOffset, wi.entries_3p);
        out_snap.weapons.push_back(std::move(wi));
    }

    return true;
}

uint64_t AssetComposer::add_rule(AssetRule rule) {
    std::lock_guard<std::mutex> lk(mu_);
    rule.id = next_rule_id_++;
    rules_.push_back(std::move(rule));
    return rules_.back().id;
}

bool AssetComposer::remove_rule(uint64_t rule_id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = std::remove_if(rules_.begin(), rules_.end(),
                             [rule_id](const AssetRule& r) { return r.id == rule_id; });
    if (it == rules_.end()) return false;
    rules_.erase(it, rules_.end());
    return true;
}

void AssetComposer::clear_rules() {
    std::lock_guard<std::mutex> lk(mu_);
    rules_.clear();
}

std::vector<AssetRule> AssetComposer::list_rules() const {
    std::lock_guard<std::mutex> lk(mu_);
    return rules_;
}

bool AssetComposer::replace_weapon_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    const std::string& weapon_match,
    const std::string& view,
    const std::string& target_mesh,
    bool allow_cross_type,
    uint32_t& out_slots_mutated,
    std::string& out_resolved_mesh,
    std::string& out_err) {
    out_slots_mutated = 0;
    out_resolved_mesh.clear();

    if (!ready_) {
        out_err = "AssetComposer not ready";
        return false;
    }

    LoadedMeshEntry target{};
    if (!find_loaded_mesh_on_engine_thread(target_mesh, target)) {
        out_err = "Target mesh not found in loaded MeshSet registry: " + target_mesh;
        return false;
    }
    if (!fc::mem::is_canonical_user_ptr(target.variation_va)) {
        out_err = "No MeshMaterialVariation found for target mesh: " + target.name;
        return false;
    }
    out_resolved_mesh = target.name;

    SoldierAssetsSnapshot snap{};
    if (!inspect_soldier_on_engine_thread(catalog, snap)) {
        out_err = "No deployed ClientSoldierEntity found";
        return false;
    }

    const std::string low_view = to_lower_ascii(view.empty() ? "both" : view);
    const bool do_1p = (low_view == "1p" || low_view == "both");
    const bool do_3p = (low_view == "3p" || low_view == "both");
    if (!do_1p && !do_3p) {
        out_err = "Invalid view (expected: 1p | 3p | both)";
        return false;
    }

    const bool want_active = weapon_match.empty() || to_lower_ascii(weapon_match) == "active";
    bool any_weapon_matched = false;
    uint32_t type_blocked = 0;

    std::lock_guard<std::mutex> lk(mu_);

    auto mutate_slots = [&](const std::vector<WeaponMeshSlotInfo>& slots, bool is_1p) {
        for (const auto& slot : slots) {
            if (!fc::mem::is_canonical_user_ptr(slot.mesh_set_0)) continue;
            if (!allow_cross_type && slot.mesh_type != target.mesh_type) {
                ++type_blocked;
                continue;
            }
            if (orig_weapon_entries_.find(slot.entry_va) == orig_weapon_entries_.end()) {
                OriginalWeaponEntry orig{};
                orig.variation_0 = slot.variation_0;
                orig.variation_1 = slot.variation_1;
                orig.mesh_set_0 = slot.mesh_set_0;
                orig.mesh_set_1 = slot.mesh_set_1;
                orig_weapon_entries_[slot.entry_va] = orig;
            }

            safe_write<uintptr_t>(slot.entry_va + 0x28, target.variation_va);
            safe_write<uintptr_t>(slot.entry_va + 0x38, target.mesh_set_va);
            if (is_1p && slot.mesh_set_1 != 0) {
                safe_write<uintptr_t>(slot.entry_va + 0x30, target.variation_va);
                safe_write<uintptr_t>(slot.entry_va + 0x40, target.mesh_set_va);
            }
            ++out_slots_mutated;
        }
    };

    for (const auto& w : snap.weapons) {
        const bool matched = want_active
            ? w.is_active
            : (icase_contains(w.name, weapon_match) || icase_contains(w.blueprint, weapon_match));
        if (!matched) continue;
        any_weapon_matched = true;
        if (do_1p) mutate_slots(w.entries_1p, true);
        if (do_3p) mutate_slots(w.entries_3p, false);
    }

    if (!any_weapon_matched) {
        out_err = "No ClientSoldierWeapon matched: " + weapon_match;
        return false;
    }
    if (out_slots_mutated == 0 && type_blocked > 0) {
        out_err = "Blocked cross-MeshType swap (target is " +
                  std::string(mesh_type_to_string(target.mesh_type)) +
                  "; pass allow_cross_type=true to force)";
        return false;
    }

    fc::log::info("assets", "replaced weapon mesh", {
        {"weapon_match", weapon_match},
        {"view", low_view},
        {"target", target.name},
        {"target_ms", hex_va(target.mesh_set_va)},
        {"target_var", hex_va(target.variation_va)},
        {"slots_mutated", std::to_string(out_slots_mutated)}
    });
    return out_slots_mutated > 0;
}

bool AssetComposer::replace_soldier_part_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    const std::string& part_match,
    int32_t part_index,
    const std::string& target_mesh,
    bool allow_cross_type,
    uint32_t& out_parts_mutated,
    std::string& out_resolved_mesh,
    std::string& out_err) {
    out_parts_mutated = 0;
    out_resolved_mesh.clear();

    if (!ready_) {
        out_err = "AssetComposer not ready";
        return false;
    }

    LoadedMeshEntry target{};
    if (!find_loaded_mesh_on_engine_thread(target_mesh, target)) {
        out_err = "Target mesh not found in loaded MeshSet registry: " + target_mesh;
        return false;
    }
    if (!fc::mem::is_canonical_user_ptr(target.variation_va)) {
        out_err = "No MeshMaterialVariation found for target mesh: " + target.name;
        return false;
    }
    out_resolved_mesh = target.name;

    SoldierAssetsSnapshot snap{};
    if (!inspect_soldier_on_engine_thread(catalog, snap)) {
        out_err = "No deployed ClientSoldierEntity found";
        return false;
    }

    bool any_matched = false;
    uint32_t type_blocked = 0;

    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& p : snap.parts) {
        const bool matched = (part_index >= 0)
            ? (static_cast<int32_t>(p.index) == part_index)
            : (icase_contains(p.asset_name, part_match) || icase_contains(p.mesh_name, part_match));
        if (!matched) continue;
        any_matched = true;

        if (!allow_cross_type && p.mesh_type != target.mesh_type) {
            ++type_blocked;
            continue;
        }

        if (orig_part_entries_.find(p.entry_va) == orig_part_entries_.end()) {
            OriginalPartEntry orig{};
            orig.mesh_asset = p.mesh_asset_va;
            orig.mesh_set = p.mesh_set_va;
            orig.variation = p.variation_va;
            orig_part_entries_[p.entry_va] = orig;
        }

        safe_write<uintptr_t>(p.entry_va + 0x08, target.mesh_set_va);
        safe_write<uintptr_t>(p.entry_va + 0x10, target.variation_va);
        ++out_parts_mutated;
    }

    if (!any_matched) {
        out_err = "No soldier customization part matched";
        return false;
    }
    if (out_parts_mutated == 0 && type_blocked > 0) {
        out_err = "Blocked cross-MeshType soldier part swap (pass allow_cross_type=true to force)";
        return false;
    }

    fc::log::info("assets", "replaced soldier customization part", {
        {"part_match", part_match},
        {"part_index", std::to_string(part_index)},
        {"target", target.name},
        {"target_ms", hex_va(target.mesh_set_va)},
        {"target_var", hex_va(target.variation_va)},
        {"parts_mutated", std::to_string(out_parts_mutated)}
    });
    return out_parts_mutated > 0;
}

bool AssetComposer::add_soldier_part_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog,
    const std::string& target_mesh,
    bool allow_cross_type,
    uint32_t& out_new_index,
    std::string& out_resolved_mesh,
    std::string& out_err) {
    out_new_index = 0;
    out_resolved_mesh.clear();

    if (!ready_) {
        out_err = "AssetComposer not ready";
        return false;
    }

    LoadedMeshEntry target{};
    if (!find_loaded_mesh_on_engine_thread(target_mesh, target)) {
        out_err = "Target mesh not found in loaded MeshSet registry: " + target_mesh;
        return false;
    }
    if (!fc::mem::is_canonical_user_ptr(target.variation_va)) {
        out_err = "No MeshMaterialVariation found for target mesh: " + target.name;
        return false;
    }
    if (!allow_cross_type && target.mesh_type != 1) {
        out_err = "Soldier part addition requires Skinned mesh (pass allow_cross_type=true to force)";
        return false;
    }
    out_resolved_mesh = target.name;

    SoldierAssetsSnapshot snap{};
    if (!inspect_soldier_on_engine_thread(catalog, snap) ||
        !fc::mem::is_canonical_user_ptr(snap.customization_va)) {
        out_err = "No deployed ClientSoldierEntity customization component found";
        return false;
    }

    if (snap.part_count >= snap.part_capacity || snap.parts.empty()) {
        out_err = "Soldier customization part array is full";
        return false;
    }

    uintptr_t arr_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(snap.customization_va + kCustArrayOffset, arr_va) ||
        !fc::mem::is_canonical_user_ptr(arr_va)) {
        out_err = "Failed to read customization parts array";
        return false;
    }

    // Clone flags/template from an existing 3P character gear part (or entry 0).
    const SoldierPartInfo& tmpl = snap.parts.size() > 8 ? snap.parts[8] : snap.parts[0];
    uint8_t tmpl_bytes[kCustEntryStride]{};
    if (!fc::mem::safe_read_bytes(tmpl.entry_va, tmpl_bytes, kCustEntryStride)) {
        out_err = "Failed to read template customization entry";
        return false;
    }

    std::lock_guard<std::mutex> lk(mu_);
    if (orig_part_counts_.find(snap.customization_va) == orig_part_counts_.end()) {
        orig_part_counts_[snap.customization_va] = OriginalPartCount{
            snap.customization_va, snap.part_count
        };
    }

    const uint32_t new_idx = snap.part_count;
    const uintptr_t new_entry_va = arr_va + static_cast<uintptr_t>(new_idx) * kCustEntryStride;

    // Populate new CustomizationMeshEntry: preserve mesh_asset template pointer, set MeshSet + Variation.
    // Set mesh_handle (+0x30) = 0xFFFFFFFF so renderer won't alias an existing MeshModel slot.
    std::memcpy(tmpl_bytes + 0x08, &target.mesh_set_va, sizeof(uintptr_t));
    std::memcpy(tmpl_bytes + 0x10, &target.variation_va, sizeof(uintptr_t));
    const uint32_t invalid_handle = 0xFFFFFFFFu;
    std::memcpy(tmpl_bytes + 0x30, &invalid_handle, sizeof(uint32_t));

    if (!safe_write_bytes(new_entry_va, tmpl_bytes, kCustEntryStride) ||
        !safe_write<uint32_t>(snap.customization_va + kCustCountOffset, new_idx + 1)) {
        out_err = "Failed to write appended soldier customization part";
        return false;
    }

    out_new_index = new_idx;
    fc::log::info("assets", "appended soldier customization part", {
        {"new_index", std::to_string(new_idx)},
        {"target", target.name},
        {"target_ms", hex_va(target.mesh_set_va)},
        {"target_var", hex_va(target.variation_va)}
    });
    return true;
}

AssetApplySummary AssetComposer::apply_rules_on_engine_thread(
    const fc::bf1::rtti::TypeInfoCatalog& catalog) {
    AssetApplySummary sum{};
    const auto rules_copy = list_rules();
    for (const auto& r : rules_copy) {
        std::string resolved, err;
        if (r.kind == AssetRuleKind::ReplaceWeapon) {
            uint32_t cnt = 0;
            if (replace_weapon_on_engine_thread(
                    catalog, r.match, r.view, r.target_mesh, r.allow_cross_type, cnt, resolved, err)) {
                sum.weapons_replaced += cnt;
            } else if (icase_contains(err, "not found")) {
                ++sum.target_misses;
            } else if (icase_contains(err, "cross-MeshType")) {
                ++sum.type_mismatches;
            }
        } else if (r.kind == AssetRuleKind::ReplaceSoldierPart) {
            uint32_t cnt = 0;
            if (replace_soldier_part_on_engine_thread(
                    catalog, r.match, r.part_index, r.target_mesh, r.allow_cross_type, cnt, resolved, err)) {
                sum.parts_replaced += cnt;
            } else if (icase_contains(err, "not found")) {
                ++sum.target_misses;
            } else if (icase_contains(err, "cross-MeshType")) {
                ++sum.type_mismatches;
            }
        } else if (r.kind == AssetRuleKind::AddSoldierPart) {
            uint32_t idx = 0;
            if (add_soldier_part_on_engine_thread(
                    catalog, r.target_mesh, r.allow_cross_type, idx, resolved, err)) {
                ++sum.parts_added;
            } else if (icase_contains(err, "not found")) {
                ++sum.target_misses;
            } else if (icase_contains(err, "cross-MeshType")) {
                ++sum.type_mismatches;
            }
        }
    }
    return sum;
}

size_t AssetComposer::restore_all_on_engine_thread() {
    std::lock_guard<std::mutex> lk(mu_);
    size_t restored = 0;

    for (const auto& [entry_va, orig] : orig_weapon_entries_) {
        safe_write<uintptr_t>(entry_va + 0x28, orig.variation_0);
        safe_write<uintptr_t>(entry_va + 0x30, orig.variation_1);
        safe_write<uintptr_t>(entry_va + 0x38, orig.mesh_set_0);
        safe_write<uintptr_t>(entry_va + 0x40, orig.mesh_set_1);
        ++restored;
    }
    orig_weapon_entries_.clear();

    for (const auto& [entry_va, orig] : orig_part_entries_) {
        safe_write<uintptr_t>(entry_va + 0x00, orig.mesh_asset);
        safe_write<uintptr_t>(entry_va + 0x08, orig.mesh_set);
        safe_write<uintptr_t>(entry_va + 0x10, orig.variation);
        ++restored;
    }
    orig_part_entries_.clear();

    for (const auto& [cust_va, orig] : orig_part_counts_) {
        safe_write<uint32_t>(cust_va + kCustCountOffset, orig.original_count);
        ++restored;
    }
    orig_part_counts_.clear();

    if (restored > 0) {
        fc::log::info("assets", "restored mutated soldier/weapon assets", {
            {"count", std::to_string(restored)}
        });
    }
    return restored;
}

size_t AssetComposer::mutated_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return orig_weapon_entries_.size() + orig_part_entries_.size() + orig_part_counts_.size();
}

void AssetComposer::on_level_changed_engine_thread(const std::string& new_level_name) {
    std::lock_guard<std::mutex> lk(mu_);
    if (new_level_name != last_level_name_) {
        last_level_name_ = new_level_name;
        // Entity addresses are invalidated on level reload; drop stale backups.
        orig_weapon_entries_.clear();
        orig_part_entries_.clear();
        orig_part_counts_.clear();
    }
}

std::vector<std::string> AssetComposer::list_registered_superbundles(const std::string& filter) const {
    std::vector<std::string> out;
    if (!resource_mgr_ptr_va_) return out;

    uintptr_t rm = 0;
    if (!fc::mem::safe_read<uintptr_t>(resource_mgr_ptr_va_, rm) ||
        !fc::mem::is_canonical_user_ptr(rm)) {
        return out;
    }
    uintptr_t sbm = 0;
    if (!fc::mem::safe_read<uintptr_t>(rm + kResourceMgrSuperBundleMgrOffset, sbm) ||
        !fc::mem::is_canonical_user_ptr(sbm)) {
        return out;
    }
    uintptr_t b = 0, e = 0;
    if (!fc::mem::safe_read<uintptr_t>(sbm + kSbmNamesVecBeginOffset, b) ||
        !fc::mem::safe_read<uintptr_t>(sbm + kSbmNamesVecEndOffset, e) ||
        !fc::mem::is_canonical_user_ptr(b) || e < b) {
        return out;
    }
    const size_t cnt = std::min<size_t>((e - b) / sizeof(uintptr_t), 1024);
    for (size_t i = 0; i < cnt; ++i) {
        uintptr_t str_va = 0;
        if (!fc::mem::safe_read<uintptr_t>(b + i * sizeof(uintptr_t), str_va) ||
            !fc::mem::is_canonical_user_ptr(str_va)) {
            continue;
        }
        std::string name;
        if (fc::mem::safe_read_cstr(str_va, name, 200) && !name.empty()) {
            if (filter.empty() || icase_contains(name, filter)) {
                out.push_back(std::move(name));
            }
        }
    }
    return out;
}

std::vector<std::string> AssetComposer::list_mounted_superbundles() const {
    std::vector<std::string> out;
    if (!resource_mgr_ptr_va_) return out;

    const auto all_names = list_registered_superbundles({});
    uintptr_t rm = 0, sbm = 0;
    if (!fc::mem::safe_read<uintptr_t>(resource_mgr_ptr_va_, rm) ||
        !fc::mem::is_canonical_user_ptr(rm) ||
        !fc::mem::safe_read<uintptr_t>(rm + kResourceMgrSuperBundleMgrOffset, sbm) ||
        !fc::mem::is_canonical_user_ptr(sbm)) {
        return out;
    }

    uintptr_t buckets_va = 0;
    uint32_t nb = 0;
    if (!fc::mem::safe_read<uintptr_t>(sbm + 0xF8, buckets_va) ||
        !fc::mem::safe_read<uint32_t>(sbm + 0x100, nb) ||
        !fc::mem::is_canonical_user_ptr(buckets_va) || nb == 0 || nb > 10000) {
        return out;
    }

    for (uint32_t bi = 0; bi < nb; ++bi) {
        uintptr_t node = 0;
        if (!fc::mem::safe_read<uintptr_t>(buckets_va + static_cast<uintptr_t>(bi) * 8, node)) continue;
        uint32_t guard = 0;
        while (fc::mem::is_canonical_user_ptr(node) && guard++ < 64) {
            uint32_t idx = 0;
            uintptr_t next_node = 0;
            if (!fc::mem::safe_read<uint32_t>(node + 0x00, idx) ||
                !fc::mem::safe_read<uintptr_t>(node + 0x20, next_node)) {
                break;
            }
            if (idx < all_names.size()) {
                out.push_back(all_names[idx]);
            }
            node = next_node;
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool AssetComposer::mount_superbundle(const std::string& superbundle_name,
                                      std::string& out_err) {
    if (!resource_mgr_ptr_va_) {
        out_err = "ResourceManager not resolved";
        return false;
    }
    if (superbundle_name.empty()) {
        out_err = "Empty superbundle_name";
        return false;
    }

    uintptr_t rm = 0;
    uintptr_t sbm = 0;
    uintptr_t vt = 0;
    uintptr_t mount_fn_va = 0;
    if (!fc::mem::safe_read<uintptr_t>(resource_mgr_ptr_va_, rm) ||
        !fc::mem::is_canonical_user_ptr(rm) ||
        !fc::mem::safe_read<uintptr_t>(rm + kResourceMgrSuperBundleMgrOffset, sbm) ||
        !fc::mem::is_canonical_user_ptr(sbm) ||
        !fc::mem::safe_read<uintptr_t>(sbm, vt) ||
        !fc::mem::is_canonical_user_ptr(vt) ||
        !fc::mem::safe_read<uintptr_t>(vt + 0x08, mount_fn_va) ||
        !fc::mem::is_canonical_user_ptr(mount_fn_va)) {
        out_err = "Failed to resolve SuperBundleManager::mountSuperBundle (vtable[1])";
        return false;
    }

    // SuperBundleManager::findSuperBundleByName prepends "Win32/" automatically; strip if user passed it.
    std::string rel = superbundle_name;
    if (rel.size() > 6 && to_lower_ascii(rel.substr(0, 6)) == "win32/") {
        rel = rel.substr(6);
    }

    uint32_t mounted_before = 0;
    fc::mem::safe_read<uint32_t>(sbm + 0x104, mounted_before);

    using SbmMountFn = uint64_t(__fastcall*)(uintptr_t sbm, const char* rel_name, uint32_t flags, uint8_t optional);
    auto mount_fn = reinterpret_cast<SbmMountFn>(mount_fn_va);
    const uint64_t raw_ret = mount_fn(sbm, rel.c_str(), 0u, 0u);

    uint32_t mounted_after = 0;
    fc::mem::safe_read<uint32_t>(sbm + 0x104, mounted_after);

    // Check empirically whether the superbundle is now present in sbm+0xF8 mounted table.
    bool is_now_mounted = false;
    for (const auto& m : list_mounted_superbundles()) {
        if (icase_contains(m, rel)) {
            is_now_mounted = true;
            break;
        }
    }

    fc::log::info("assets", "mountSuperBundle invoked", {
        {"name", rel},
        {"raw_ret", hex_va(static_cast<uintptr_t>(raw_ret))},
        {"mounted_before", std::to_string(mounted_before)},
        {"mounted_after", std::to_string(mounted_after)},
        {"is_now_mounted", is_now_mounted ? "true" : "false"}
    });
    if (!is_now_mounted) {
        out_err = "SuperBundleManager::mountSuperBundle did not mount: " + rel +
                  " (raw_ret=" + hex_va(static_cast<uintptr_t>(raw_ret)) + ")";
    }
    return is_now_mounted;
}

bool AssetComposer::load_bundle_blocking(const std::string& bundle_name,
                                         uint16_t compartment_id,
                                         uint32_t timeout_ms,
                                         bool allow_level_bundle,
                                         uint32_t& out_ticket,
                                         bool& out_completed,
                                         std::string& out_err) {
    out_ticket = 0;
    out_completed = false;

    if (!is_bundle_loader_ready()) {
        out_err = "ResourceManager bundle loader not resolved";
        return false;
    }
    if (bundle_name.empty()) {
        out_err = "Empty bundle_name";
        return false;
    }
    if (!allow_level_bundle && is_root_level_bundle_path(bundle_name)) {
        out_err = "Blocked loading root level bundle into an active level (contains conflicting LevelData/Terrain/Enlighten singletons; pass allow_level_bundle=true to override)";
        return false;
    }

    // BuildBundlePath (0x144831A00) prepends "/bundles/Win32/" when path doesn't start with '/'.
    std::string rel = bundle_name;
    if (rel.size() > 6 && to_lower_ascii(rel.substr(0, 6)) == "win32/") {
        rel = rel.substr(6);
    }

    using RmLoadBundleFn = uint32_t*(__fastcall*)(
        uint32_t* out_ticket_ptr,
        uint16_t comp_id,
        const char* const* names,
        uint32_t count,
        void* callback,
        uint32_t flags1,
        uint32_t flags2);
    using RmIsTicketDoneFn = bool(__fastcall*)(uint32_t ticket);

    auto load_fn = reinterpret_cast<RmLoadBundleFn>(rm_load_bundle_va_);
    auto done_fn = reinterpret_cast<RmIsTicketDoneFn>(rm_is_ticket_done_va_);

    const char* name_ptr = rel.c_str();
    uint32_t ticket = 0;
    load_fn(&ticket, compartment_id, &name_ptr, 1u, nullptr, 0u, 0u);
    out_ticket = ticket;

    fc::log::info("assets", "ResourceManager::loadBundle enqueued", {
        {"bundle", rel},
        {"compartment", std::to_string(compartment_id)},
        {"ticket", std::to_string(ticket)}
    });

    if (timeout_ms == 0) timeout_ms = 15000;
    const uint64_t start_ms = GetTickCount64();
    while (!done_fn(ticket)) {
        if (GetTickCount64() - start_ms >= timeout_ms) {
            out_err = "Timed out waiting for bundle load ticket";
            return false;
        }
        Sleep(10);
    }

    // Give the render thread a few frames to process MeshVariationManager::Update!
    Sleep(150);
    out_completed = true;
    fc::log::info("assets", "ResourceManager::loadBundle completed", {
        {"bundle", rel},
        {"compartment", std::to_string(compartment_id)},
        {"ticket", std::to_string(ticket)}
    });
    return true;
}

} // namespace fc::bf1::assets
