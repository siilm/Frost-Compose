#ifndef FROST_COMPOSE_SDK_H
#define FROST_COMPOSE_SDK_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Frost Compose C ABI Boundary (Core Engine Primitives & Startup Arbitration)
 * Pure C11 compatible; zero C++ STL, zero internal core/bf1 headers.
 * Unified Frost Compose mods (mods/<mod-id>/ or .fcmod) depend ONLY on this header.
 */

#define FC_SDK_ABI_VERSION             4u
#define FC_MOD_INIT_EXPORT_NAME "fc_mod_init_v4"
#define FC_SDK_MANIFEST_SCHEMA_VERSION 4u

typedef enum FcResult {
    FC_OK                   = 0,
    FC_ERR_INVALID_ARG      = -1,
    FC_ERR_ABI_MISMATCH     = -2,
    FC_ERR_NOT_INITIALIZED  = -3,
    FC_ERR_NOT_FOUND        = -4,
    FC_ERR_AMBIGUOUS        = -5,
    FC_ERR_MEMORY_READ      = -6,
    FC_ERR_BUFFER_TOO_SMALL = -7,
    FC_ERR_BUSY             = -8,
    FC_ERR_CONFLICT         = -9,
    FC_ERR_YIELDED          = -10,
    FC_ERR_UNSUPPORTED      = -11,
    FC_ERR_IO               = -12,
    FC_ERR_INTEGRITY        = -13,
    FC_ERR_INTERNAL         = -99
} FcResult;

/* Unified 4-in-1 resource/hook access modes */
typedef enum FcAccessMode {
    FC_ACCESS_OBSERVE = 0, /* Read-only observation; never conflicts */
    FC_ACCESS_LAYER   = 1, /* Priority-chained / composable coexistence */
    FC_ACCESS_LEASE   = 2, /* Dynamic runtime rental (focus stack) */
    FC_ACCESS_REPLACE = 3  /* Resident exclusive replacement / exclusive hook */
} FcAccessMode;

/* Unified mod lifecycle states reported across C ABI and IPC */
typedef enum FcModRuntimeState {
    FC_MOD_STATE_ACTIVE            = 0,
    FC_MOD_STATE_PARTIAL           = 1,
    FC_MOD_STATE_YIELDED           = 2,
    FC_MOD_STATE_CONFLICT_BLOCKED  = 3,
    FC_MOD_STATE_FAILED            = 4,
    FC_MOD_STATE_OUTDATED          = 5,
    FC_MOD_STATE_AUDIT_BLOCKED     = 6,
    FC_MOD_STATE_INCOMPATIBLE_HOST = 7,
    FC_MOD_STATE_PROFILE_SKIPPED   = 8,
    FC_MOD_STATE_ASSET_MISSING     = 9
} FcModRuntimeState;

/* Objective multiplayer consistency tier computed by Frost Compose ModAudit */
typedef enum FcNetworkTier {
    FC_NET_TIER_VERIFIED_VISUAL = 0,
    FC_NET_TIER_SERVER_ONLY     = 1,
    FC_NET_TIER_GAMEPLAY_SHARED = 2,
    FC_NET_TIER_OPAQUE_CODE     = 3
} FcNetworkTier;

/* Externalized writable mod state directory categories (%LOCALAPPDATA%/FrostCompose/moddata/<id>/) */
typedef enum FcModDataKind {
    FC_MOD_DATA_ROOT      = 0, /* .../moddata/<id> */
    FC_MOD_DATA_CONFIG    = 1, /* .../moddata/<id>/config */
    FC_MOD_DATA_LOGS      = 2, /* .../moddata/<id>/logs */
    FC_MOD_DATA_CACHE     = 3, /* .../moddata/<id>/cache */
    FC_MOD_DATA_WORKSPACE = 4  /* .../moddata/<id>/workspaces/<instance_id> */
} FcModDataKind;

/* Active engine logic tick pump source */
typedef enum FcTickSource {
    FC_TICK_SOURCE_NONE      = 0,
    FC_TICK_SOURCE_ENGINE    = 1,
    FC_TICK_SOURCE_SYNTHETIC = 2
} FcTickSource;

/* Structured conflict detail returned by claim_resource / hook_inline on FC_ERR_CONFLICT */
typedef struct FcConflictInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    char     existing_owner[64];
    char     resource_key[128];
    uint32_t existing_mode; /* FcAccessMode */
    char     detail[256];
} FcConflictInfo;

/* Opaque typed engine handles (never dereferenced outside runtime/bf1) */
typedef struct FcEntityHandle*   FcEntity;
typedef struct FcTypeInfoHandle* FcTypeInfo;

/* Runtime metadata snapshot returned across the C ABI boundary */
typedef struct FcRuntimeInfo {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t pid;
    uint32_t rtti_type_count;
    uint64_t module_base;
    uint32_t module_size;
    uint32_t ipc_running;
    char     version[32];

    /* ABI v4 host identity, profile, rendering and scheduling state */
    char     host_build[32];
    char     host_profile[64];
    char     runtime_profile[32];
    char     instance_id[64];
    uint32_t render_ready;
    uint32_t engine_ready;
    uint32_t mods_ready;
    uint32_t tick_source; /* FcTickSource */
    uint32_t pending_engine_tasks;
    uint32_t reserved0;
} FcRuntimeInfo;

/* Value-type 3D camera pose crossing the C ABI boundary */
typedef struct FcCameraPose {
    uint32_t struct_size;
    uint32_t abi_version;
    float    pos[3];
    float    right[3];
    float    up[3];
    float    forward[3];
    float    fov_deg;
    uint32_t valid;
} FcCameraPose;

/* Value-type 3D raycast result crossing the C ABI boundary */
typedef struct FcRayCastHit {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t ok;
    uint32_t hit;
    float    hit_pos[3];
    float    hit_normal[3];
    float    distance;
} FcRayCastHit;

/* Engine-thread render-frame callback (invoked only on GameRenderer frame hook). */
typedef void (*FcFrameCallback)(float dt_seconds, void* user_data);

/* Engine-thread logic tick callback (invoked on EngineTickPump independent of rendering). */
typedef void (*FcTickCallback)(float dt_seconds, void* user_data);

/* Short one-shot task executed on a safe engine tick thread. */
typedef void (*FcEngineTaskCallback)(void* user_data);

/* Mod-scoped Named Pipe JSON-RPC handler ("mod:<mod_id>.<method>"). */
typedef FcResult (*FcModIpcCallback)(
    const char* method,
    const char* params_json_utf8,
    char*       out_result_json_utf8,
    size_t      out_result_cap,
    size_t*     out_result_len,
    void*       user_data
);

/* Audited runtime mod record + deterministic SHA-256 fingerprints (ABI v4). */
typedef struct FcModAuditRecord {
    uint32_t struct_size;
    uint32_t abi_version;
    char     mod_id[64];
    char     version[32];
    uint32_t network_tier;        /* FcNetworkTier */
    uint32_t runtime_state;       /* FcModRuntimeState */
    uint8_t  package_sha256[32];
    uint32_t has_gameplay_config;
    uint8_t  gameplay_config_sha256[32];

    /* ABI v4 verified shared external assets consistency snapshot */
    uint32_t has_shared_assets;
    uint8_t  shared_assets_sha256[32];
} FcModAuditRecord;

/* Read-only Frostbite RTTI TypeInfo metadata view. */
typedef struct FcTypeInfoView {
    uint32_t struct_size;
    uint32_t abi_version;
    uint64_t type_info_va;
    uint64_t info_data_va;
    uint64_t super_va;
    uint64_t default_instance_va;
    uint32_t total_size;
    uint32_t class_id;
    uint32_t field_count;
    uint32_t is_class;
    char     name[128];
    char     super_name[128];
} FcTypeInfoView;

/* Read-only Frostbite RTTI FieldInfo metadata view. */
typedef struct FcFieldInfoView {
    uint32_t struct_size;
    uint32_t abi_version;
    uint32_t offset;
    uint32_t flags;
    uint64_t field_type_va;
    char     name[128];
    char     field_type_name[128];
} FcFieldInfoView;

/* Host service table passed to external/local C-ABI mod DLLs at fc_mod_init_v4(). */
typedef struct FcHostApi {
    uint32_t struct_size;
    uint32_t abi_version;

    void     (*log_info)(const char* mod_name, const char* message);

    /* Camera & reversible input suppression primitives (render-dependent) */
    FcResult (*get_camera_pose)(FcCameraPose* out_pose);
    FcResult (*set_camera_override)(const FcCameraPose* pose);
    FcResult (*clear_camera_override)(void);
    FcResult (*set_input_suppressed)(uint32_t suppressed);
    uint32_t (*is_camera_override_active)(void);

    /* Render-thread per-frame callback registration (returns non-zero callback id, 0 on error) */
    uint64_t (*register_frame_callback)(FcFrameCallback fn, void* user_data);
    FcResult (*unregister_frame_callback)(uint64_t callback_id);

    /* World observation primitives (MUST be called from an engine-thread callback/task) */
    FcResult (*get_local_player_pos)(float out_pos[3]);
    FcResult (*raycast)(const float from[3], const float to[3], int32_t flags, FcRayCastHit* out_hit);
    void*    (*get_game_window)(void);

    /* Startup-barrier synchronous resource claim / release */
    FcResult (*claim_resource)(
        const char*     mod_id,
        const char*     resource_key,
        uint32_t        access_mode, /* FcAccessMode */
        int32_t         priority,
        FcConflictInfo* out_conflict /* optional; may be NULL */
    );
    FcResult (*release_resource)(const char* mod_id, const char* resource_key);

    /* Centralized near-address inline hook engine with priority chaining & automatic conflict check */
    FcResult (*hook_inline)(
        const char*     mod_id,
        uint64_t        target_va,
        void*           detour_fn,
        void**          out_trampoline,
        const uint8_t*  expect_bytes, /* optional EXPECT prologue check; may be NULL */
        size_t          expect_len,
        uint32_t        access_mode,  /* FC_ACCESS_LAYER (chained) or FC_ACCESS_REPLACE (exclusive) */
        int32_t         priority,
        uint64_t*       out_hook_id,  /* optional; may be NULL */
        FcConflictInfo* out_conflict  /* optional; may be NULL */
    );
    FcResult (*unhook_inline)(uint64_t hook_id);

    /* Startup Probe-then-Claim queries & explicit runtime state reporting */
    uint32_t (*is_mod_enabled)(const char* mod_id);
    uint32_t (*is_resource_claimed)(const char* resource_key, char* out_owner_buf, size_t out_owner_cap);
    FcResult (*set_mod_runtime_state)(const char* mod_id, uint32_t state, const char* reason);

    /* Mod-scoped Named Pipe IPC routing ("mod:<mod_id>.<method_name>") */
    FcResult (*register_ipc_handler)(
        const char*      mod_id,
        const char*      method_name,
        FcModIpcCallback cb,
        void*            user_data
    );
    FcResult (*unregister_ipc_handler)(const char* mod_id, const char* method_name);

    /* Query audited mod manifest list & deterministic SHA-256 fingerprints */
    FcResult (*get_loaded_mods_manifest)(
        FcModAuditRecord* out_records,
        size_t            capacity,
        size_t            record_size, /* sizeof(FcModAuditRecord), also for count-only queries */
        size_t*           out_count
    );

    /* Generic Frostbite RTTI & SettingsManager reflection primitives */
    FcResult (*find_type_info)(const char* type_name, FcTypeInfoView* out_view);
    FcResult (*find_type_field)(const char* type_name, const char* field_name, FcFieldInfoView* out_field);
    FcResult (*get_settings_object)(const char* settings_type_name, void** out_instance);

    /* Dispatch short task onto a safe engine thread (optional synchronous wait) */
    FcResult (*enqueue_engine_task)(
        FcEngineTaskCallback fn,
        void*                user_data,
        uint32_t             wait_for_completion,
        uint32_t             timeout_ms
    );

    /* ---- ABI v4 extensions (render-independent tick, externalized state & declared assets) ---- */

    /* Engine logic tick callback registration (independent of camera/render readiness). */
    uint64_t (*register_tick_callback)(FcTickCallback fn, void* user_data);
    FcResult (*unregister_tick_callback)(uint64_t callback_id);

    /*
     * Resolve (and create when writable) the per-mod externalized state directory
     * under %LOCALAPPDATA%/FrostCompose/moddata/<mod_id>/.
     * Never falls back to mods/<mod_id>/ or the game directory on failure.
     */
    FcResult (*get_mod_data_dir)(
        const char* mod_id,
        uint32_t    data_kind,     /* FcModDataKind */
        char*       out_path_utf8, /* optional if querying required length via out_len */
        size_t      out_cap,
        size_t*     out_len        /* required length excluding NUL; optional */
    );

    /*
     * Resolve the verified read-only path of an external asset declared in mod.json external_assets[].
     * Returns FC_ERR_NOT_FOUND if undeclared/missing, FC_ERR_INTEGRITY if verification fails.
     */
    FcResult (*resolve_declared_asset_path)(
        const char* mod_id,
        const char* asset_id,
        char*       out_path_utf8, /* optional if querying required length via out_len */
        size_t      out_cap,
        size_t*     out_len        /* required length excluding NUL; optional */
    );

    /* Recompute and publish updated GameplayConfigHash snapshot for a mod after config edits. */
    FcResult (*refresh_mod_config_snapshot)(const char* mod_id);
} FcHostApi;

#if defined(_WIN32)
  #if defined(FC_RUNTIME_EXPORTS)
    #define FC_API __declspec(dllexport)
  #else
    #define FC_API __declspec(dllimport)
  #endif
  #define FC_MOD_EXPORT __declspec(dllexport)
#else
  #define FC_API
  #define FC_MOD_EXPORT
#endif

/* Query runtime status across C ABI (out_info->struct_size must be set by caller). */
FC_API FcResult fc_runtime_get_info(FcRuntimeInfo* out_info);

/* Debug only. Once a raw mod detour has been published, returns FC_ERR_UNSUPPORTED; exit the game instead. */
FC_API FcResult fc_runtime_request_unload(void);

/* Optional export. Request graceful process exit on the next server tick. Standard returns FC_ERR_UNSUPPORTED. */
FC_API FcResult fc_runtime_request_exit(void);

/* Export fc_mod_init_v4 and fc_mod_shutdown with C linkage. No legacy init fallback.
 * Raw detours must stop accessing mod state before shutdown releases it; the host
 * retains published code until process exit, not the mod's private allocations. */
typedef FcResult (*FcModInitFn)(const FcHostApi* host);
typedef void     (*FcModShutdownFn)(void);

#ifdef __cplusplus
}
#endif

#endif /* FROST_COMPOSE_SDK_H */
