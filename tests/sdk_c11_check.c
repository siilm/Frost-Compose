#include "sdk/fc_sdk.h"

#include <stddef.h>

/* Compile-time C11 ABI v4 invariants */
_Static_assert(_Generic(&fc_runtime_request_exit, FcResult (*)(void): 1, default: 0), "server exit ABI");
_Static_assert(FC_SDK_ABI_VERSION == 4u, "FC_SDK_ABI_VERSION must be 4");
_Static_assert(FC_SDK_MANIFEST_SCHEMA_VERSION == 4u, "FC_SDK_MANIFEST_SCHEMA_VERSION must be 4");
_Static_assert(offsetof(FcRuntimeInfo, struct_size) == 0, "FcRuntimeInfo::struct_size must be first");
_Static_assert(offsetof(FcRuntimeInfo, abi_version) == 4, "FcRuntimeInfo::abi_version must be second");
_Static_assert(offsetof(FcRuntimeInfo, host_build) > offsetof(FcRuntimeInfo, version),
               "v4 FcRuntimeInfo members must be appended after version");
_Static_assert(offsetof(FcCameraPose, struct_size) == 0, "FcCameraPose::struct_size must be first");
_Static_assert(offsetof(FcCameraPose, abi_version) == 4, "FcCameraPose::abi_version must be second");
_Static_assert(offsetof(FcRayCastHit, struct_size) == 0, "FcRayCastHit::struct_size must be first");
_Static_assert(offsetof(FcRayCastHit, abi_version) == 4, "FcRayCastHit::abi_version must be second");
_Static_assert(offsetof(FcHostApi, struct_size) == 0, "FcHostApi::struct_size must be first");
_Static_assert(offsetof(FcHostApi, abi_version) == 4, "FcHostApi::abi_version must be second");
_Static_assert(offsetof(FcConflictInfo, struct_size) == 0, "FcConflictInfo::struct_size must be first");
_Static_assert(offsetof(FcConflictInfo, abi_version) == 4, "FcConflictInfo::abi_version must be second");
_Static_assert(offsetof(FcModAuditRecord, struct_size) == 0, "FcModAuditRecord::struct_size must be first");
_Static_assert(offsetof(FcModAuditRecord, abi_version) == 4, "FcModAuditRecord::abi_version must be second");
_Static_assert(offsetof(FcModAuditRecord, has_shared_assets) > offsetof(FcModAuditRecord, gameplay_config_sha256),
               "v4 FcModAuditRecord shared asset fields must be appended");
_Static_assert(offsetof(FcTypeInfoView, struct_size) == 0, "FcTypeInfoView::struct_size must be first");
_Static_assert(offsetof(FcTypeInfoView, abi_version) == 4, "FcTypeInfoView::abi_version must be second");
_Static_assert(offsetof(FcFieldInfoView, struct_size) == 0, "FcFieldInfoView::struct_size must be first");
_Static_assert(offsetof(FcFieldInfoView, abi_version) == 4, "FcFieldInfoView::abi_version must be second");
_Static_assert(offsetof(FcHostApi, claim_resource) > offsetof(FcHostApi, get_game_window),
               "v2 FcHostApi members must be strictly appended after v1 fields");
_Static_assert(offsetof(FcHostApi, register_ipc_handler) > offsetof(FcHostApi, set_mod_runtime_state),
               "v3 FcHostApi members must be strictly appended after v2 fields");
_Static_assert(offsetof(FcHostApi, register_tick_callback) > offsetof(FcHostApi, enqueue_engine_task),
               "v4 FcHostApi members must be strictly appended after v3 fields");
_Static_assert(offsetof(FcHostApi, refresh_mod_config_snapshot) > offsetof(FcHostApi, resolve_declared_asset_path),
               "v4 FcHostApi tail order must remain stable");
_Static_assert(FC_OK == 0, "FC_OK must be 0");
_Static_assert(FC_ERR_CONFLICT == -9, "FC_ERR_CONFLICT must be -9");
_Static_assert(FC_ERR_YIELDED == -10, "FC_ERR_YIELDED must be -10");
_Static_assert(FC_ERR_UNSUPPORTED == -11, "FC_ERR_UNSUPPORTED must be -11");
_Static_assert(FC_ERR_IO == -12, "FC_ERR_IO must be -12");
_Static_assert(FC_ERR_INTEGRITY == -13, "FC_ERR_INTEGRITY must be -13");
_Static_assert(FC_NET_TIER_VERIFIED_VISUAL == 0, "FC_NET_TIER_VERIFIED_VISUAL must be 0");
_Static_assert(FC_NET_TIER_OPAQUE_CODE == 3, "FC_NET_TIER_OPAQUE_CODE must be 3");
_Static_assert(FC_MOD_DATA_ROOT == 0 && FC_MOD_DATA_WORKSPACE == 4, "FcModDataKind values");
_Static_assert(FC_TICK_SOURCE_NONE == 0 && FC_TICK_SOURCE_SYNTHETIC == 2, "FcTickSource values");

_Static_assert(_Generic(((FcHostApi*)0)->get_loaded_mods_manifest,
    FcResult (*)(FcModAuditRecord*, size_t, size_t, size_t*): 1, default: 0), "audit stride is mandatory");

int fc_c11_abi_smoke(void) {
    FcRuntimeInfo info;
    info.struct_size = (uint32_t)sizeof(info);
    info.abi_version = FC_SDK_ABI_VERSION;
    info.tick_source = (uint32_t)FC_TICK_SOURCE_ENGINE;
    info.render_ready = 0u;
    info.engine_ready = 1u;
    info.mods_ready = 1u;

    FcCameraPose pose;
    pose.struct_size = (uint32_t)sizeof(pose);
    pose.abi_version = FC_SDK_ABI_VERSION;

    FcConflictInfo conflict;
    conflict.struct_size = (uint32_t)sizeof(conflict);
    conflict.abi_version = FC_SDK_ABI_VERSION;
    conflict.existing_mode = (uint32_t)FC_ACCESS_REPLACE;

    FcModAuditRecord rec;
    rec.struct_size = (uint32_t)sizeof(rec);
    rec.abi_version = FC_SDK_ABI_VERSION;
    rec.network_tier = (uint32_t)FC_NET_TIER_VERIFIED_VISUAL;
    rec.runtime_state = (uint32_t)FC_MOD_STATE_ACTIVE;
    rec.has_shared_assets = 0u;

    FcTypeInfoView tv;
    tv.struct_size = (uint32_t)sizeof(tv);
    tv.abi_version = FC_SDK_ABI_VERSION;

    FcFieldInfoView fv;
    fv.struct_size = (uint32_t)sizeof(fv);
    fv.abi_version = FC_SDK_ABI_VERSION;

    FcHostApi api;
    api.struct_size = (uint32_t)sizeof(api);
    api.abi_version = FC_SDK_ABI_VERSION;
    api.register_tick_callback = NULL;
    api.unregister_tick_callback = NULL;
    api.get_mod_data_dir = NULL;
    api.resolve_declared_asset_path = NULL;
    api.refresh_mod_config_snapshot = NULL;

    FcEntity e = NULL;
    FcTypeInfo t = NULL;
    (void)e;
    (void)t;
    return (int)(info.struct_size + pose.struct_size + conflict.struct_size +
                 rec.struct_size + tv.struct_size + fv.struct_size + api.struct_size);
}
