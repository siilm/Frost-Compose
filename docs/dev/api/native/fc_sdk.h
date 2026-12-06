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

#define FC_SDK_ABI_VERSION_1 1u
#define FC_SDK_ABI_VERSION   2u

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
    FC_ERR_INTERNAL         = -99
} FcResult;

/* Unified 4-in-1 resource/hook access modes (v2) */
typedef enum FcAccessMode {
    FC_ACCESS_OBSERVE = 0, /* Read-only observation; never conflicts */
    FC_ACCESS_LAYER   = 1, /* Priority-chained / composable coexistence */
    FC_ACCESS_LEASE   = 2, /* Dynamic runtime rental (focus stack) */
    FC_ACCESS_REPLACE = 3  /* Resident exclusive replacement / exclusive hook */
} FcAccessMode;

/* Unified 5-state mod lifecycle reported across C ABI and IPC (v2) */
typedef enum FcModRuntimeState {
    FC_MOD_STATE_ACTIVE           = 0,
    FC_MOD_STATE_PARTIAL          = 1,
    FC_MOD_STATE_YIELDED          = 2,
    FC_MOD_STATE_CONFLICT_BLOCKED = 3,
    FC_MOD_STATE_FAILED           = 4
} FcModRuntimeState;

/* Structured conflict detail returned by claim_resource / hook_inline on FC_ERR_CONFLICT (v2) */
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

/* Engine-thread per-frame callback (invoked on GameRenderer frame hook). */
typedef void (*FcFrameCallback)(float dt_seconds, void* user_data);

/* Host service table passed to external/local C-ABI mod DLLs at fc_mod_init(). */
typedef struct FcHostApi {
    uint32_t struct_size;
    uint32_t abi_version;

    void     (*log_info)(const char* mod_name, const char* message);

    /* Camera & reversible input suppression primitives */
    FcResult (*get_camera_pose)(FcCameraPose* out_pose);
    FcResult (*set_camera_override)(const FcCameraPose* pose);
    FcResult (*clear_camera_override)(void);
    FcResult (*set_input_suppressed)(uint32_t suppressed);
    uint32_t (*is_camera_override_active)(void);

    /* Engine-thread frame callback registration (returns non-zero callback id, 0 on error) */
    uint64_t (*register_frame_callback)(FcFrameCallback fn, void* user_data);
    FcResult (*unregister_frame_callback)(uint64_t callback_id);

    /* World observation primitives (MUST be called from an engine-thread frame callback) */
    FcResult (*get_local_player_pos)(float out_pos[3]);
    FcResult (*raycast)(const float from[3], const float to[3], int32_t flags, FcRayCastHit* out_hit);
    void*    (*get_game_window)(void);

    /* ---- ABI v2 extensions (strictly appended; check abi_version >= 2 && struct_size) ---- */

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
        const char*    mod_id,
        uint64_t       target_va,
        void*          detour_fn,
        void**         out_trampoline,
        const uint8_t* expect_bytes, /* optional EXPECT prologue check; may be NULL */
        size_t         expect_len,
        uint32_t       access_mode,  /* FC_ACCESS_LAYER (chained) or FC_ACCESS_REPLACE (exclusive) */
        int32_t        priority,
        uint64_t*      out_hook_id,  /* optional; may be NULL */
        FcConflictInfo* out_conflict /* optional; may be NULL */
    );
    FcResult (*unhook_inline)(uint64_t hook_id);

    /* Startup Probe-then-Claim queries & explicit runtime state reporting */
    uint32_t (*is_mod_enabled)(const char* mod_id);
    uint32_t (*is_resource_claimed)(const char* resource_key, char* out_owner_buf, size_t out_owner_cap);
    FcResult (*set_mod_runtime_state)(const char* mod_id, uint32_t state, const char* reason);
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

/* Request clean asynchronous unload of fc_runtime.dll. */
FC_API FcResult fc_runtime_request_unload(void);

/* Entry points implemented by external/local C-ABI mod DLLs */
typedef FcResult (*FcModInitFn)(const FcHostApi* host);
typedef void     (*FcModShutdownFn)(void);

#ifdef __cplusplus
}
#endif

#endif /* FROST_COMPOSE_SDK_H */
